#include "compiler/package/PackageManager.hpp"
#include "compiler/common/Process.hpp"
#include "runtime/core/ed25519.h"
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace sph {

namespace {

bool isValidProjectName(std::string_view name) {
    if (name.empty()) return false;
    for (char c : name) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

bool isHexCommitHash(std::string_view s) {
    if (s.size() < 7 || s.size() > 64) return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool isHexString(std::string_view s, size_t expectedLen) {
    if (s.size() != expectedLen) return false;
    for (char c : s) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    }
    return true;
}

bool decodeHexBytes(std::string_view hex, uint8_t* out, size_t expectedBytes) {
    if (!isHexString(hex, expectedBytes * 2)) return false;
    auto nibble = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
        return static_cast<uint8_t>(c - 'A' + 10);
    };
    for (size_t i = 0; i < expectedBytes; ++i) {
        out[i] = static_cast<uint8_t>((nibble(hex[i * 2]) << 4) | nibble(hex[i * 2 + 1]));
    }
    return true;
}

bool isSafeRelativeSubpath(const std::filesystem::path& baseDir, const std::filesystem::path& candidate) {
    std::error_code ec;
    auto absBase = std::filesystem::weakly_canonical(baseDir, ec);
    if (ec || absBase.empty()) return false;
    auto absCand = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || absCand.empty()) return false;
    auto rel = std::filesystem::relative(absCand, absBase, ec);
    if (ec || rel.empty()) return false;
    auto s = rel.generic_string();
    if (s == ".." || s.rfind("../", 0) == 0) return false;
    // Also reject symlinks inside baseDir whose resolved canonical target escapes absBase
    for (std::filesystem::path p = candidate; !p.empty(); p = p.parent_path()) {
        std::error_code symEc;
        if (std::filesystem::is_symlink(p, symEc)) {
            auto symResolved = std::filesystem::canonical(p, symEc);
            if (symEc) return false;
            auto symRel = std::filesystem::relative(symResolved, absBase, symEc);
            if (symEc || symRel.empty()) return false;
            auto ss = symRel.generic_string();
            if (ss == ".." || ss.rfind("../", 0) == 0) return false;
        }
        if (p == baseDir || p == absBase || p == p.root_path()) break;
    }
    return true;
}

bool isSafeShellArg(std::string_view s) {
    for (char c : s) {
        if (c == '"' || c == '\'' || c == ';' || c == '&' || c == '|' || c == '`' || c == '$' ||
            c == '\r' || c == '\n' || c == '\0') {
            return false;
        }
    }
    return !s.empty();
}

bool isAllowedGitSource(std::string_view url) {
    if (!isSafeShellArg(url)) return false;
    if (url.rfind("https://", 0) == 0 || url.rfind("ssh://", 0) == 0 ||
        url.rfind("git@", 0) == 0 || url.rfind("file://", 0) == 0) {
        return true;
    }
    // Reject unencrypted network schemes (http://, git://) to prevent MITM tampering
    if (url.rfind("http://", 0) == 0 || url.rfind("git://", 0) == 0) {
        return false;
    }
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(url), ec);
}

} // namespace

