#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace sph {

struct ProcessOptions {
    std::filesystem::path workingDir;
    std::vector<std::pair<std::string, std::string>> envOverrides;
    bool captureStdout = false;
    bool captureStderr = false;
    bool redirectStderrToNull = false;
    uint32_t timeoutMs = 0; // 0 = wait indefinitely
};

struct ProcessResult {
    int exitCode = -1;
    bool started = false;
    bool timedOut = false;
    std::string stdoutData;
    std::string stderrData;
};

class Process {
public:
    /// Locate an executable in PATH (or verify an explicit path).
    [[nodiscard]] static std::string findExecutable(const std::string& name);

    /// Execute a program directly via CreateProcessW / execvp without invoking a shell.
    [[nodiscard]] static ProcessResult run(const std::string& executable,
                                           const std::vector<std::string>& args,
                                           const ProcessOptions& options = {});

    /// Run a program and return the first trimmed output line on exit code 0.
    [[nodiscard]] static std::string runCaptureFirstLine(const std::string& executable,
                                                         const std::vector<std::string>& args,
                                                         const ProcessOptions& options = {});

    /// Validate a library name passed via -l<lib> (rejects whitespace, flags, shell metacharacters).
    [[nodiscard]] static bool isValidLibraryName(std::string_view lib);

    /// Validate a comma-separated sanitizer mode list passed via --sanitize=<modes>.
    [[nodiscard]] static bool isValidSanitizerList(std::string_view modes);

    /// Format a single Windows CreateProcess argument using CommandLineToArgvW quoting rules.
    [[nodiscard]] static std::string quoteWindowsArg(std::string_view arg);
};

} // namespace sph

