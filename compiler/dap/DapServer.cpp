#include "DapServer.hpp"
#include "compiler/common/Process.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <sstream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sph::dap {

namespace {

struct MiNode {
    enum class Kind { String, Tuple, List };
    Kind kind = Kind::String;
    std::string str;
    std::vector<std::pair<std::string, MiNode>> fields;
    std::vector<MiNode> items;

    [[nodiscard]] const MiNode* get(const std::string& key) const {
        if (kind == Kind::Tuple) {
            for (const auto& [k, v] : fields) {
                if (k == key) return &v;
            }
        }
        return nullptr;
    }

    [[nodiscard]] std::string getStr(const std::string& key, const std::string& def = "") const {
        const MiNode* n = get(key);
        return (n && n->kind == Kind::String) ? n->str : def;
    }
};

void skipWs(const std::string& s, size_t& pos) {
    while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r')) {
        ++pos;
    }
}

std::string parseMiCString(const std::string& s, size_t& pos) {
    std::string out;
    if (pos >= s.size() || s[pos] != '"') return out;
    ++pos;
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') break;
        if (c == '\\' && pos < s.size()) {
            char esc = s[pos++];
            switch (esc) {
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case '\\': out.push_back('\\'); break;
                case '"': out.push_back('"'); break;
                default: out.push_back(esc); break;
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::string parseMiKey(const std::string& s, size_t& pos) {
    size_t start = pos;
    while (pos < s.size() && (std::isalnum(static_cast<unsigned char>(s[pos])) || s[pos] == '-' || s[pos] == '_')) {
        ++pos;
    }
    return s.substr(start, pos - start);
}

MiNode parseMiValue(const std::string& s, size_t& pos);

MiNode parseMiValue(const std::string& s, size_t& pos) {
    skipWs(s, pos);
    MiNode node;
    if (pos >= s.size()) return node;
    if (s[pos] == '"') {
        node.kind = MiNode::Kind::String;
        node.str = parseMiCString(s, pos);
        return node;
    }
    if (s[pos] == '{') {
        node.kind = MiNode::Kind::Tuple;
        ++pos;
        while (pos < s.size()) {
            skipWs(s, pos);
            if (pos >= s.size() || s[pos] == '}') {
                if (pos < s.size()) ++pos;
                break;
            }
            if (s[pos] == ',') { ++pos; continue; }
            std::string key = parseMiKey(s, pos);
            skipWs(s, pos);
            if (pos < s.size() && s[pos] == '=') {
                ++pos;
                MiNode val = parseMiValue(s, pos);
                node.fields.emplace_back(std::move(key), std::move(val));
            } else {
                break;
            }
        }
        return node;
    }
    if (s[pos] == '[') {
        node.kind = MiNode::Kind::List;
        ++pos;
        while (pos < s.size()) {
            skipWs(s, pos);
            if (pos >= s.size() || s[pos] == ']') {
                if (pos < s.size()) ++pos;
                break;
            }
            if (s[pos] == ',') { ++pos; continue; }
            // Check whether list element is `key=val` (as in `[frame={...},...]`) or bare value
            size_t look = pos;
            std::string maybeKey = parseMiKey(s, look);
            skipWs(s, look);
            if (!maybeKey.empty() && look < s.size() && s[look] == '=') {
                pos = look + 1;
                MiNode val = parseMiValue(s, pos);
                if (val.kind == MiNode::Kind::Tuple) {
                    node.items.push_back(std::move(val));
                } else {
                    MiNode wrapped;
                    wrapped.kind = MiNode::Kind::Tuple;
                    wrapped.fields.emplace_back(std::move(maybeKey), std::move(val));
                    node.items.push_back(std::move(wrapped));
                }
            } else {
                node.items.push_back(parseMiValue(s, pos));
            }
        }
        return node;
    }
    // Unquoted token fallback
    size_t start = pos;
    while (pos < s.size() && s[pos] != ',' && s[pos] != '}' && s[pos] != ']' && s[pos] != '\n') {
        ++pos;
    }
    node.kind = MiNode::Kind::String;
    node.str = s.substr(start, pos - start);
    return node;
}

MiNode parseMiRecordTuple(const std::string& line, size_t startAfterComma) {
    MiNode tuple;
    tuple.kind = MiNode::Kind::Tuple;
    size_t pos = startAfterComma;
    while (pos < line.size()) {
        skipWs(line, pos);
        if (pos >= line.size()) break;
        if (line[pos] == ',') { ++pos; continue; }
        std::string key = parseMiKey(line, pos);
        skipWs(line, pos);
        if (pos < line.size() && line[pos] == '=') {
            ++pos;
            MiNode val = parseMiValue(line, pos);
            tuple.fields.emplace_back(std::move(key), std::move(val));
        } else {
            break;
        }
    }
    return tuple;
}

std::string escapeMiArg(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::string normalizeMiSourcePath(const std::string& path) {
    std::string p = path;
    for (char& c : p) {
        if (c == '\\') c = '/';
    }
    return p;
}

bool isGdbPromptLine(const std::string& line) {
    size_t end = line.size();
    while (end > 0 && (line[end - 1] == '\r' || line[end - 1] == ' ' || line[end - 1] == '\t')) {
        --end;
    }
    return end == 5 && line.compare(0, 5, "(gdb)") == 0;
}

} // namespace

struct DapServer::MiPipeState {
#if defined(_WIN32)
    HANDLE childInWrite = nullptr;
    HANDLE childOutRead = nullptr;
    PROCESS_INFORMATION pi{};
    bool active = false;
#else
    int toChild[2]{-1, -1};
    int fromChild[2]{-1, -1};
    pid_t pid = -1;
    bool active = false;
#endif
    std::string readBuf;
};

DapServer::DapServer() : m_mi(new MiPipeState()) {}

DapServer::~DapServer() {
    stopGdb();
    delete m_mi;
    m_mi = nullptr;
}

int DapServer::run(std::istream& in, std::ostream& out) {
    while (in && !m_exitRequested) {
        std::string line;
        size_t contentLength = 0;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            if (line.rfind("Content-Length:", 0) == 0) {
                try {
                    contentLength = std::stoul(line.substr(15));
                } catch (...) {
                    contentLength = 0;
                }
            }
        }
        if (!in || contentLength == 0) break;
        std::string payload(contentLength, '\0');
        in.read(&payload[0], static_cast<std::streamsize>(contentLength));
        if (!in) break;

        for (const auto& msg : handlePacket(payload)) {
            out << "Content-Length: " << msg.size() << "\r\n\r\n" << msg;
        }
        out.flush();
    }
    stopGdb();
    return 0;
}

lsp::JsonValue DapServer::makeResponse(int reqSeq, const std::string& command, bool success,
                                       const lsp::JsonValue& body, const std::string& message) {
    lsp::JsonValue::Object obj{
        {"seq", lsp::JsonValue(m_seq++)},
        {"type", lsp::JsonValue("response")},
        {"request_seq", lsp::JsonValue(reqSeq)},
        {"success", lsp::JsonValue(success)},
        {"command", lsp::JsonValue(command)}
    };
    if (!body.isNull()) obj["body"] = body;
    if (!success && !message.empty()) obj["message"] = lsp::JsonValue(message);
    return lsp::JsonValue(std::move(obj));
}

lsp::JsonValue DapServer::makeEvent(const std::string& event, const lsp::JsonValue& body) {
    lsp::JsonValue::Object obj{
        {"seq", lsp::JsonValue(m_seq++)},
        {"type", lsp::JsonValue("event")},
        {"event", lsp::JsonValue(event)}
    };
    if (!body.isNull()) obj["body"] = body;
    return lsp::JsonValue(std::move(obj));
}

std::string DapServer::resolveCompilerPath(const std::string& overridePath) const {
    if (!overridePath.empty()) {
        std::string found = Process::findExecutable(overridePath);
        if (!found.empty()) return found;
        if (std::filesystem::exists(overridePath)) return overridePath;
    }
    if (!m_compilerPath.empty()) {
        std::string found = Process::findExecutable(m_compilerPath);
        if (!found.empty()) return found;
        if (std::filesystem::exists(m_compilerPath)) return m_compilerPath;
    }
#if defined(_WIN32)
    wchar_t selfPath[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, selfPath, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::filesystem::path self(selfPath);
        std::string stem = self.stem().string();
        if (stem == "sphc") {
            return self.string();
        }
        std::filesystem::path sib = self.parent_path() / "sphc.exe";
        if (std::filesystem::exists(sib)) {
            return sib.string();
        }
    }
#else
    std::error_code ec;
    auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !self.empty()) {
        if (self.filename() == "sphc") {
            return self.string();
        }
        auto sib = self.parent_path() / "sphc";
        if (std::filesystem::exists(sib)) {
            return sib.string();
        }
    }
#endif
    std::string inPath = Process::findExecutable("sphc");
    if (!inPath.empty()) return inPath;
    return "sphc";
}

bool DapServer::spawnGdbMi(const std::string& executablePath, const std::vector<std::string>& args) {
    stopGdb();
    std::string gdbExe = Process::findExecutable("gdb");
    if (gdbExe.empty()) return false;

    m_mi->readBuf.clear();
#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE inRead = nullptr, inWrite = nullptr;
    HANDLE outRead = nullptr, outWrite = nullptr;
    if (!CreatePipe(&inRead, &inWrite, &sa, 0) || !CreatePipe(&outRead, &outWrite, &sa, 0)) {
        if (inRead) CloseHandle(inRead);
        if (inWrite) CloseHandle(inWrite);
        if (outRead) CloseHandle(outRead);
        if (outWrite) CloseHandle(outWrite);
        return false;
    }
    SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inRead;
    si.hStdOutput = outWrite;
    si.hStdError = outWrite;

    std::string cmdUtf8 = Process::quoteWindowsArg(gdbExe) +
                          " --interpreter=mi2 --quiet " +
                          Process::quoteWindowsArg(executablePath);
    int wlen = MultiByteToWideChar(CP_UTF8, 0, cmdUtf8.c_str(), -1, nullptr, 0);
    std::wstring cmdW(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, cmdUtf8.c_str(), -1, cmdW.data(), wlen);

    BOOL ok = CreateProcessW(nullptr, cmdW.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &m_mi->pi);
    CloseHandle(inRead);
    CloseHandle(outWrite);
    if (!ok) {
        CloseHandle(inWrite);
        CloseHandle(outRead);
        return false;
    }
    m_mi->childInWrite = inWrite;
    m_mi->childOutRead = outRead;
    m_mi->active = true;
#else
    if (pipe(m_mi->toChild) != 0 || pipe(m_mi->fromChild) != 0) return false;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(m_mi->toChild[0], STDIN_FILENO);
        dup2(m_mi->fromChild[1], STDOUT_FILENO);
        dup2(m_mi->fromChild[1], STDERR_FILENO);
        close(m_mi->toChild[0]); close(m_mi->toChild[1]);
        close(m_mi->fromChild[0]); close(m_mi->fromChild[1]);
        const char* argv[] = {"gdb", "--interpreter=mi2", "--quiet", executablePath.c_str(), nullptr};
        execvp("gdb", const_cast<char* const*>(argv));
        _exit(127);
    }
    close(m_mi->toChild[0]);
    close(m_mi->fromChild[1]);
    if (pid < 0) return false;
    m_mi->pid = pid;
    m_mi->active = true;
#endif
    // Consume initial GDB banner up to first (gdb) prompt
    readMiUntil(false, 5000);
    if (!args.empty()) {
        std::string argCmd = "-exec-arguments";
        for (const auto& a : args) {
            argCmd += " " + escapeMiArg(a);
        }
        sendMiCommand(argCmd);
    }
    return true;
}