bool PackageManager::createProject(const std::string& projectName,
                                  const std::filesystem::path& parentDir,
                                  ProjectTemplate tmpl,
                                  std::string& errorMsg) {
    if (!isValidProjectName(projectName)) {
        errorMsg = "Invalid project name '" + projectName + "'. Use alphanumeric characters, dashes, and underscores.";
        return false;
    }

    std::filesystem::path projectDir = parentDir / projectName;
    if (std::filesystem::exists(projectDir)) {
        errorMsg = "Directory already exists: " + projectDir.string();
        return false;
    }

    std::error_code ec;
    std::filesystem::path srcDir = projectDir / "src";
    if (!std::filesystem::create_directories(srcDir, ec)) {
        errorMsg = "Failed to create directory structure: " + ec.message();
        return false;
    }

    std::string entryFile = (tmpl == ProjectTemplate::Lib) ? "src/lib.sph" : "src/main.sph";
    std::string subsystem = (tmpl == ProjectTemplate::GUI) ? "windows" : "console";

    // 1. sph.toml
    {
        std::ofstream toml(projectDir / "sph.toml");
        if (!toml.is_open()) {
            errorMsg = "Failed to create sph.toml";
            return false;
        }
        toml << "[project]\n"
             << "name = \"" << projectName << "\"\n"
             << "version = \"0.1.0\"\n"
             << "entry = \"" << entryFile << "\"\n\n"
             << "[compiler]\n"
             << "language_version = \"0.3\"\n\n"
             << "[target]\n"
             << "triple = \"host\"\n\n"
             << "[build]\n"
             << "mode = \"debug\"\n"
             << "optimization = \"0\"\n"
             << "subsystem = \"" << subsystem << "\"\n\n"
             << "[dependencies]\n";
    }

    // 2. Entry source file
    {
        std::filesystem::path sourcePath = projectDir / entryFile;
        std::ofstream file(sourcePath);
        if (!file.is_open()) {
            errorMsg = "Failed to create " + entryFile;
            return false;
        }

        switch (tmpl) {
            case ProjectTemplate::CLI:
                file << "<?php\n\n"
                     << "fn main(): i32 {\n"
                     << "    println(\"Hello from " << projectName << "!\");\n"
                     << "    return 0;\n"
                     << "}\n";
                break;
            case ProjectTemplate::GUI:
                file << "<?php\n"
                     << "import \"std/gui.sph\";\n\n"
                     << "fn main(): i32 {\n"
                     << "    let win = window_create(\"" << projectName << "\", 800, 600);\n"
                     << "    window_show(win);\n"
                     << "    window_destroy(win);\n"
                     << "    return 0;\n"
                     << "}\n";
                break;
            case ProjectTemplate::Web:
                file << "<?php\n"
                     << "import \"std/net.sph\";\n"
                     << "import \"std/json.sph\";\n\n"
                     << "fn main(): i32 {\n"
                     << "    println(\"SPH web microservice listening on port 8080...\");\n"
                     << "    return 0;\n"
                     << "}\n";
                break;
            case ProjectTemplate::Lib:
                file << "<?php\n\n"
                     << "fn add(a: i32, b: i32): i32 {\n"
                     << "    return a + b;\n"
                     << "}\n";
                break;
        }
    }

    // 3. .gitignore
    {
        std::ofstream gitignore(projectDir / ".gitignore");
        if (gitignore.is_open()) {
            gitignore << "build/\nbin/\n*.exe\n*.o\n*.a\n*.s\n*.ll\n";
        }
    }

    // 4. README.md
    {
        std::ofstream readme(projectDir / "README.md");
        if (readme.is_open()) {
            readme << "# " << projectName << "\n\n"
                   << "A SantientPHP native project.\n\n"
                   << "## Build & Run\n\n"
                   << "```powershell\n"
                   << "sphc build\n"
                   << "sphc run\n"
                   << "```\n";
        }
    }

    return true;
}

bool PackageManager::initProject(const std::filesystem::path& targetDir,
                                 std::string& errorMsg) {
    std::filesystem::path manifestPath = targetDir / "sph.toml";
    if (std::filesystem::exists(manifestPath)) {
        errorMsg = "sph.toml already exists in " + targetDir.string();
        return false;
    }

    std::string projName = targetDir.filename().string();
    if (projName.empty() || projName == ".") {
        projName = "app";
    }

    std::ofstream toml(manifestPath);
    if (!toml.is_open()) {
        errorMsg = "Failed to create sph.toml in " + targetDir.string();
        return false;
    }

    toml << "[project]\n"
         << "name = \"" << projName << "\"\n"
         << "version = \"0.1.0\"\n"
         << "entry = \"main.sph\"\n\n"
         << "[compiler]\n"
         << "language_version = \"0.3\"\n\n"
         << "[target]\n"
         << "triple = \"host\"\n\n"
         << "[build]\n"
         << "mode = \"debug\"\n"
         << "optimization = \"0\"\n\n"
         << "[dependencies]\n";

    return true;
}

