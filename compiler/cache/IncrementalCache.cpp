#include "IncrementalCache.hpp"
#include "compiler/optimizer/Pass.hpp"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <regex>
#include <sstream>
#include <unordered_set>

extern "C" {
#include "runtime/core/sha256.h"
}

namespace sph {

namespace {

std::optional<std::string> readWholeFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void collectTransitiveImports(const std::filesystem::path& filePath,
                              std::unordered_set<std::string>& visited,
                              std::vector<std::filesystem::path>& outFiles) {
    std::error_code ec;
    std::filesystem::path canon = std::filesystem::weakly_canonical(filePath, ec);
    std::string key = ec ? filePath.string() : canon.string();
    if (!visited.insert(key).second) return;
    outFiles.push_back(filePath);

    auto content = readWholeFile(filePath);
    if (!content) return;

    static const std::regex importRe(R"(\b(?:import|include|require)\s+\"([^\"]+)\")");
    std::sregex_iterator it(content->begin(), content->end(), importRe);
    std::sregex_iterator end;
    std::filesystem::path baseDir = filePath.has_parent_path() ? filePath.parent_path() : std::filesystem::current_path();
    for (; it != end; ++it) {
        std::string rel = (*it)[1].str();
        std::vector<std::filesystem::path> candidates = {
            baseDir / rel,
            std::filesystem::path("stdlib") / rel,
            std::filesystem::path("stdlib/std") / rel
        };
        for (const auto& c : candidates) {
            if (std::filesystem::exists(c, ec) && std::filesystem::is_regular_file(c, ec)) {
                collectTransitiveImports(c, visited, outFiles);
                break;
            }
        }
    }
}

void feedLengthPrefixed(sph_sha256_ctx* ctx, const std::string& data) {
    uint64_t len = static_cast<uint64_t>(data.size());
    sph_sha256_update(ctx, reinterpret_cast<const uint8_t*>(&len), sizeof(len));
    if (!data.empty()) {
        sph_sha256_update(ctx, reinterpret_cast<const uint8_t*>(data.data()), data.size());
    }
}

} // namespace

std::string IncrementalCache::computeKey(const IncrementalCacheKeyInput& input) const {
    sph_sha256_ctx ctx;
    sph_sha256_init(&ctx);

    feedLengthPrefixed(&ctx, "santientphp-0.3.0");
    feedLengthPrefixed(&ctx, input.target.getCanonicalTriple());
    feedLengthPrefixed(&ctx, optimizationLevelToString(input.optLevel));
    std::string flags =
        std::string(input.forceDynamic ? "D1" : "D0") +
        (input.debugInfo ? "G1" : "G0") +
        (input.checkBounds ? "B1" : "B0") +
        (input.useLlvmBackend ? "L1" : "L0") +
        ":" + input.sanitizeFlags;
    feedLengthPrefixed(&ctx, flags);

    std::unordered_set<std::string> visited;
    std::vector<std::filesystem::path> files;
    collectTransitiveImports(input.sourcePath, visited, files);
    std::sort(files.begin(), files.end());

    for (const auto& f : files) {
        feedLengthPrefixed(&ctx, f.filename().string());
        auto body = readWholeFile(f);
        feedLengthPrefixed(&ctx, body ? *body : "");
    }

    uint8_t digest[32];
    sph_sha256_final(&ctx, digest);
    std::ostringstream hex;
    hex << std::hex << std::setfill('0');
    for (uint8_t b : digest) {
        hex << std::setw(2) << static_cast<unsigned>(b);
    }
    return hex.str();
}

std::optional<CachedBuildArtifact> IncrementalCache::lookup(const std::string& keyHex) const {
    std::error_code ec;
    std::filesystem::path objPath = m_cacheDir / (keyHex + ".o");
    std::filesystem::path metaPath = m_cacheDir / (keyHex + ".meta");
    std::filesystem::path irPath = m_cacheDir / (keyHex + ".sphir");
    if (!std::filesystem::exists(objPath, ec) || !std::filesystem::exists(metaPath, ec)) {
        return std::nullopt;
    }

    auto meta = readWholeFile(metaPath);
    if (!meta || meta->size() < 4) return std::nullopt;

    CachedBuildArtifact art;
    art.keyHex = keyHex;
    art.objPath = objPath;
    art.irPath = irPath;
    art.linkNet = (*meta)[0] == '1';
    art.needsGui = (*meta)[1] == '1';
    art.needsAsync = (*meta)[2] == '1';
    art.needsCompat = (*meta)[3] == '1';
    return art;
}

bool IncrementalCache::storeObject(const std::string& keyHex,
                                   const std::filesystem::path& objSrcPath,
                                   const std::string& irText,
                                   bool needsNet,
                                   bool needsGui,
                                   bool needsAsync,
                                   bool needsCompat) const {
    std::error_code ec;
    std::filesystem::create_directories(m_cacheDir, ec);
    if (ec) return false;

    std::filesystem::path objDst = m_cacheDir / (keyHex + ".o");
    std::filesystem::path metaDst = m_cacheDir / (keyHex + ".meta");
    std::filesystem::path irDst = m_cacheDir / (keyHex + ".sphir");

    std::filesystem::copy_file(objSrcPath, objDst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) return false;

    {
        std::ofstream irOut(irDst, std::ios::binary | std::ios::trunc);
        if (irOut.is_open()) {
            irOut.write(irText.data(), static_cast<std::streamsize>(irText.size()));
        }
    }

    std::ofstream metaOut(metaDst, std::ios::binary | std::ios::trunc);
    if (!metaOut.is_open()) return false;
    metaOut << (needsNet ? '1' : '0')
            << (needsGui ? '1' : '0')
            << (needsAsync ? '1' : '0')
            << (needsCompat ? '1' : '0') << '\n';
    return true;
}

} // namespace sph