std::string DapServer::readMiUntil(bool waitForStop, uint32_t timeoutMs) {
    if (!m_mi || !m_mi->active) return "";
    std::string result;
    bool seenTerminalStop = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    auto processBufferedLines = [&]() -> bool {
        while (true) {
            size_t nl = m_mi->readBuf.find('\n');
            if (nl == std::string::npos) return false;
            std::string line = m_mi->readBuf.substr(0, nl);
            m_mi->readBuf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            result += line + "\n";

            if (line.rfind("*stopped", 0) == 0 || line.rfind("^error", 0) == 0) {
                seenTerminalStop = true;
            }
            if (isGdbPromptLine(line)) {
                if (!waitForStop || seenTerminalStop) {
                    return true;
                }
            }
        }
    };

    if (processBufferedLines()) return result;

    char chunk[4096];
    while (std::chrono::steady_clock::now() < deadline) {
#if defined(_WIN32)
        DWORD avail = 0;
        if (!PeekNamedPipe(m_mi->childOutRead, nullptr, 0, nullptr, &avail, nullptr)) {
            break;
        }
        if (avail == 0) {
            if (seenTerminalStop && m_mi->readBuf.find("(gdb)") != std::string::npos) {
                result += m_mi->readBuf;
                m_mi->readBuf.clear();
                break;
            }
            Sleep(2);
            continue;
        }
        DWORD readBytes = 0;
        DWORD toRead = avail < sizeof(chunk) ? avail : static_cast<DWORD>(sizeof(chunk));
        if (!ReadFile(m_mi->childOutRead, chunk, toRead, &readBytes, nullptr) || readBytes == 0) {
            break;
        }
        m_mi->readBuf.append(chunk, readBytes);
#else
        struct pollfd pfd{};
        pfd.fd = m_mi->fromChild[0];
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, 5);
        if (rc < 0) break;
        if (rc == 0) {
            if (seenTerminalStop && m_mi->readBuf.find("(gdb)") != std::string::npos) {
                result += m_mi->readBuf;
                m_mi->readBuf.clear();
                break;
            }
            continue;
        }
        ssize_t n = read(m_mi->fromChild[0], chunk, sizeof(chunk));
        if (n <= 0) break;
        m_mi->readBuf.append(chunk, static_cast<size_t>(n));
#endif
        if (processBufferedLines()) return result;
    }
    return result;
}