bool PackageManager::addDependency(const std::filesystem::path& pathOrDir,
                                  const std::string& depName,
                                  const std::string& location,
                                  bool isGit,
                                  std::string& errorMsg) {
    std::filesystem::path manifestPath = pathOrDir;
    if (std::filesystem::is_directory(pathOrDir)) {
        manifestPath = pathOrDir / "sph.toml";
    }

    if (!std::filesystem::exists(manifestPath)) {
        errorMsg = "Could not find sph.toml at " + manifestPath.string();
        return false;
    }

    std::ifstream in(manifestPath);
    if (!in.is_open()) {
        errorMsg = "Could not open " + manifestPath.string();
        return false;
    }

    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    std::string depEntry;
    if (isGit) {
        depEntry = depName + " = { git = \"" + location + "\" }";
    } else {
        depEntry = depName + " = { path = \"" + location + "\" }";
    }

    // Check if [dependencies] exists
    size_t depSectionPos = content.find("[dependencies]");
    if (depSectionPos != std::string::npos) {
        size_t lineEnd = content.find('\n', depSectionPos);
        if (lineEnd == std::string::npos) {
            content += "\n" + depEntry + "\n";
        } else {
            content.insert(lineEnd + 1, depEntry + "\n");
        }
    } else {
        content += "\n[dependencies]\n" + depEntry + "\n";
    }

    std::ofstream out(manifestPath, std::ios::trunc);
    if (!out.is_open()) {
        errorMsg = "Could not write to " + manifestPath.string();
        return false;
    }

    out << content;
    return true;
}

std::vector<Dependency> PackageManager::listDependencies(const std::filesystem::path& path,
                                                        std::string& errorMsg) {
    std::filesystem::path manifestPath = path;
    if (std::filesystem::is_directory(path)) {
        manifestPath = path / "sph.toml";
    }

    auto manifest = Manifest::fromFile(manifestPath.string());
    if (!manifest) {
        errorMsg = "Could not read manifest at " + manifestPath.string();
        return {};
    }

    return manifest->dependencies;
}

bool PackageManager::generateLockfile(const std::filesystem::path& projectDir,
                                     std::string& errorMsg) {
    std::filesystem::path manifestPath = projectDir / "sph.toml";
    auto manifest = Manifest::fromFile(manifestPath.string());
    if (!manifest) {
        errorMsg = "Cannot generate lockfile: missing or invalid " + manifestPath.string();
        return false;
    }

    Lockfile lockfile;
    lockfile.version = 1;

    for (const auto& dep : manifest->dependencies) {
        LockedPackage pkg;
        pkg.name = dep.name;
        pkg.version = dep.version.empty() ? "0.1.0" : dep.version;

        if (!dep.path.empty()) {
            pkg.source = "path:" + dep.path;
            std::filesystem::path depDir = projectDir / dep.path;
            if (!isSafeRelativeSubpath(projectDir, depDir) || !std::filesystem::exists(depDir)) {
                errorMsg = "Cannot lock path dependency '" + dep.name + "': directory not found or unsafe (" + dep.path + ")";
                return false;
            }
            pkg.checksum = Lockfile::computeDirSha256(depDir);
            if (!isHexString(pkg.checksum, 64)) {
                errorMsg = "Failed to compute SHA-256 checksum for path dependency '" + dep.name + "'";
                return false;
            }
        } else if (!dep.gitUrl.empty()) {
            pkg.source = "git:" + dep.gitUrl;
            pkg.commit = resolveGitHeadCommit(dep.gitUrl);
            if (pkg.commit.empty()) {
                errorMsg = "Failed to resolve Git HEAD commit for dependency '" + dep.name + "' (" + dep.gitUrl + ")";
                return false;
            }
            pkg.checksum = Lockfile::computeSha256(dep.name + "@" + dep.gitUrl + "#" + pkg.commit);
        } else {
            pkg.source = "registry:" + dep.name;
            pkg.checksum = Lockfile::computeSha256(dep.name + "@" + pkg.version);
        }

        lockfile.addOrUpdatePackage(std::move(pkg));
    }

    std::filesystem::path lockPath = projectDir / "sph.lock";
    if (!lockfile.toFile(lockPath)) {
        errorMsg = "Failed to write lockfile to " + lockPath.string();
        return false;
    }

    return true;
}

bool PackageManager::verifyEd25519SignatureHex(const std::string& data,
                                               const std::string& signatureHex,
                                               const std::string& publicKeyHex) {
    uint8_t sig[64];
    uint8_t pk[32];
    if (!decodeHexBytes(signatureHex, sig, 64)) return false;
    if (!decodeHexBytes(publicKeyHex, pk, 32)) return false;
    return sph_ed25519_verify(sig, reinterpret_cast<const uint8_t*>(data.data()), data.size(), pk) == 1;
}

