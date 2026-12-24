#pragma once

#include "compiler/optimizer/Pass.hpp"
#include "compiler/target/Target.hpp"
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace sph {

struct IncrementalCacheKeyInput {
    std::filesystem::path sourcePath;
    Target target;
    OptimizationLevel optLevel = OptimizationLevel::O0;
    bool forceDynamic = false;
    bool debugInfo = false;
    bool checkBounds = true;
    bool useLlvmBackend = false;
    std::string sanitizeFlags;
};

struct CachedBuildArtifact {
    std::string keyHex;
    std::filesystem::path objPath;
    std::filesystem::path irPath;
    bool linkNet = false;
    bool needsGui = false;
    bool needsAsync = false;
    bool needsCompat = false;
};

class IncrementalCache {
public:
    explicit IncrementalCache(std::filesystem::path cacheDir = ".sph_cache")
        : m_cacheDir(std::move(cacheDir)) {}

    [[nodiscard]] std::string computeKey(const IncrementalCacheKeyInput& input) const;
    [[nodiscard]] std::optional<CachedBuildArtifact> lookup(const std::string& keyHex) const;
    bool storeObject(const std::string& keyHex,
                     const std::filesystem::path& objSrcPath,
                     const std::string& irText,
                     bool needsNet,
                     bool needsGui,
                     bool needsAsync,
                     bool needsCompat) const;
    [[nodiscard]] const std::filesystem::path& getCacheDir() const noexcept { return m_cacheDir; }

private:
    std::filesystem::path m_cacheDir;
};

} // namespace sph