std::string DapServer::sendMiCommand(const std::string& miCmd, uint32_t timeoutMs) {
    if (!m_mi || !m_mi->active) return "";
    std::string line = miCmd + "\n";
#if defined(_WIN32)
    DWORD written = 0;
    WriteFile(m_mi->childInWrite, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
#else
    if (write(m_mi->toChild[1], line.data(), line.size()) < 0) {}
#endif
    return readMiUntil(false, timeoutMs);
}

std::string DapServer::runMiExecAndWait(const std::string& miCmd, uint32_t timeoutMs) {
    if (!m_mi || !m_mi->active) return "";
    std::string line = miCmd + "\n";
#if defined(_WIN32)
    DWORD written = 0;
    WriteFile(m_mi->childInWrite, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
#else
    if (write(m_mi->toChild[1], line.data(), line.size()) < 0) {}
#endif
    return readMiUntil(true, timeoutMs);
}

void DapServer::stopGdb() {
    if (!m_mi || !m_mi->active) return;
    sendMiCommand("-gdb-exit");
#if defined(_WIN32)
    WaitForSingleObject(m_mi->pi.hProcess, 500);
    CloseHandle(m_mi->childInWrite);
    CloseHandle(m_mi->childOutRead);
    CloseHandle(m_mi->pi.hProcess);
    CloseHandle(m_mi->pi.hThread);
    m_mi->childInWrite = nullptr;
    m_mi->childOutRead = nullptr;
#else
    close(m_mi->toChild[1]);
    close(m_mi->fromChild[0]);
    if (m_mi->pid > 0) {
        int st = 0;
        waitpid(m_mi->pid, &st, WNOHANG);
    }
#endif
    m_mi->active = false;
}

int DapServer::createCompoundVarRef(int frameId, const std::string& expr) {
    if (!m_mi || !m_mi->active || expr.empty()) return 0;
    std::string mi = sendMiCommand("-var-create - @ " + escapeMiArg(expr));
    std::istringstream iss(mi);
    std::string rec;
    while (std::getline(iss, rec)) {
        if (rec.rfind("^done,", 0) == 0) {
            MiNode root = parseMiRecordTuple(rec, 6);
            std::string varName = root.getStr("name");
            std::string numChildStr = root.getStr("numchild", "0");
            int numChild = 0;
            try { numChild = std::stoi(numChildStr); } catch (...) {}
            if (numChild > 0 && !varName.empty()) {
                int ref = m_nextCompoundRef++;
                m_compoundRefs[ref] = CompoundVarRef{frameId, varName};
                return ref;
            }
            if (!varName.empty()) {
                sendMiCommand("-var-delete " + escapeMiArg(varName));
            }
            break;
        }
    }
    return 0;
}

void DapServer::clearCompoundRefs() {
    if (m_mi && m_mi->active) {
        for (const auto& [refId, entry] : m_compoundRefs) {
            (void)refId;
            if (!entry.miVarObj.empty() && entry.miVarObj.find('.') == std::string::npos) {
                sendMiCommand("-var-delete " + escapeMiArg(entry.miVarObj));
            }
        }
    }
    m_compoundRefs.clear();
    m_nextCompoundRef = 100000;
}

lsp::JsonValue DapServer::applyFileBreakpoints(const std::string& srcPath, const std::vector<BreakpointSpec>& specs) {
    lsp::JsonValue::Array bpResp;
    if (m_mi && m_mi->active) {
        auto prevIt = m_gdbBpIdsByFile.find(srcPath);
        if (prevIt != m_gdbBpIdsByFile.end()) {
            for (int id : prevIt->second) {
                sendMiCommand("-break-delete " + std::to_string(id));
            }
            m_gdbBpIdsByFile.erase(prevIt);
        }
    }

    std::string normSrc = normalizeMiSourcePath(srcPath);
    std::vector<int> newIds;
    bool gdbActive = (m_mi && m_mi->active);
    for (const auto& sp : specs) {
        int ln = sp.line;
        if (ln <= 0) continue;
        bool verified = !gdbActive; // Provisional true until GDB attaches/resolves
        int actualLine = ln;
        int gdbId = 0;
        std::string errMsg;
        if (gdbActive && !normSrc.empty()) {
            std::string loc = escapeMiArg(normSrc + ":" + std::to_string(ln));
            std::string cmdStr = "-break-insert";
            if (!sp.condition.empty()) {
                cmdStr += " -c " + escapeMiArg(sp.condition);
            }
            cmdStr += " " + loc;
            std::string mi = sendMiCommand(cmdStr);
            std::istringstream iss(mi);
            std::string rec;
            while (std::getline(iss, rec)) {
                if (rec.rfind("^done,", 0) == 0) {
                    MiNode root = parseMiRecordTuple(rec, 6);
                    if (const MiNode* bkpt = root.get("bkpt")) {
                        verified = true;
                        std::string numStr = bkpt->getStr("number");
                        std::string lineStr = bkpt->getStr("line");
                        try { if (!numStr.empty()) gdbId = std::stoi(numStr); } catch (...) {}
                        try { if (!lineStr.empty()) actualLine = std::stoi(lineStr); } catch (...) {}
                        if (gdbId > 0) newIds.push_back(gdbId);
                    }
                } else if (rec.rfind("^error,", 0) == 0) {
                    MiNode root = parseMiRecordTuple(rec, 7);
                    errMsg = root.getStr("msg", "Failed to set breakpoint");
                }
            }
            if (gdbId > 0 && !sp.hitCondition.empty()) {
                try {
                    int hitCount = std::stoi(sp.hitCondition);
                    if (hitCount > 1) {
                        sendMiCommand("-break-after " + std::to_string(gdbId) + " " + std::to_string(hitCount - 1));
                    }
                } catch (...) {}
            }
        }
        lsp::JsonValue::Object bpObj{
            {"verified", lsp::JsonValue(verified)},
            {"line", lsp::JsonValue(actualLine)}
        };
        if (gdbId > 0) bpObj["id"] = lsp::JsonValue(gdbId);
        if (!errMsg.empty()) bpObj["message"] = lsp::JsonValue(errMsg);
        bpResp.push_back(lsp::JsonValue(std::move(bpObj)));
    }
    if (!newIds.empty()) {
        m_gdbBpIdsByFile[srcPath] = std::move(newIds);
    }
    return lsp::JsonValue(std::move(bpResp));
}

void DapServer::handleMiStopOutput(const std::string& miOut, std::vector<std::string>& replies) {
    std::istringstream iss(miOut);
    std::string rec;
    bool stoppedEmitted = false;
    while (std::getline(iss, rec)) {
        if (!rec.empty() && rec.back() == '\r') rec.pop_back();
        if (rec.empty() || isGdbPromptLine(rec)) continue;

        if (rec[0] == '@' && rec.size() >= 2 && rec[1] == '"') {
            size_t p = 1;
            std::string targetOut = parseMiCString(rec, p);
            replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                {"category", lsp::JsonValue("stdout")},
                {"output", lsp::JsonValue(targetOut)}
            }).serialize());
            continue;
        }
        if (rec.rfind("^error,", 0) == 0) {
            MiNode err = parseMiRecordTuple(rec, 7);
            replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                {"category", lsp::JsonValue("stderr")},
                {"output", lsp::JsonValue(err.getStr("msg") + "\n")}
            }).serialize());
            continue;
        }
        if (rec[0] != '~' && rec[0] != '&' && rec[0] != '=' && rec[0] != '*' && rec[0] != '^') {
            replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                {"category", lsp::JsonValue("stdout")},
                {"output", lsp::JsonValue(rec + "\n")}
            }).serialize());
            continue;
        }

        if (rec.rfind("*stopped,", 0) == 0) {
            MiNode st = parseMiRecordTuple(rec, 9);
            std::string reason = st.getStr("reason");
            int threadId = 1;
            try {
                std::string tidStr = st.getStr("thread-id", "1");
                threadId = std::stoi(tidStr);
            } catch (...) {}

            if (reason == "exited-normally") {
                replies.push_back(makeEvent("exited", lsp::JsonValue::Object{
                    {"exitCode", lsp::JsonValue(0)}
                }).serialize());
                replies.push_back(makeEvent("terminated", lsp::JsonValue::Object{}).serialize());
                stoppedEmitted = true;
            } else if (reason == "exited") {
                int exitCode = 0;
                try {
                    std::string ec = st.getStr("exit-code", "0");
                    exitCode = std::stoi(ec, nullptr, 0);
                } catch (...) {}
                replies.push_back(makeEvent("exited", lsp::JsonValue::Object{
                    {"exitCode", lsp::JsonValue(exitCode)}
                }).serialize());
                replies.push_back(makeEvent("terminated", lsp::JsonValue::Object{}).serialize());
                stoppedEmitted = true;
            } else {
                std::string dapReason = "pause";
                if (reason == "breakpoint-hit") {
                    dapReason = m_entryStopPending ? "entry" : "breakpoint";
                    m_entryStopPending = false;
                } else if (reason == "end-stepping-range" || reason == "function-finished") {
                    dapReason = "step";
                } else if (reason == "signal-received") {
                    dapReason = "exception";
                }
                lsp::JsonValue::Object body{
                    {"reason", lsp::JsonValue(dapReason)},
                    {"threadId", lsp::JsonValue(threadId)},
                    {"allThreadsStopped", lsp::JsonValue(true)}
                };
                std::string bkptNo = st.getStr("bkptno");
                if (!bkptNo.empty()) {
                    try {
                        body["hitBreakpointIds"] = lsp::JsonValue::Array{lsp::JsonValue(std::stoi(bkptNo))};
                    } catch (...) {}
                }
                replies.push_back(makeEvent("stopped", lsp::JsonValue(std::move(body))).serialize());
                stoppedEmitted = true;
            }
        }
    }
    (void)stoppedEmitted;
}