bool PackageManager::verifyLockfile(const std::filesystem::path& projectDir,
                                   std::string& errorMsg,
                                   const std::string& ed25519PubkeyHex) {
    std::filesystem::path lockPath = projectDir / "sph.lock";
    auto lockfile = Lockfile::fromFile(lockPath);
    if (!lockfile) {
        errorMsg = "Lockfile not found at " + lockPath.string();
        return false;
    }

    auto manifest = Manifest::fromFile((projectDir / "sph.toml").string());
    if (manifest) {
        for (const auto& dep : manifest->dependencies) {
            if (!lockfile->findPackage(dep.name)) {
                errorMsg = "Lockfile missing declared dependency '" + dep.name + "' from sph.toml";
                return false;
            }
        }
    }

    for (size_t i = 0; i < lockfile->packages.size(); ++i) {
        const auto& pkg = lockfile->packages[i];
        if (!isValidProjectName(pkg.name)) {
            errorMsg = "Invalid package name in lockfile: '" + pkg.name + "'";
            return false;
        }
        if (!isHexString(pkg.checksum, 64)) {
            errorMsg = "Invalid or missing SHA-256 checksum in lockfile for '" + pkg.name + "'";
            return false;
        }
        for (size_t j = 0; j < i; ++j) {
            if (lockfile->packages[j].name == pkg.name) {
                errorMsg = "Duplicate package entry in lockfile: '" + pkg.name + "'";
                return false;
            }
        }
        if (manifest) {
            for (const auto& dep : manifest->dependencies) {
                if (dep.name == pkg.name) {
                    if (!dep.version.empty()) {
                        auto req = VersionReq::parse(dep.version);
                        auto ver = SemVer::parse(pkg.version);
                        if (!ver || (req && !req->matches(*ver))) {
                            errorMsg = "SemVer constraint mismatch for '" + pkg.name + "': locked " +
                                       pkg.version + " does not satisfy '" + dep.version + "'";
                            return false;
                        }
                    }
                    std::string expectedSource =
                        !dep.path.empty() ? ("path:" + dep.path) :
                        (!dep.gitUrl.empty() ? ("git:" + dep.gitUrl) : ("registry:" + dep.name));
                    if (!pkg.source.empty() && pkg.source != expectedSource) {
                        errorMsg = "Dependency substitution mismatch for '" + pkg.name +
                                   "': expected '" + expectedSource + "', found '" + pkg.source + "'";
                        return false;
                    }
                }
            }
        }
        if (!ed25519PubkeyHex.empty()) {
            if (pkg.signature.empty()) {
                errorMsg = "Missing Ed25519 signature for package '" + pkg.name + "'";
                return false;
            }
            if (!verifyEd25519SignatureHex(pkg.checksum, pkg.signature, ed25519PubkeyHex)) {
                errorMsg = "Ed25519 signature verification failed for package '" + pkg.name + "'";
                return false;
            }
        }
        if (pkg.source.rfind("path:", 0) == 0) {
            std::string relPath = pkg.source.substr(5);
            std::filesystem::path depDir = projectDir / relPath;
            if (!isSafeRelativeSubpath(projectDir, depDir)) {
                errorMsg = "Unsafe path dependency escaping project root for '" + pkg.name + "'";
                return false;
            }
            if (!std::filesystem::exists(depDir)) {
                errorMsg = "Package '" + pkg.name + "' not found on disk at " + depDir.string();
                return false;
            }
            std::string currentChecksum = Lockfile::computeDirSha256(depDir);
            if (currentChecksum != pkg.checksum) {
                errorMsg = "Integrity check failed for package '" + pkg.name + "': checksum mismatch";
                return false;
            }
        } else if (pkg.source.rfind("git:", 0) == 0) {
            if (pkg.commit.empty() || !isHexCommitHash(pkg.commit)) {
                errorMsg = "Missing or invalid pinned commit SHA for git package '" + pkg.name + "'";
                return false;
            }
            std::filesystem::path checkoutDir = projectDir / ".sph_deps" / pkg.name;
            if (!isSafeRelativeSubpath(projectDir / ".sph_deps", checkoutDir)) {
                errorMsg = "Unsafe dependency checkout path for '" + pkg.name + "'";
                return false;
            }
            if (std::filesystem::exists(checkoutDir / ".git")) {
                std::string head = Process::runCaptureFirstLine(
                    "git", {"-C", checkoutDir.string(), "rev-parse", "HEAD"});
                if (!head.empty() && head != pkg.commit) {
                    errorMsg = "Integrity check failed for git package '" + pkg.name + "': pinned commit mismatch (expected " +
                               pkg.commit + ", found " + head + ")";
                    return false;
                }
                ProcessOptions stOpts;
                stOpts.captureStdout = true;
                auto stRes = Process::run("git", {"-C", checkoutDir.string(), "status", "--porcelain"}, stOpts);
                if (stRes.started && stRes.exitCode == 0 && !stRes.stdoutData.empty()) {
                    errorMsg = "Integrity check failed for git package '" + pkg.name + "': working tree modified";
                    return false;
                }
                if (!pkg.treeChecksum.empty()) {
                    std::string treeHash = Lockfile::computeDirSha256(checkoutDir);
                    if (treeHash != pkg.treeChecksum) {
                        errorMsg = "Integrity check failed for git package '" + pkg.name + "': tree checksum mismatch";
                        return false;
                    }
                }
            }
        }
    }

    return true;
}

