#include "DapServer.hpp"
#include "compiler/common/Process.hpp"
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <sstream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sph::dap {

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

bool DapServer::spawnGdbMi(const std::string& executablePath, const std::vector<std::string>& /*args*/) {
    stopGdb();
    std::string gdbExe = Process::findExecutable("gdb");
    if (gdbExe.empty()) return false;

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
    return true;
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
    return true;
#endif
}

std::string DapServer::sendMiCommand(const std::string& miCmd) {
    if (!m_mi || !m_mi->active) return "";
    std::string line = miCmd + "\n";
    std::string out;
#if defined(_WIN32)
    DWORD written = 0;
    WriteFile(m_mi->childInWrite, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    char buf[1024];
    DWORD avail = 0;
    for (int tries = 0; tries < 50; ++tries) {
        if (!PeekNamedPipe(m_mi->childOutRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) {
            if (out.find("(gdb)") != std::string::npos) break;
            Sleep(15);
            continue;
        }
        DWORD readBytes = 0;
        if (ReadFile(m_mi->childOutRead, buf, sizeof(buf) - 1, &readBytes, nullptr) && readBytes > 0) {
            out.append(buf, readBytes);
            if (out.find("(gdb)") != std::string::npos) break;
        }
    }
#else
    (void)write(m_mi->toChild[1], line.data(), line.size());
    char buf[1024];
    ssize_t n = read(m_mi->fromChild[0], buf, sizeof(buf) - 1);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
#endif
    return out;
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
            {"supportsFunctionBreakpoints", lsp::JsonValue(false)},
            {"supportsTerminateRequest", lsp::JsonValue(true)},
            {"supportsStepBack", lsp::JsonValue(false)}
        };
        replies.push_back(makeResponse(reqSeq, cmd, true, caps).serialize());
        replies.push_back(makeEvent("initialized", lsp::JsonValue()).serialize());
        return replies;
    }

    if (cmd == "launch") {
        m_stopOnEntry = args["stopOnEntry"].asBool(false);
        std::string prog = args["program"].asString();
        m_executablePath = args["executable"].asString();
        if (m_executablePath.empty() && !prog.empty()) {
            std::filesystem::path p(prog);
            std::filesystem::path candidate = p.parent_path() / (p.stem().string() +
#if defined(_WIN32)
                ".exe"
#else
                ""
#endif
            );
            m_executablePath = candidate.string();
        }
        if (!m_executablePath.empty() && std::filesystem::exists(m_executablePath)) {
            spawnGdbMi(m_executablePath, {});
            if (m_stopOnEntry) {
                sendMiCommand("-break-insert main");
            }
        }
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        return replies;
    }

    if (cmd == "setBreakpoints") {
        std::string srcPath = args["source"]["path"].asString();
        std::vector<int> lines;
        lsp::JsonValue::Array bpResp;
        for (const auto& bp : args["breakpoints"].asArray()) {
            int ln = static_cast<int>(bp["line"].asInt(0));
            if (ln > 0) {
                lines.push_back(ln);
                if (m_mi && m_mi->active && !srcPath.empty()) {
                    sendMiCommand("-break-insert " + srcPath + ":" + std::to_string(ln));
                }
                bpResp.push_back(lsp::JsonValue::Object{
                    {"verified", lsp::JsonValue(true)},
                    {"line", lsp::JsonValue(ln)}
                });
            }
        }
        if (!srcPath.empty()) {
            m_breakpoints[srcPath] = std::move(lines);
        }
        replies.push_back(makeResponse(reqSeq, cmd, true,
            lsp::JsonValue::Object{{"breakpoints", lsp::JsonValue(std::move(bpResp))}}).serialize());
        return replies;
    }

    if (cmd == "configurationDone") {
        if (m_mi && m_mi->active) {
            sendMiCommand("-exec-run");
        }
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{}).serialize());
        if (m_stopOnEntry) {
            replies.push_back(makeEvent("stopped", lsp::JsonValue::Object{
                {"reason", lsp::JsonValue("entry")},
                {"threadId", lsp::JsonValue(1)}
            }).serialize());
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
        (void)mi;
        lsp::JsonValue::Array frames;
        frames.push_back(lsp::JsonValue::Object{
            {"id", lsp::JsonValue(0)},
            {"name", lsp::JsonValue("main")},
            {"line", lsp::JsonValue(1)},
            {"column", lsp::JsonValue(1)}
        });
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"stackFrames", lsp::JsonValue(std::move(frames))},
            {"totalFrames", lsp::JsonValue(1)}
        }).serialize());
        return replies;
    }

    if (cmd == "scopes") {
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"scopes", lsp::JsonValue::Array{
                lsp::JsonValue::Object{
                    {"name", lsp::JsonValue("Locals")},
                    {"variablesReference", lsp::JsonValue(1)},
                    {"expensive", lsp::JsonValue(false)}
                }
            }}
        }).serialize());
        return replies;
    }

    if (cmd == "variables") {
        std::string mi = sendMiCommand("-stack-list-variables --all-values");
        (void)mi;
        replies.push_back(makeResponse(reqSeq, cmd, true, lsp::JsonValue::Object{
            {"variables", lsp::JsonValue::Array{}}
        }).serialize());
        return replies;
    }

    if (cmd == "continue" || cmd == "next" || cmd == "stepIn" || cmd == "stepOut") {
        if (m_mi && m_mi->active) {
            if (cmd == "continue") sendMiCommand("-exec-continue");
            else if (cmd == "next") sendMiCommand("-exec-next");
            else if (cmd == "stepIn") sendMiCommand("-exec-step");
            else sendMiCommand("-exec-finish");
        }
        replies.push_back(makeResponse(reqSeq, cmd, true,
            lsp::JsonValue::Object{{"allThreadsContinued", lsp::JsonValue(true)}}).serialize());
        replies.push_back(makeEvent("stopped", lsp::JsonValue::Object{
            {"reason", lsp::JsonValue("step")},
            {"threadId", lsp::JsonValue(1)}
        }).serialize());
        return replies;
    }

    if (cmd == "disconnect" || cmd == "terminate") {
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