std::vector<std::string> DapServer::handlePacket(const std::string& rawJson) {
    std::vector<std::string> replies;
    lsp::JsonValue req = lsp::JsonValue::parse(rawJson);
    if (!req.isObject()) return replies;

    int reqSeq = static_cast<int>(req["seq"].asInt(1));
    std::string cmd = req["command"].asString();
    const lsp::JsonValue& args = req["arguments"];

    if (cmd == "initialize") {
        m_initialized = true;
        lsp::JsonValue caps = lsp::JsonValue::Object{
            {"supportsConfigurationDoneRequest", lsp::JsonValue(true)},
            {"supportsConditionalBreakpoints", lsp::JsonValue(true)},
            {"supportsHitConditionalBreakpoints", lsp::JsonValue(true)},
            {"supportsFunctionBreakpoints", lsp::JsonValue(false)},
            {"supportsTerminateRequest", lsp::JsonValue(true)},
            {"supportsEvaluateForHovers", lsp::JsonValue(true)},
            {"supportsStepBack", lsp::JsonValue(false)}
        };
        replies.push_back(makeResponse(reqSeq, cmd, true, caps).serialize());
        replies.push_back(makeEvent("initialized", lsp::JsonValue()).serialize());
        return replies;
    }

    if (cmd == "launch") {
        m_stopOnEntry = args["stopOnEntry"].asBool(false);
        m_entryStopPending = false;
        m_gdbBpIdsByFile.clear();
        std::string prog = args["program"].asString();
        m_executablePath = args["executable"].asString();
        std::string compilerOverride = args["compilerPath"].asString();
        m_optLevel = args["optLevel"].asString("0");
        if (m_optLevel.empty()) m_optLevel = args["optimization"].asString("0");
        if (m_optLevel.empty()) m_optLevel = "0";
        std::vector<std::string> progArgs;
        if (args["args"].isArray()) {
            for (const auto& a : args["args"].asArray()) {
                progArgs.push_back(a.asString());
            }
        }

        if (m_executablePath.empty() && !prog.empty()) {
            std::filesystem::path p(prog);
            if (p.extension() == ".sph") {
                if (!std::filesystem::exists(p)) {
                    replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
                        "Source program not found: " + prog).serialize());
                    return replies;
                }
                std::filesystem::path candidate = p.parent_path() / (p.stem().string() +
#if defined(_WIN32)
                    ".exe"
#else
                    ""
#endif
                );
                m_executablePath = candidate.string();
                std::string sphcExe = resolveCompilerPath(compilerOverride);
                replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                    {"category", lsp::JsonValue("console")},
                    {"output", lsp::JsonValue("Compiling " + prog + " with debug symbols (-g)...\n")}
                }).serialize());
                ProcessOptions opts;
                opts.captureStdout = true;
                opts.captureStderr = true;
                std::vector<std::string> buildArgs{"build", "-g"};
                if (m_optLevel == "1" || m_optLevel == "2" || m_optLevel == "3") {
                    buildArgs.push_back("-O" + m_optLevel);
                    replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                        {"category", lsp::JsonValue("console")},
                        {"output", lsp::JsonValue("Note: debugging -O" + m_optLevel + " build; some variables may be optimized out or register-allocated.\n")}
                    }).serialize());
                }
                buildArgs.push_back(prog);
                buildArgs.push_back("-o");
                buildArgs.push_back(m_executablePath);
                ProcessResult buildRes = Process::run(sphcExe, buildArgs, opts);
                if (!buildRes.started || buildRes.exitCode != 0) {
                    std::string errMsg = buildRes.stderrData + buildRes.stdoutData;
                    if (errMsg.empty()) {
                        errMsg = "Failed to compile " + prog + " (exit code " + std::to_string(buildRes.exitCode) + ")";
                    }
                    replies.push_back(makeEvent("output", lsp::JsonValue::Object{
                        {"category", lsp::JsonValue("stderr")},
                        {"output", lsp::JsonValue(errMsg + "\n")}
                    }).serialize());
                    replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{}, errMsg).serialize());
                    return replies;
                }
            } else {
                m_executablePath = prog;
            }
        }

        if (m_executablePath.empty() || !std::filesystem::exists(m_executablePath)) {
            replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
                "Debug executable not found: " + m_executablePath).serialize());
            return replies;
        }

        if (!spawnGdbMi(m_executablePath, progArgs)) {
            replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
                "Failed to launch GDB MI2 debugger for: " + m_executablePath).serialize());
            return replies;
        }

        if (m_stopOnEntry) {
            std::string entryBkpt = sendMiCommand("-break-insert -t main");
            if (entryBkpt.find("^done") != std::string::npos) {
                m_entryStopPending = true;
            }
        }

        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        return replies;
    }

    if (cmd == "setBreakpoints") {
        std::string srcPath = args["source"]["path"].asString();
        std::vector<int> lines;
        std::vector<BreakpointSpec> specs;
        for (const auto& bp : args["breakpoints"].asArray()) {
            int ln = static_cast<int>(bp["line"].asInt(0));
            if (ln > 0) {
                lines.push_back(ln);
                BreakpointSpec sp;
                sp.sourcePath = srcPath;
                sp.line = ln;
                sp.condition = bp["condition"].asString();
                sp.hitCondition = bp["hitCondition"].asString();
                specs.push_back(std::move(sp));
            }
        }
        if (!srcPath.empty()) {
            m_breakpoints[srcPath] = lines;
            m_breakpointSpecs[srcPath] = specs;
        }
        lsp::JsonValue bpArr = applyFileBreakpoints(srcPath, specs);
        replies.push_back(makeResponse(reqSeq, cmd, true,
            lsp::JsonValue::Object{{"breakpoints", std::move(bpArr)}}).serialize());
        return replies;
    }

    if (cmd == "configurationDone") {
        // Apply any breakpoints registered before launch completed and emit breakpoint status updates
        for (const auto& [srcPath, specs] : m_breakpointSpecs) {
            if (m_gdbBpIdsByFile.find(srcPath) == m_gdbBpIdsByFile.end()) {
                lsp::JsonValue resolved = applyFileBreakpoints(srcPath, specs);
                for (const auto& bpItem : resolved.asArray()) {
                    replies.push_back(makeEvent("breakpoint", lsp::JsonValue::Object{
                        {"reason", lsp::JsonValue("changed")},
                        {"breakpoint", bpItem}
                    }).serialize());
                }
            }
        }
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        if (m_mi && m_mi->active) {
            std::string runOut = runMiExecAndWait("-exec-run");
            handleMiStopOutput(runOut, replies);
        }
        return replies;
    }

    if (cmd == "threads") {
        lsp::JsonValue body = lsp::JsonValue::Object{
            {"threads", lsp::JsonValue::Array{
                lsp::JsonValue::Object{{"id", lsp::JsonValue(1)}, {"name", lsp::JsonValue("main")}}
            }}
        };
        replies.push_back(makeResponse(reqSeq, cmd, true, body).serialize());
        return replies;
    }

    if (cmd == "stackTrace") {
        std::string mi = sendMiCommand("-stack-list-frames");
        lsp::JsonValue::Array frames;
        std::istringstream iss(mi);
        std::string rec;
        while (std::getline(iss, rec)) {
            if (rec.rfind("^done,", 0) == 0) {
                MiNode root = parseMiRecordTuple(rec, 6);
                if (const MiNode* stack = root.get("stack")) {
                    for (const auto& fr : stack->items) {
                        int level = 0;
                        int lineNum = 1;
                        try { level = std::stoi(fr.getStr("level", "0")); } catch (...) {}
                        try { lineNum = std::max(1, std::stoi(fr.getStr("line", "1"))); } catch (...) {}
                        std::string funcName = fr.getStr("func", "<unknown>");
                        std::string file = fr.getStr("fullname");
                        if (file.empty()) file = fr.getStr("file");

                        lsp::JsonValue::Object frameObj{
                            {"id", lsp::JsonValue(level)},
                            {"name", lsp::JsonValue(funcName)},
                            {"line", lsp::JsonValue(lineNum)},
                            {"column", lsp::JsonValue(1)}
                        };
                        if (!file.empty()) {
                            frameObj["source"] = lsp::JsonValue::Object{
                                {"name", lsp::JsonValue(std::filesystem::path(file).filename().string())},
                                {"path", lsp::JsonValue(file)}
                            };
                        }
                        frames.push_back(lsp::JsonValue(std::move(frameObj)));
                    }
                }
                break;
            }
        }
        int totalFrames = static_cast<int>(frames.size());
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"stackFrames", lsp::JsonValue(std::move(frames))},
            {"totalFrames", lsp::JsonValue(totalFrames)}
        }).serialize());
        return replies;
    }

    if (cmd == "scopes") {
        int frameId = static_cast<int>(args["frameId"].asInt(0));
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"scopes", lsp::JsonValue::Array{
                lsp::JsonValue::Object{
                    {"name", lsp::JsonValue("Locals")},
                    {"variablesReference", lsp::JsonValue(frameId + 1)},
                    {"expensive", lsp::JsonValue(false)}
                }
            }}
        }).serialize());
        return replies;
    }

    if (cmd == "variables") {
        int varRef = static_cast<int>(args["variablesReference"].asInt(1));
        lsp::JsonValue::Array vars;

        if (varRef >= 100000) {
            auto refIt = m_compoundRefs.find(varRef);
            if (refIt != m_compoundRefs.end() && m_mi && m_mi->active) {
                sendMiCommand("-stack-select-frame " + std::to_string(refIt->second.frameId));
                std::string mi = sendMiCommand("-var-list-children --all-values " + escapeMiArg(refIt->second.miVarObj));
                std::istringstream iss(mi);
                std::string rec;
                while (std::getline(iss, rec)) {
                    if (rec.rfind("^done,", 0) == 0) {
                        MiNode root = parseMiRecordTuple(rec, 6);
                        if (const MiNode* clist = root.get("children")) {
                            for (const auto& ch : clist->items) {
                                std::string childObj = ch.getStr("name");
                                std::string expName = ch.getStr("exp", childObj);
                                std::string vVal = ch.getStr("value", "");
                                std::string vType = ch.getStr("type");
                                std::string numChildStr = ch.getStr("numchild", "0");
                                int numChild = 0;
                                try { numChild = std::stoi(numChildStr); } catch (...) {}
                                int subRef = 0;
                                if (numChild > 0 && !childObj.empty()) {
                                    subRef = m_nextCompoundRef++;
                                    m_compoundRefs[subRef] = CompoundVarRef{refIt->second.frameId, childObj};
                                }
                                lsp::JsonValue::Object obj{
                                    {"name", lsp::JsonValue(expName)},
                                    {"value", lsp::JsonValue(vVal.empty() ? "{...}" : vVal)},
                                    {"variablesReference", lsp::JsonValue(subRef)}
                                };
                                if (!vType.empty()) obj["type"] = lsp::JsonValue(vType);
                                vars.push_back(lsp::JsonValue(std::move(obj)));
                            }
                        }
                        break;
                    }
                }
            }
            replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
                {"variables", lsp::JsonValue(std::move(vars))}
            }).serialize());
            return replies;
        }

        int frameId = (varRef >= 1) ? (varRef - 1) : 0;
        if (varRef >= 1 && m_mi && m_mi->active) {
            sendMiCommand("-stack-select-frame " + std::to_string(frameId));
        }
        std::string mi = sendMiCommand("-stack-list-variables --all-values");
        std::istringstream iss(mi);
        std::string rec;
        while (std::getline(iss, rec)) {
            if (rec.rfind("^done,", 0) == 0) {
                MiNode root = parseMiRecordTuple(rec, 6);
                if (const MiNode* vlist = root.get("variables")) {
                    for (const auto& v : vlist->items) {
                        std::string vName = v.getStr("name");
                        if (vName.empty()) continue;
                        std::string vVal = v.getStr("value", "<unavailable>");
                        std::string vType = v.getStr("type");
                        int childRef = 0;
                        if (m_mi && m_mi->active && !vVal.empty() && (vVal[0] == '{' || vVal[0] == '[')) {
                            childRef = createCompoundVarRef(frameId, vName);
                        }
                        if (!vVal.empty() && vVal[0] == '{') {
                            auto extractMetric = [&](const std::string& key) -> std::string {
                                size_t pos = vVal.find(key + " = ");
                                if (pos == std::string::npos) return "";
                                size_t start = pos + key.size() + 3;
                                size_t end = vVal.find_first_of(",}", start);
                                if (end == std::string::npos) end = vVal.size();
                                while (end > start && vVal[end - 1] == ' ') --end;
                                return vVal.substr(start, end - start);
                            };
                            std::string lenStr = extractMetric("len");
                            std::string capStr = extractMetric("cap");
                            if (!lenStr.empty() && !capStr.empty()) {
                                vVal = "[len=" + lenStr + ", cap=" + capStr + "] " + vVal;
                            } else if (!lenStr.empty()) {
                                vVal = "[len=" + lenStr + "] " + vVal;
                            }
                            if (vVal.size() > 160) {
                                vVal = vVal.substr(0, 157) + "...";
                            }
                        }
                        lsp::JsonValue::Object obj{
                            {"name", lsp::JsonValue(vName)},
                            {"value", lsp::JsonValue(vVal)},
                            {"variablesReference", lsp::JsonValue(childRef)}
                        };
                        if (!vType.empty()) obj["type"] = lsp::JsonValue(vType);
                        vars.push_back(lsp::JsonValue(std::move(obj)));
                    }
                }
                break;
            }
        }
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"variables", lsp::JsonValue(std::move(vars))}
        }).serialize());
        return replies;
    }

    if (cmd == "evaluate") {
        std::string expr = args["expression"].asString();
        if (expr.empty() || !m_mi || !m_mi->active) {
            replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
                "No active debug session or empty expression").serialize());
            return replies;
        }
        int frameId = args["frameId"].isNumber() ? static_cast<int>(args["frameId"].asInt(0)) : 0;
        if (args["frameId"].isNumber()) {
            sendMiCommand("-stack-select-frame " + std::to_string(frameId));
        }
        std::string mi = sendMiCommand("-data-evaluate-expression " + escapeMiArg(expr));
        std::istringstream iss(mi);
        std::string rec;
        while (std::getline(iss, rec)) {
            if (rec.rfind("^done,", 0) == 0) {
                MiNode root = parseMiRecordTuple(rec, 6);
                std::string evalVal = root.getStr("value");
                int childRef = 0;
                if (!evalVal.empty() && (evalVal[0] == '{' || evalVal[0] == '[')) {
                    childRef = createCompoundVarRef(frameId, expr);
                }
                replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
                    {"result", lsp::JsonValue(evalVal)},
                    {"variablesReference", lsp::JsonValue(childRef)}
                }).serialize());
                return replies;
            }
            if (rec.rfind("^error,", 0) == 0) {
                MiNode root = parseMiRecordTuple(rec, 7);
                replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
                    root.getStr("msg", "Evaluation failed")).serialize());
                return replies;
            }
        }
        replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue::Object{},
            "No response from GDB").serialize());
        return replies;
    }

    if (cmd == "pause") {
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        if (m_mi && m_mi->active) {
            std::string stopOut = runMiExecAndWait("-exec-interrupt", 2000);
            if (!stopOut.empty()) {
                handleMiStopOutput(stopOut, replies);
            }
        } else {
            replies.push_back(makeEvent("stopped", lsp::JsonValue::Object{
                {"reason", lsp::JsonValue("pause")},
                {"threadId", lsp::JsonValue(1)},
                {"allThreadsStopped", lsp::JsonValue(true)}
            }).serialize());
        }
        return replies;
    }

    if (cmd == "continue" || cmd == "next" || cmd == "stepIn" || cmd == "stepOut") {
        clearCompoundRefs();
        replies.push_back(makeResponse(reqSeq, cmd, true,
            lsp::JsonValue::Object{{"allThreadsContinued", lsp::JsonValue(true)}}).serialize());
        if (m_mi && m_mi->active) {
            std::string miCmd = (cmd == "continue") ? "-exec-continue"
                              : (cmd == "next")     ? "-exec-next"
                              : (cmd == "stepIn")   ? "-exec-step"
                                                    : "-exec-finish";
            std::string stopOut = runMiExecAndWait(miCmd);
            handleMiStopOutput(stopOut, replies);
        } else {
            replies.push_back(makeEvent("terminated", lsp::JsonValue::Object{}).serialize());
        }
        return replies;
    }

    if (cmd == "disconnect" || cmd == "terminate") {
        clearCompoundRefs();
        stopGdb();
        m_exitRequested = true;
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        replies.push_back(makeEvent("terminated", lsp::JsonValue::Object{}).serialize());
        return replies;
    }

    replies.push_back(makeResponse(reqSeq, cmd, false, lsp::JsonValue(), "Unsupported DAP command: " + cmd).serialize());
    return replies;
}

} // namespace sph::dap

