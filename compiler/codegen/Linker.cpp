#include "Linker.hpp"
#include "compiler/common/Process.hpp"
#include <chrono>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace sph {

namespace {

std::string formatCommandForDiagnostics(const std::string& exe, const std::vector<std::string>& args) {
    std::ostringstream oss;
    oss << Process::quoteWindowsArg(exe);
    for (const auto& a : args) {
        oss << ' ' << Process::quoteWindowsArg(a);
    }
    return oss.str();
}

#ifdef SPH_SANITIZE_LINK_FLAGS
void splitSanitizerTokens(const std::string& sanitizeFlags, std::vector<std::string>& outArgs) {
    std::istringstream iss(sanitizeFlags);
    std::string tok;
    while (iss >> tok) {
        if (!tok.empty()) {
            outArgs.push_back(tok);
        }
    }
}
#endif

bool validateLinkerInputs(const std::vector<std::string>& extraLibs,
                          const std::string& sanitizeFlags,
                          std::string& errorMsg) {
    for (const auto& lib : extraLibs) {
        if (!Process::isValidLibraryName(lib)) {
            errorMsg = "invalid library name '" + lib + "' passed via -l";
            return false;
        }
    }
    if (!sanitizeFlags.empty() && !Process::isValidSanitizerList(sanitizeFlags)) {
        errorMsg = "invalid sanitizer mode list '" + sanitizeFlags + "' passed via --sanitize";
        return false;
    }
    return true;
}

} // namespace

std::optional<std::string> Linker::findCrossToolchain(const Target& target) const {
    if (target.isHost()) {
        return "gcc";
    }

    std::vector<std::string> candidates = {
        target.getDefaultLinker(),
        target.getCrossCompilerPrefix() + "gcc",
        "clang"
    };

    for (const auto& cand : candidates) {
        if (cand.empty()) continue;
        if (!Process::findExecutable(cand).empty()) {
            return cand;
        }
    }

    return std::nullopt;
}

bool Linker::linkExecutable(const std::filesystem::path& asmPath,
                           const std::filesystem::path& outputPath,
                           const std::filesystem::path& runtimeLibPath,
                           std::string& errorMsg,
                           const std::string& optLevel,
                           bool debugInfo,
                           const Target& target,
                           bool isGui,
                           const std::filesystem::path& guiLibPath,
                           const std::filesystem::path& resourceObjPath,
                           const std::vector<std::string>& extraLibs,
                           const std::vector<std::filesystem::path>& libSearchPaths) const {
    std::vector<std::filesystem::path> libs;
    if (!runtimeLibPath.empty()) {
        libs.push_back(runtimeLibPath);
    }
    bool linkNet = runtimeLibPath.filename() != "libsph_core.a";
    return linkExecutable(asmPath, outputPath, libs, errorMsg, optLevel, debugInfo,
                          target, isGui, guiLibPath, resourceObjPath, extraLibs, libSearchPaths, linkNet);
}

