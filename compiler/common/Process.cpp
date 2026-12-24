#include "compiler/common/Process.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sph {

bool Process::isValidLibraryName(std::string_view lib) {
    if (lib.empty() || lib.front() == '-') return false;
    for (char c : lib) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc) || c == '_' || c == '-' || c == '.' || c == '+' || c == ':') {
            continue;
        }
        return false;
    }
    return true;
}

bool Process::isValidSanitizerList(std::string_view modes) {
    if (modes.empty()) return true;
    if (modes.back() == ',') return false;
    size_t start = 0;
    while (start < modes.size()) {
        size_t comma = modes.find(',', start);
        std::string_view item = (comma == std::string_view::npos)
            ? modes.substr(start)
            : modes.substr(start, comma - start);
        if (item.empty()) return false;
        for (char c : item) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (!std::isalnum(uc) && c != '_' && c != '-') {
                return false;
            }
        }
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return true;
}

std::string Process::quoteWindowsArg(std::string_view arg) {
    if (arg.empty()) return "\"\"";
    bool needsQuotes = false;
    for (char c : arg) {
        if (c == ' ' || c == '\t' || c == '"' || c == '\n' || c == '\v') {
            needsQuotes = true;
            break;
        }
    }
    if (!needsQuotes) {
        return std::string(arg);
    }

    std::string out;
    out.push_back('"');
    for (size_t i = 0; i < arg.size(); ++i) {
        size_t backslashes = 0;
        while (i < arg.size() && arg[i] == '\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (arg[i] == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back('"');
    return out;
}

#if defined(_WIN32)

namespace {

std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return std::wstring(s.begin(), s.end());
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string readPipeAll(HANDLE hRead) {
    std::string data;
    char buf[4096];
    DWORD bytesRead = 0;
    while (ReadFile(hRead, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
        data.append(buf, bytesRead);
    }
    return data;
}

} // namespace

std::string Process::findExecutable(const std::string& name) {
    if (name.empty()) return "";
    std::error_code ec;
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
        std::filesystem::path p(name);
        if (std::filesystem::exists(p, ec)) return p.string();
        return "";
    }
    wchar_t buf[MAX_PATH];
    std::wstring wname = utf8ToWide(name);
    DWORD len = SearchPathW(nullptr, wname.c_str(), L".exe", MAX_PATH, buf, nullptr);
    if (len > 0 && len < MAX_PATH) {
        int utf8Len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
        if (utf8Len > 0) {
            std::string res(static_cast<size_t>(utf8Len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), res.data(), utf8Len, nullptr, nullptr);
            return res;
        }
    }
    return "";
}

ProcessResult Process::run(const std::string& executable,
                           const std::vector<std::string>& args,
                           const ProcessOptions& options) {
    ProcessResult result;
    if (executable.empty()) return result;

    std::string resolvedExe = findExecutable(executable);
    if (resolvedExe.empty()) {
        resolvedExe = executable;
    }

    std::string cmdLine = quoteWindowsArg(resolvedExe);
    for (const auto& a : args) {
        cmdLine.push_back(' ');
        cmdLine += quoteWindowsArg(a);
    }
    std::wstring wCmd = utf8ToWide(cmdLine);
    std::vector<wchar_t> cmdBuf(wCmd.begin(), wCmd.end());
    cmdBuf.push_back(L'\0');

    std::wstring wApp = utf8ToWide(resolvedExe);
    std::wstring wDir = options.workingDir.empty() ? L"" : utf8ToWide(options.workingDir.string());

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE outRead = nullptr, outWrite = nullptr;
    HANDLE errRead = nullptr, errWrite = nullptr;
    HANDLE nulHandle = INVALID_HANDLE_VALUE;

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    bool inheritHandles = false;

    if (options.captureStdout || options.captureStderr || options.redirectStderrToNull) {
        si.dwFlags |= STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        inheritHandles = true;

        if (options.captureStdout) {
            if (CreatePipe(&outRead, &outWrite, &sa, 0)) {
                SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
                si.hStdOutput = outWrite;
            }
        }
        if (options.captureStderr) {
            if (CreatePipe(&errRead, &errWrite, &sa, 0)) {
                SetHandleInformation(errRead, HANDLE_FLAG_INHERIT, 0);
                si.hStdError = errWrite;
            }
        } else if (options.redirectStderrToNull) {
            nulHandle = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (nulHandle != INVALID_HANDLE_VALUE) {
                si.hStdError = nulHandle;
            }
        }
    }

    // Apply temporary env overrides safely by building a new environment block if needed
    std::vector<wchar_t> envBlock;
    LPVOID envPtr = nullptr;
    DWORD creationFlags = 0;
    if (!options.envOverrides.empty()) {
        creationFlags |= CREATE_UNICODE_ENVIRONMENT;
        LPWCH currentEnv = GetEnvironmentStringsW();
        std::vector<std::wstring> entries;
        if (currentEnv) {
            const wchar_t* p = currentEnv;
            while (*p) {
                std::wstring entry(p);
                size_t eq = entry.find(L'=');
                std::wstring key = (eq != std::wstring::npos && eq > 0) ? entry.substr(0, eq) : L"";
                bool overridden = false;
                for (const auto& [k, _] : options.envOverrides) {
                    std::wstring wk = utf8ToWide(k);
                    if (!key.empty() && _wcsicmp(key.c_str(), wk.c_str()) == 0) {
                        overridden = true;
                        break;
                    }
                }
                if (!overridden) {
                    entries.push_back(std::move(entry));
                }
                p += wcslen(p) + 1;
            }
            FreeEnvironmentStringsW(currentEnv);
        }
        for (const auto& [k, v] : options.envOverrides) {
            entries.push_back(utf8ToWide(k) + L"=" + utf8ToWide(v));
        }
        for (const auto& e : entries) {
            envBlock.insert(envBlock.end(), e.begin(), e.end());
            envBlock.push_back(L'\0');
        }
        envBlock.push_back(L'\0');
        envPtr = envBlock.data();
    }

    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(
        wApp.c_str(),
        cmdBuf.data(),
        nullptr,
        nullptr,
        inheritHandles ? TRUE : FALSE,
        creationFlags,
        envPtr,
        wDir.empty() ? nullptr : wDir.c_str(),
        &si,
        &pi);

    if (outWrite) CloseHandle(outWrite);
    if (errWrite) CloseHandle(errWrite);
    if (nulHandle != INVALID_HANDLE_VALUE) CloseHandle(nulHandle);

    if (!ok) {
        if (outRead) CloseHandle(outRead);
        if (errRead) CloseHandle(errRead);
        return result;
    }

    result.started = true;
    if (outRead) {
        result.stdoutData = readPipeAll(outRead);
        CloseHandle(outRead);
    }
    if (errRead) {
        result.stderrData = readPipeAll(errRead);
        CloseHandle(errRead);
    }

    DWORD waitMs = options.timeoutMs > 0 ? options.timeoutMs : INFINITE;
    DWORD waitRes = WaitForSingleObject(pi.hProcess, waitMs);
    if (waitRes == WAIT_TIMEOUT) {
        result.timedOut = true;
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
    }

    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    result.exitCode = static_cast<int>(exitCode);

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return result;
}

#else

std::string Process::findExecutable(const std::string& name) {
    if (name.empty()) return "";
    if (name.find('/') != std::string::npos) {
        return access(name.c_str(), X_OK) == 0 ? name : "";
    }
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return "";
    std::stringstream ss(pathEnv);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        std::string full = dir + "/" + name;
        if (access(full.c_str(), X_OK) == 0) {
            return full;
        }
    }
    return "";
}

ProcessResult Process::run(const std::string& executable,
                           const std::vector<std::string>& args,
                           const ProcessOptions& options) {
    ProcessResult result;
    if (executable.empty()) return result;

    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (options.captureStdout && pipe(outPipe) != 0) return result;
    if (options.captureStderr && pipe(errPipe) != 0) {
        if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
        return result;
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (outPipe[0] >= 0) { close(outPipe[0]); close(outPipe[1]); }
        if (errPipe[0] >= 0) { close(errPipe[0]); close(errPipe[1]); }
        return result;
    }

    if (pid == 0) {
        if (!options.workingDir.empty()) {
            if (chdir(options.workingDir.c_str()) != 0) {
                _exit(127);
            }
        }
        for (const auto& [k, v] : options.envOverrides) {
            setenv(k.c_str(), v.c_str(), 1);
        }
        if (options.captureStdout) {
            dup2(outPipe[1], STDOUT_FILENO);
            close(outPipe[0]);
            close(outPipe[1]);
        }
        if (options.captureStderr) {
            dup2(errPipe[1], STDERR_FILENO);
            close(errPipe[0]);
            close(errPipe[1]);
        } else if (options.redirectStderrToNull) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        std::string exeCopy = executable;
        argv.push_back(exeCopy.data());
        std::vector<std::string> argCopies = args;
        for (auto& s : argCopies) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);
        execvp(exeCopy.c_str(), argv.data());
        _exit(127);
    }

    result.started = true;
    if (outPipe[1] >= 0) close(outPipe[1]);
    if (errPipe[1] >= 0) close(errPipe[1]);

    auto drainFd = [](int fd, std::string& dst) {
        char buf[4096];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                dst.append(buf, static_cast<size_t>(n));
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(fd);
    };

    if (outPipe[0] >= 0) drainFd(outPipe[0], result.stdoutData);
    if (errPipe[0] >= 0) drainFd(errPipe[0], result.stderrData);

    int status = 0;
    if (options.timeoutMs > 0) {
        uint32_t waited = 0;
        for (;;) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) break;
            if (r < 0 && errno != EINTR) break;
            if (waited >= options.timeoutMs) {
                result.timedOut = true;
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            usleep(5000);
            waited += 5;
        }
    } else {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    if (WIFEXITED(status)) {
        result.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.exitCode = 128 + WTERMSIG(status);
    }
    return result;
}

#endif

std::string Process::runCaptureFirstLine(const std::string& executable,
                                         const std::vector<std::string>& args,
                                         const ProcessOptions& options) {
    ProcessOptions opts = options;
    opts.captureStdout = true;
    auto res = run(executable, args, opts);
    if (!res.started || res.exitCode != 0) {
        return "";
    }
    std::string line;
    size_t nl = res.stdoutData.find('\n');
    line = (nl == std::string::npos) ? res.stdoutData : res.stdoutData.substr(0, nl);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' ||
                             line.back() == ' ' || line.back() == '\t')) {
        line.pop_back();
    }
    return line;
}

} // namespace sph

