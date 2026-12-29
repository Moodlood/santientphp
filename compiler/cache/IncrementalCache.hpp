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
    bool noPie = false;
    bool isGui = false;
    std::string sanitizeFlags;
    std::string compilerAbiTag;
    int64_t memoryLimitBytes = 0;
    int64_t arenaInitialBytes = 0;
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

struct IncrementalCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t stores = 0;
    uint64_t corruptRejected = 0;
    uint64_t evictions = 0;
    uint64_t entries = 0;
    uint64_t totalBytes = 0;
};

class IncrementalCache {
public:
    explicit IncrementalCache(std::filesystem::path cacheDir = ".sph_cache",
                              size_t maxEntries = 512,
                              uint64_t maxBytes = 128ULL * 1024ULL * 1024ULL)
        : m_cacheDir(std::move(cacheDir)), m_maxEntries(maxEntries), m_maxBytes(maxBytes) {}

    [[nodiscard]] std::string computeKey(const IncrementalCacheKeyInput& input) const;
    [[nodiscard]] std::optional<CachedBuildArtifact> lookup(const std::string& keyHex) const;
    bool storeObject(const std::string& keyHex,
                     const std::filesystem::path& objSrcPath,
                     const std::string& irText,
                     bool needsNet,
                     bool needsGui,
                     bool needsAsync,
                     bool needsCompat) const;
    void evictIfNeeded() const;
    [[nodiscard]] IncrementalCacheStats getStats() const;
    [[nodiscard]] const std::filesystem::path& getCacheDir() const noexcept { return m_cacheDir; }

private:
    std::filesystem::path m_cacheDir;
    size_t m_maxEntries;
    uint64_t m_maxBytes;
    mutable uint64_t m_hits = 0;
    mutable uint64_t m_misses = 0;
    mutable uint64_t m_stores = 0;
    mutable uint64_t m_corruptRejected = 0;
    mutable uint64_t m_evictions = 0;
};

} // namespace sph