bool Linker::linkExecutable(const std::filesystem::path& asmPath,
                           const std::filesystem::path& outputPath,
                           const std::vector<std::filesystem::path>& runtimeLibPaths,
                           std::string& errorMsg,
                           const std::string& /*optLevel*/,
                           bool debugInfo,
                           const Target& target,
                           bool isGui,
                           const std::filesystem::path& guiLibPath,
                           const std::filesystem::path& resourceObjPath,
                           const std::vector<std::string>& extraLibs,
                           const std::vector<std::filesystem::path>& libSearchPaths,
                           bool linkNetwork,
                           const std::string& sanitizeFlags,
                           bool noPie) const {
    if (!validateLinkerInputs(extraLibs, sanitizeFlags, errorMsg)) {
        return false;
    }

    std::string tool;
    if (target.isHost()) {
        static std::mutex s_hostToolMutex;
        static std::string cachedHostTool;
        std::lock_guard<std::mutex> lock(s_hostToolMutex);
        if (cachedHostTool.empty()) {
            std::string found = Process::findExecutable("gcc");
            if (!found.empty()) {
                cachedHostTool = found;
            } else {
                cachedHostTool = "gcc";
#if defined(_WIN32)
                if (std::filesystem::exists("C:\\msys64\\ucrt64\\bin\\gcc.exe")) {
                    cachedHostTool = "C:\\msys64\\ucrt64\\bin\\gcc.exe";
                } else if (std::filesystem::exists("C:\\msys64\\mingw64\\bin\\gcc.exe")) {
                    cachedHostTool = "C:\\msys64\\mingw64\\bin\\gcc.exe";
                }
#endif
            }
        }
        tool = cachedHostTool;
    } else {
        auto crossToolOpt = findCrossToolchain(target);
        if (!crossToolOpt) {
            errorMsg = "cross-compilation to target '" + target.getCanonicalTriple() +
                       "' requires a cross-compiler (such as " + target.getDefaultLinker() +
                       " or clang) which was not found in PATH. Target assembly was generated at: " +
                       asmPath.string();
            return false;
        }
        tool = *crossToolOpt;
    }

    std::vector<std::string> args;
    if (!target.isHost() && tool == "clang") {
        args.push_back("--target=" + target.getLLVMTriple());
    }
    if (debugInfo) {
        args.push_back("-g");
    } else {
#ifdef SPH_SANITIZE_LINK_FLAGS
        args.push_back("-pipe");
#else
        args.push_back("-s");
        args.push_back("-pipe");
        if (target.getOS() == TargetOS::MacOS) {
            args.push_back("-Wl,-dead_strip");
        } else {
            args.push_back("-Wl,--gc-sections");
        }
#endif
    }
#ifdef SPH_SANITIZE_LINK_FLAGS
    if (target.isHost() && sanitizeFlags.empty()) {
        splitSanitizerTokens(SPH_SANITIZE_LINK_FLAGS, args);
    }
#endif
#ifdef SPH_COVERAGE_ENABLED
    if (target.isHost()) {
        args.emplace_back("--coverage");
    }
#endif
    if (target.isHost() && !sanitizeFlags.empty()) {
        args.push_back("-fsanitize=" + sanitizeFlags);
    }
    for (const auto& searchPath : libSearchPaths) {
        args.push_back("-L" + searchPath.string());
    }
    args.push_back(asmPath.string());

    for (const auto& rtLib : runtimeLibPaths) {
        if (!rtLib.empty() && std::filesystem::exists(rtLib)) {
            args.push_back(rtLib.string());
        }
    }
    const bool hasGuiLib = !guiLibPath.empty() && std::filesystem::exists(guiLibPath);
    if (hasGuiLib) {
        args.push_back(guiLibPath.string());
    }
    if (!resourceObjPath.empty() && std::filesystem::exists(resourceObjPath)) {
        args.push_back(resourceObjPath.string());
    }

    if (target.isWindows()) {
        if (isGui) {
            args.push_back("-mwindows");
        }
        args.push_back("-static-libgcc");
        args.push_back("-Wl,--dynamicbase");
        args.push_back("-Wl,--high-entropy-va");
        args.push_back("-Wl,--nxcompat");
        if (isGui || hasGuiLib) {
            for (const char* l : {"-lcomctl32", "-lcomdlg32", "-lgdi32", "-luser32",
                                  "-lopengl32", "-lole32", "-luuid", "-lwinmm"}) {
                args.emplace_back(l);
            }
            if (linkNetwork) args.emplace_back("-lws2_32");
        } else {
            if (linkNetwork) args.emplace_back("-lws2_32");
        }
    } else if (target.getOS() == TargetOS::MacOS) {
        args.emplace_back("-lpthread");
        args.emplace_back("-ldl");
        args.emplace_back("-lm");
    } else {
        // Linux ELF hardening: PIE + Full RELRO + non-executable stack
#ifdef SPH_SANITIZE_LINK_FLAGS
        const bool isTsan = target.isHost() && std::string(SPH_SANITIZE_LINK_FLAGS).find("thread") != std::string::npos;
#else
        const bool isTsan = false;
#endif
        if (noPie) {
            args.emplace_back("-no-pie");
        } else if (!isTsan && sanitizeFlags.empty()) {
            args.emplace_back("-pie");
        }
        args.emplace_back("-Wl,-z,relro,-z,now");
        args.emplace_back("-Wl,-z,noexecstack");
        args.emplace_back("-lpthread");
        args.emplace_back("-ldl");
        args.emplace_back("-lm");
        if (isGui || hasGuiLib) {
            args.emplace_back("-lX11");
            args.emplace_back("-lGL");
        }
    }

    for (const auto& lib : extraLibs) {
        args.push_back("-l" + lib);
    }

    args.emplace_back("-o");
    args.push_back(outputPath.string());

    std::error_code ec;
    for (int r = 0; r < 5; ++r) {
        std::filesystem::remove(outputPath, ec);
        if (!std::filesystem::exists(outputPath, ec)) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }

    auto res = Process::run(tool, args);
    if (!res.started || res.exitCode != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::filesystem::remove(outputPath, ec);
        res = Process::run(tool, args);
    }

    if (!res.started || res.exitCode != 0) {
        errorMsg = "linker command failed with exit code " + std::to_string(res.exitCode) + ": " +
                   formatCommandForDiagnostics(tool, args);
        return false;
    }

    if (!std::filesystem::exists(outputPath, ec)) {
        errorMsg = "linker reported success but output executable not found: " + outputPath.string();
        return false;
    }

    return true;
}

