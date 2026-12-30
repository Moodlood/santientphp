#include "compiler/source/ImportResolver.hpp"
#include <cstdlib>
#include <unordered_set>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif !defined(__EMSCRIPTEN__)
#include <unistd.h>
#endif

namespace sph {

namespace {

bool isRegularFileSafe(const std::filesystem::path& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec);
}

bool isDirSafe(const std::filesystem::path& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(p, ec) && std::filesystem::is_directory(p, ec);
}

} // namespace

std::filesystem::path ImportResolver::getExecutableDir() {
#if defined(_WIN32)
    wchar_t buffer[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buffer).parent_path();
    }
#elif defined(__APPLE__)
    char buffer[1024];
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) == 0) {
        std::error_code ec;
        auto canon = std::filesystem::canonical(buffer, ec);
        if (!ec && !canon.empty()) return canon.parent_path();
    }
#elif !defined(__EMSCRIPTEN__)
    char buffer[1024];
    ssize_t len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len > 0) {
        buffer[len] = '\0';
        std::error_code ec;
        auto canon = std::filesystem::canonical(buffer, ec);
        if (!ec && !canon.empty()) return canon.parent_path();
    }
#endif
    return {};
}

std::vector<std::filesystem::path> ImportResolver::getStdlibSearchRoots(const std::filesystem::path& fromFile) {
    std::vector<std::filesystem::path> roots;
    std::unordered_set<std::string> seen;

    auto pushRoot = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        std::error_code ec;
        std::filesystem::path norm = std::filesystem::weakly_canonical(p, ec);
        std::string key = (ec ? p.lexically_normal() : norm).generic_string();
        if (seen.insert(key).second) {
            roots.push_back(p);
        }
    };

    std::error_code ec;
    std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!cwd.empty()) {
        pushRoot(cwd / "stdlib");
    }

    if (!fromFile.empty()) {
        std::filesystem::path cur = fromFile.has_parent_path() ? fromFile.parent_path() : cwd;
        for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
            pushRoot(cur / "stdlib");
            auto parent = cur.parent_path();
            if (parent == cur) break;
            cur = parent;
        }
    }

    if (!cwd.empty()) {
        std::filesystem::path cur = cwd;
        for (int depth = 0; depth < 4 && !cur.empty(); ++depth) {
            pushRoot(cur / "stdlib");
            auto parent = cur.parent_path();
            if (parent == cur) break;
            cur = parent;
        }
    }

    std::filesystem::path exeDir = getExecutableDir();
    if (!exeDir.empty()) {
        pushRoot(exeDir / "stdlib");
        pushRoot(exeDir.parent_path() / "stdlib");
        pushRoot(exeDir.parent_path().parent_path() / "stdlib");
        pushRoot(exeDir.parent_path() / "share" / "santientphp" / "stdlib");
    }

    if (const char* sphHome = std::getenv("SPH_HOME")) {
        if (*sphHome) pushRoot(std::filesystem::path(sphHome) / "stdlib");
    }
    if (const char* sphHome2 = std::getenv("SANTIENTPHP_HOME")) {
        if (*sphHome2) pushRoot(std::filesystem::path(sphHome2) / "stdlib");
    }

#if defined(_WIN32)
    pushRoot("C:/Program Files/SantientPHP/stdlib");
    pushRoot("C:/SantientPHP/stdlib");
#elif !defined(__EMSCRIPTEN__)
    pushRoot("/usr/local/share/santientphp/stdlib");
    pushRoot("/usr/share/santientphp/stdlib");
#endif

    std::vector<std::filesystem::path> existing;
    for (const auto& r : roots) {
        if (isDirSafe(r)) {
            existing.push_back(r);
        }
    }
    return existing;
}

std::optional<std::filesystem::path> ImportResolver::resolveImportPath(
    const std::string& importPath,
    const std::filesystem::path& fromFile,
    const std::vector<std::filesystem::path>& extraIncludePaths) {
    if (importPath.empty()) return std::nullopt;

    std::error_code ec;
    std::filesystem::path baseDir = fromFile.has_parent_path() ? fromFile.parent_path() : std::filesystem::current_path(ec);

    if (!baseDir.empty()) {
        auto relCand = baseDir / importPath;
        if (isRegularFileSafe(relCand)) return relCand;
    }

    std::filesystem::path direct(importPath);
    if (isRegularFileSafe(direct)) return direct;

    for (const auto& incDir : extraIncludePaths) {
        if (incDir.empty()) continue;
        auto cand = incDir / importPath;
        if (isRegularFileSafe(cand)) return cand;
    }

    std::string subPath = importPath;
    if (subPath.rfind("std/", 0) == 0) {
        subPath = subPath.substr(4);
    } else if (subPath.rfind("stdlib/", 0) == 0) {
        subPath = subPath.substr(7);
    }

    for (const auto& root : getStdlibSearchRoots(fromFile)) {
        auto cand1 = root / importPath;
        if (isRegularFileSafe(cand1)) return cand1;
        auto cand2 = root / subPath;
        if (isRegularFileSafe(cand2)) return cand2;
        auto cand3 = root / "std" / subPath;
        if (isRegularFileSafe(cand3)) return cand3;
    }

    return std::nullopt;
}

} // namespace sph