std::string PackageManager::resolveGitHeadCommit(const std::string& gitUrl) {
    if (!isSafeShellArg(gitUrl)) return "";

    std::error_code ec;
    if (std::filesystem::exists(gitUrl, ec)) {
        std::string localSha = Process::runCaptureFirstLine(
            "git", {"-C", gitUrl, "rev-parse", "HEAD"});
        if (isHexCommitHash(localSha)) {
            return localSha;
        }
    }

    // Avoid remote network hangs on synthetic example URLs unless it's file:// or explicit local repo
    if (gitUrl.rfind("file://", 0) == 0 || gitUrl.find("example.com") == std::string::npos) {
        ProcessOptions opts;
        opts.captureStdout = true;
        opts.redirectStderrToNull = true;
        opts.envOverrides = {{"GIT_TERMINAL_PROMPT", "0"}};
        std::string line = Process::runCaptureFirstLine("git", {"ls-remote", "--", gitUrl, "HEAD"}, opts);
        size_t tab = line.find('\t');
        if (tab != std::string::npos) {
            std::string sha = line.substr(0, tab);
            if (isHexCommitHash(sha)) {
                return sha;
            }
        }
    }

    return "";
}

bool PackageManager::restoreDependencies(const std::filesystem::path& projectDir,
                                         std::string& errorMsg) {
    std::filesystem::path lockPath = projectDir / "sph.lock";
    auto lockfile = Lockfile::fromFile(lockPath);
    if (!lockfile) {
        errorMsg = "Lockfile not found at " + lockPath.string();
        return false;
    }

    std::filesystem::path depsRoot = projectDir / ".sph_deps";
    std::error_code ec;
    std::filesystem::create_directories(depsRoot, ec);

    for (const auto& pkg : lockfile->packages) {
        if (!isValidProjectName(pkg.name)) {
            errorMsg = "Invalid package name in lockfile: '" + pkg.name + "'";
            return false;
        }
        if (pkg.source.rfind("git:", 0) == 0) {
            std::string url = pkg.source.substr(4);
            if (!isAllowedGitSource(url)) {
                errorMsg = "Unsafe or unencrypted git URL in lockfile for '" + pkg.name + "' (use https://, ssh://, or local path)";
                return false;
            }
            std::filesystem::path target = depsRoot / pkg.name;
            if (!isSafeRelativeSubpath(depsRoot, target)) {
                errorMsg = "Unsafe checkout path for package '" + pkg.name + "'";
                return false;
            }
            if (!std::filesystem::exists(target / ".git")) {
                auto cloneRes = Process::run("git", {"clone", "--quiet", "--", url, target.string()});
                if (!cloneRes.started || cloneRes.exitCode != 0) {
                    errorMsg = "Failed to clone git dependency '" + pkg.name + "' from " + url;
                    return false;
                }
            }
            if (!pkg.commit.empty()) {
                if (!isHexCommitHash(pkg.commit)) {
                    errorMsg = "Invalid commit SHA in lockfile for '" + pkg.name + "'";
                    return false;
                }
                auto coRes = Process::run("git", {"-C", target.string(), "checkout", "--quiet", "--detach", pkg.commit});
                if (!coRes.started || coRes.exitCode != 0) {
                    errorMsg = "Failed to checkout pinned commit " + pkg.commit + " for '" + pkg.name + "'";
                    return false;
                }
            }
        }
    }

    return verifyLockfile(projectDir, errorMsg);
}

} // namespace sph