bool Linker::linkLLVMExecutable(const std::filesystem::path& llvmIrPath,
                                const std::filesystem::path& outputPath,
                                const std::vector<std::filesystem::path>& runtimeLibPaths,
                                std::string& errorMsg,
                                const std::string& optLevel,
                                bool debugInfo,
                                const Target& target,
                                bool isGui,
                                const std::filesystem::path& guiLibPath,
                                const std::filesystem::path& resourceObjPath,
                                const std::vector<std::string>& extraLibs,
                                const std::vector<std::filesystem::path>& libSearchPaths,
                                bool linkNetwork,
                                const std::string& sanitizeFlags,
                                bool noPie) const {
    if (!validateLinkerInputs(extraLibs, sanitizeFlags, errorMsg)) {
        return false;
    }

    std::string clangPath = Process::findExecutable("clang");
#if defined(_WIN32)
    if (clangPath.empty() && std::filesystem::exists("C:\\msys64\\ucrt64\\bin\\clang.exe")) {
        clangPath = "C:\\msys64\\ucrt64\\bin\\clang.exe";
    } else if (clangPath.empty() && std::filesystem::exists("C:\\Program Files\\LLVM\\bin\\clang.exe")) {
        clangPath = "C:\\Program Files\\LLVM\\bin\\clang.exe";
    }
#endif
    if (clangPath.empty()) {
        errorMsg = "LLVM backend (--backend=llvm) requires 'clang' in PATH. LLVM IR was generated at: " + llvmIrPath.string();
        return false;
    }

    std::vector<std::string> args;
    args.emplace_back("-Wno-override-module");
    if (!target.isHost()) {
        args.push_back("--target=" + target.getLLVMTriple());
    }
    if (optLevel.empty()) {
        args.emplace_back("-O0");
    } else if (optLevel[0] == 'O') {
        args.push_back("-" + optLevel);
    } else if (optLevel[0] == '-') {
        args.push_back(optLevel);
    } else {
        args.push_back("-O" + optLevel);
    }
    args.emplace_back(debugInfo ? "-g" : "-s");
#ifdef SPH_COVERAGE_ENABLED
    if (target.isHost()) {
        args.emplace_back("--coverage");
    }
#endif
    if (target.isHost() && !sanitizeFlags.empty()) {
        args.push_back("-fsanitize=" + sanitizeFlags);
    }
    for (const auto& searchPath : libSearchPaths) {
        args.push_back("-L" + searchPath.string());
    }
    args.push_back(llvmIrPath.string());

    for (const auto& rtLib : runtimeLibPaths) {
        if (!rtLib.empty() && std::filesystem::exists(rtLib)) {
            args.push_back(rtLib.string());
        }
    }
    const bool hasGuiLib = !guiLibPath.empty() && std::filesystem::exists(guiLibPath);
    if (hasGuiLib) {
        args.push_back(guiLibPath.string());
    }
    if (!resourceObjPath.empty() && std::filesystem::exists(resourceObjPath)) {
        args.push_back(resourceObjPath.string());
    }

    if (target.isWindows()) {
        if (isGui) args.emplace_back("-mwindows");
        args.emplace_back("-Wl,--dynamicbase");
        args.emplace_back("-Wl,--high-entropy-va");
        args.emplace_back("-Wl,--nxcompat");
        if (isGui || hasGuiLib) {
            for (const char* l : {"-lcomctl32", "-lcomdlg32", "-lgdi32", "-luser32",
                                  "-lopengl32", "-lole32", "-luuid", "-lwinmm"}) {
                args.emplace_back(l);
            }
            if (linkNetwork) args.emplace_back("-lws2_32");
        } else {
            if (linkNetwork) args.emplace_back("-lws2_32");
        }
    } else if (target.getOS() == TargetOS::MacOS) {
        args.emplace_back("-lpthread");
        args.emplace_back("-ldl");
        args.emplace_back("-lm");
    } else {
        if (noPie) {
            args.emplace_back("-no-pie");
        } else if (sanitizeFlags.empty()) {
            args.emplace_back("-pie");
        }
        args.emplace_back("-Wl,-z,relro,-z,now");
        args.emplace_back("-Wl,-z,noexecstack");
        args.emplace_back("-lpthread");
        args.emplace_back("-ldl");
        args.emplace_back("-lm");
        if (isGui || hasGuiLib) {
            args.emplace_back("-lX11");
            args.emplace_back("-lGL");
        }
    }

    for (const auto& lib : extraLibs) {
        args.push_back("-l" + lib);
    }
    args.emplace_back("-o");
    args.push_back(outputPath.string());

    std::error_code ec;
    std::filesystem::remove(outputPath, ec);
    auto res = Process::run(clangPath, args);
    if (!res.started || res.exitCode != 0) {
        errorMsg = "clang LLVM link failed with exit code " + std::to_string(res.exitCode) + ": " +
                   formatCommandForDiagnostics(clangPath, args);
        return false;
    }
    if (!std::filesystem::exists(outputPath, ec)) {
        errorMsg = "clang reported success but output executable not found: " + outputPath.string();
        return false;
    }
    return true;
}

bool Linker::assembleToObject(const std::filesystem::path& asmPath,
                              const std::filesystem::path& objOutPath,
                              std::string& errorMsg,
                              bool debugInfo,
                              const Target& target) const {
    std::string tool;
    if (target.isHost()) {
        std::string found = Process::findExecutable("gcc");
        tool = found.empty() ? "gcc" : found;
    } else {
        auto crossToolOpt = findCrossToolchain(target);
        if (!crossToolOpt) {
            errorMsg = "cross-assembler not found for target '" + target.getCanonicalTriple() + "'";
            return false;
        }
        tool = *crossToolOpt;
    }
    std::vector<std::string> args;
    if (!target.isHost() && tool == "clang") {
        args.push_back("--target=" + target.getLLVMTriple());
    }
    if (debugInfo) args.push_back("-g");
    args.emplace_back("-c");
    args.push_back(asmPath.string());
    args.emplace_back("-o");
    args.push_back(objOutPath.string());
    auto res = Process::run(tool, args);
    if (!res.started || res.exitCode != 0) {
        errorMsg = "assembly failed";
        return false;
    }
    return true;
}

} // namespace sph
