#pragma once

#include "compiler/manifest/Manifest.hpp"
#include "compiler/package/Lockfile.hpp"
#include "compiler/package/SemVer.hpp"
#include <filesystem>
#include <string>
#include <vector>

namespace sph {

enum class ProjectTemplate {
    CLI,
    GUI,
    Web,
    Lib
};

class PackageManager {
public:
    PackageManager() = default;

    // Create a new project directory with specified template layout
    static bool createProject(const std::string& projectName,
                             const std::filesystem::path& parentDir,
                             ProjectTemplate tmpl,
                             std::string& errorMsg);

    // Create a new project directory with standard layout (default CLI)
    static bool createProject(const std::string& projectName,
                             const std::filesystem::path& parentDir,
                             std::string& errorMsg) {
        return createProject(projectName, parentDir, ProjectTemplate::CLI, errorMsg);
    }

    // Initialize an existing directory with sph.toml
    static bool initProject(const std::filesystem::path& targetDir,
                            std::string& errorMsg);

    // Add a dependency to sph.toml
    static bool addDependency(const std::filesystem::path& manifestPath,
                             const std::string& depName,
                             const std::string& location,
                             bool isGit,
                             std::string& errorMsg);

    // List dependencies from a manifest file or directory
    static std::vector<Dependency> listDependencies(const std::filesystem::path& path,
                                                    std::string& errorMsg);

    // Generate or update sph.lock for a project
    static bool generateLockfile(const std::filesystem::path& projectDir,
                                 std::string& errorMsg);

    // Verify existing sph.lock against disk files, pinned git commits, and SemVer constraints
    static bool verifyLockfile(const std::filesystem::path& projectDir,
                               std::string& errorMsg,
                               const std::string& ed25519PubkeyHex = "");

    // Verify a detached RFC 8032 Ed25519 hex signature (128 hex chars) over data using 32-byte public key (64 hex chars)
    static bool verifyEd25519SignatureHex(const std::string& data,
                                          const std::string& signatureHex,
                                          const std::string& publicKeyHex);

    // Resolve git HEAD commit hash for a repository URL or local repo path
    static std::string resolveGitHeadCommit(const std::string& gitUrl);

    // Restore / fetch git dependencies into .sph_deps checking out pinned commit SHAs
    static bool restoreDependencies(const std::filesystem::path& projectDir,
                                    std::string& errorMsg);
};

} // namespace sph
