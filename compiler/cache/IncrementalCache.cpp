#include "IncrementalCache.hpp"
#include "compiler/Version.hpp"
#include "compiler/optimizer/Pass.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <thread>
#include <unordered_set>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

extern "C" {
#include "runtime/core/sha256.h"
}

namespace sph {

namespace {

std::string computeBufferSha256(const void* data, size_t size) {
    sph_sha256_ctx ctx;
    sph_sha256_init(&ctx);
    if (data && size > 0) {
        sph_sha256_update(&ctx, reinterpret_cast<const uint8_t*>(data), size);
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

std::optional<std::string> readWholeFile(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return std::nullopt;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) return std::nullopt;
    return oss.str();
}

std::string uniqueTempSuffix() {
    static std::atomic<uint64_t> counter{0};
#if defined(_WIN32)
    auto pid = static_cast<unsigned long>(_getpid());
#else
    auto pid = static_cast<unsigned long>(getpid());
#endif
    auto tidHash = std::hash<std::thread::id>{}(std::this_thread::get_id());
    return ".tmp." + std::to_string(pid) + "." + std::to_string(tidHash) + "." + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

bool writeBufferAtomically(const std::filesystem::path& dst, const void* data, size_t size) {
    std::filesystem::path tmp = dst;
    tmp += uniqueTempSuffix();
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        if (data && size > 0) {
            ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
        }
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::filesystem::remove(dst, ec);
        ec.clear();
        std::filesystem::rename(tmp, dst, ec);
    }
    if (ec) {
        std::error_code rmEc;
        std::filesystem::remove(tmp, rmEc);
        return false;
    }
    return true;
}

struct ScopedCacheDirLock {
    std::filesystem::path lockDir;
    bool locked = false;

    explicit ScopedCacheDirLock(const std::filesystem::path& dir) : lockDir(dir / ".write.lock") {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (int attempt = 0; attempt < 200; ++attempt) {
            if (std::filesystem::create_directory(lockDir, ec)) {
                locked = true;
                return;
            }
            if (std::filesystem::exists(lockDir, ec)) {
                auto mt = std::filesystem::last_write_time(lockDir, ec);
                if (!ec) {
                    auto age = std::filesystem::file_time_type::clock::now() - mt;
                    if (age > std::chrono::seconds(30)) {
                        std::filesystem::remove_all(lockDir, ec);
                        continue;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    ~ScopedCacheDirLock() {
        if (locked) {
            std::error_code ec;
            std::filesystem::remove_all(lockDir, ec);
        }
    }
};

std::optional<std::filesystem::path> resolveImportCandidate(const std::filesystem::path& currentFile, const std::string& rel) {
    std::error_code ec;
    auto isReg = [&](const std::filesystem::path& p) {
        return std::filesystem::exists(p, ec) && std::filesystem::is_regular_file(p, ec);
    };

    std::filesystem::path baseDir = currentFile.has_parent_path() ? currentFile.parent_path() : std::filesystem::current_path(ec);
    if (isReg(baseDir / rel)) return baseDir / rel;
    if (isReg(std::filesystem::path(rel))) return std::filesystem::path(rel);

    std::string stdRel = rel;
    if (stdRel.rfind("stdlib/", 0) == 0) stdRel = stdRel.substr(7);
    else if (stdRel.rfind("std/", 0) == 0) stdRel = stdRel.substr(4);

    std::vector<std::filesystem::path> stdCandidates = {
        std::filesystem::path("stdlib") / rel,
        std::filesystem::path("stdlib") / stdRel,
        std::filesystem::path("stdlib/std") / stdRel,
        baseDir / "stdlib" / stdRel,
        baseDir / "../stdlib" / stdRel
    };
    if (const char* sphHome = std::getenv("SPH_HOME")) {
        stdCandidates.push_back(std::filesystem::path(sphHome) / "stdlib" / stdRel);
    }
    for (const auto& c : stdCandidates) {
        if (isReg(c)) return c;
    }
    return std::nullopt;
}

std::vector<std::string> scanImportPathsFast(const std::string& src) {
    std::vector<std::string> out;
    auto isIdent = [](unsigned char c) -> bool {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    };
    auto isWs = [](unsigned char c) -> bool {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    };
    const size_t n = src.size();
    size_t i = 0;
    while (i < n) {
        char c = src[i];
        if (isWs(static_cast<unsigned char>(c))) {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '/') {
            i += 2;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '#') {
            ++i;
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < n && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/')) ++i;
            i = (i + 1 < n) ? i + 2 : n;
            continue;
        }
        if (c == '"' || c == '\'') {
            char q = c;
            ++i;
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1 < n) ++i;
                ++i;
            }
            if (i < n) ++i;
            continue;
        }
        if (isIdent(static_cast<unsigned char>(c))) {
            size_t start = i;
            while (i < n && isIdent(static_cast<unsigned char>(src[i]))) ++i;
            size_t len = i - start;
            bool isImportKw = (len == 6 && src.compare(start, 6, "import") == 0) ||
                              (len == 7 && (src.compare(start, 7, "include") == 0 ||
                                            src.compare(start, 7, "require") == 0));
            if (isImportKw) {
                size_t j = i;
                while (j < n && isWs(static_cast<unsigned char>(src[j]))) ++j;
                if (j < n && (src[j] == '"' || src[j] == '\'')) {
                    char q = src[j++];
                    size_t strStart = j;
                    while (j < n && src[j] != q && src[j] != '\n') {
                        if (src[j] == '\\' && j + 1 < n) ++j;
                        ++j;
                    }
                    if (j < n && src[j] == q) {
                        out.emplace_back(src.substr(strStart, j - strStart));
                        i = j + 1;
                    }
                }
            }
            continue;
        }
        ++i;
    }
    return out;
}

void collectTransitiveImports(const std::filesystem::path& filePath,
                              std::unordered_set<std::string>& visited,
                              std::vector<std::filesystem::path>& outFiles) {
    std::error_code ec;
    std::filesystem::path canon = std::filesystem::weakly_canonical(filePath, ec);
    std::string key = ec ? filePath.generic_string() : canon.generic_string();
    if (!visited.insert(key).second) return;
    outFiles.push_back(canon.empty() ? filePath : canon);

    auto content = readWholeFile(filePath);
    if (!content) return;

    for (const auto& rel : scanImportPathsFast(*content)) {
        if (auto resolved = resolveImportCandidate(filePath, rel)) {
            collectTransitiveImports(*resolved, visited, outFiles);
        } else {
            outFiles.push_back(std::filesystem::path("__MISSING__") / rel);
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

    feedLengthPrefixed(&ctx, std::string("santientphp-") + SPH_VERSION_STRING);
    feedLengthPrefixed(&ctx, input.compilerAbiTag.empty()
                                 ? (std::string("abi-") + SPH_VERSION_STRING)
                                 : input.compilerAbiTag);
    feedLengthPrefixed(&ctx, input.target.getCanonicalTriple());
    feedLengthPrefixed(&ctx, optimizationLevelToString(input.optLevel));
    std::string flags =
        std::string(input.forceDynamic ? "D1" : "D0") +
        (input.debugInfo ? "G1" : "G0") +
        (input.checkBounds ? "B1" : "B0") +
        (input.useLlvmBackend ? "L1" : "L0") +
        (input.noPie ? "P0" : "P1") +
        (input.isGui ? "W1" : "W0") +
        ":M=" + std::to_string(input.memoryLimitBytes) +
        ":A=" + std::to_string(input.arenaInitialBytes) +
        ":" + input.sanitizeFlags;
    feedLengthPrefixed(&ctx, flags);

    std::unordered_set<std::string> visited;
    std::vector<std::filesystem::path> files;
    collectTransitiveImports(input.sourcePath, visited, files);
    std::sort(files.begin(), files.end());

    for (const auto& f : files) {
        feedLengthPrefixed(&ctx, f.generic_string());
        auto body = readWholeFile(f);
        if (body) {
            feedLengthPrefixed(&ctx, *body);
        } else {
            feedLengthPrefixed(&ctx, "__UNREADABLE__");
        }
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
    if (!std::filesystem::exists(objPath, ec) ||
        !std::filesystem::exists(metaPath, ec) ||
        !std::filesystem::exists(irPath, ec)) {
        if (std::filesystem::exists(objPath, ec) ||
            std::filesystem::exists(metaPath, ec) ||
            std::filesystem::exists(irPath, ec)) {
            ++m_corruptRejected;
        } else {
            ++m_misses;
        }
        return std::nullopt;
    }

    auto meta = readWholeFile(metaPath);
    if (!meta) {
        ++m_corruptRejected;
        return std::nullopt;
    }

    std::istringstream iss(*meta);
    std::string header;
    if (!std::getline(iss, header)) {
        ++m_corruptRejected;
        return std::nullopt;
    }
    if (!header.empty() && header.back() == '\r') header.pop_back();
    if (header != "SPHCACHE1") {
        ++m_corruptRejected;
        return std::nullopt;
    }

    std::string flagsVal;
    std::string verVal;
    std::string objHash;
    std::string irHash;
    uint64_t objSize = 0;
    bool hasObjSize = false;

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "flags") flagsVal = v;
        else if (k == "ver") verVal = v;
        else if (k == "obj_sha256") objHash = v;
        else if (k == "ir_sha256") irHash = v;
        else if (k == "obj_size") {
            try {
                objSize = static_cast<uint64_t>(std::stoull(v));
                hasObjSize = true;
            } catch (...) {
                return std::nullopt;
            }
        }
    }

    if (verVal != SPH_VERSION_STRING || flagsVal.size() < 4 ||
        !hasObjSize || objSize == 0 || objHash.size() != 64 || irHash.size() != 64) {
        ++m_corruptRejected;
        return std::nullopt;
    }

    auto objBytes = readWholeFile(objPath);
    auto irBytes = readWholeFile(irPath);
    if (!objBytes || !irBytes || objBytes->size() != objSize) {
        ++m_corruptRejected;
        return std::nullopt;
    }
    if (computeBufferSha256(objBytes->data(), objBytes->size()) != objHash) {
        ++m_corruptRejected;
        return std::nullopt;
    }
    if (computeBufferSha256(irBytes->data(), irBytes->size()) != irHash) {
        ++m_corruptRejected;
        return std::nullopt;
    }

    ++m_hits;
    // Touch meta mtime for LRU tracking
    std::filesystem::last_write_time(metaPath, std::filesystem::file_time_type::clock::now(), ec);

    CachedBuildArtifact art;
    art.keyHex = keyHex;
    art.objPath = objPath;
    art.irPath = irPath;
    art.linkNet = flagsVal[0] == '1';
    art.needsGui = flagsVal[1] == '1';
    art.needsAsync = flagsVal[2] == '1';
    art.needsCompat = flagsVal[3] == '1';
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

    auto objBytes = readWholeFile(objSrcPath);
    if (!objBytes || objBytes->empty()) return false;

    ScopedCacheDirLock lock(m_cacheDir);

    std::filesystem::path objDst = m_cacheDir / (keyHex + ".o");
    std::filesystem::path metaDst = m_cacheDir / (keyHex + ".meta");
    std::filesystem::path irDst = m_cacheDir / (keyHex + ".sphir");

    // Write payload artifacts first via temp+rename, then commit .meta last
    if (!writeBufferAtomically(objDst, objBytes->data(), objBytes->size())) {
        return false;
    }
    if (!writeBufferAtomically(irDst, irText.data(), irText.size())) {
        return false;
    }

    std::ostringstream metaOss;
    metaOss << "SPHCACHE1\n"
            << "flags=" << (needsNet ? '1' : '0')
            << (needsGui ? '1' : '0')
            << (needsAsync ? '1' : '0')
            << (needsCompat ? '1' : '0') << '\n'
            << "ver=" << SPH_VERSION_STRING << '\n'
            << "obj_size=" << objBytes->size() << '\n'
            << "obj_sha256=" << computeBufferSha256(objBytes->data(), objBytes->size()) << '\n'
            << "ir_sha256=" << computeBufferSha256(irText.data(), irText.size()) << '\n';
    std::string metaStr = metaOss.str();
    if (!writeBufferAtomically(metaDst, metaStr.data(), metaStr.size())) {
        return false;
    }

    ++m_stores;
    evictIfNeeded();
    return true;
}

IncrementalCacheStats IncrementalCache::getStats() const {
    IncrementalCacheStats st;
    st.hits = m_hits;
    st.misses = m_misses;
    st.stores = m_stores;
    st.corruptRejected = m_corruptRejected;
    st.evictions = m_evictions;

    std::error_code ec;
    if (std::filesystem::exists(m_cacheDir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(m_cacheDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() == ".meta") {
                ++st.entries;
            }
            st.totalBytes += entry.file_size(ec);
        }
    }
    return st;
}

void IncrementalCache::evictIfNeeded() const {
    std::error_code ec;
    if (!std::filesystem::exists(m_cacheDir, ec)) return;

    struct CacheEntryInfo {
        std::string keyHex;
        std::filesystem::file_time_type mtime;
        uint64_t bytes = 0;
    };
    std::vector<CacheEntryInfo> entries;
    uint64_t totalBytes = 0;

    for (const auto& entry : std::filesystem::directory_iterator(m_cacheDir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".meta") continue;
        std::string keyHex = entry.path().stem().string();
        std::filesystem::path objPath = m_cacheDir / (keyHex + ".o");
        std::filesystem::path irPath = m_cacheDir / (keyHex + ".sphir");
        uint64_t sz = entry.file_size(ec);
        if (std::filesystem::exists(objPath, ec)) sz += std::filesystem::file_size(objPath, ec);
        if (std::filesystem::exists(irPath, ec)) sz += std::filesystem::file_size(irPath, ec);
        auto mt = entry.last_write_time(ec);
        entries.push_back({keyHex, mt, sz});
        totalBytes += sz;
    }

    if (entries.size() <= m_maxEntries && totalBytes <= m_maxBytes) {
        return;
    }

    std::sort(entries.begin(), entries.end(), [](const CacheEntryInfo& a, const CacheEntryInfo& b) {
        return a.mtime < b.mtime;
    });

    size_t remaining = entries.size();
    for (const auto& e : entries) {
        if (remaining <= m_maxEntries && totalBytes <= m_maxBytes) break;
        std::filesystem::remove(m_cacheDir / (e.keyHex + ".meta"), ec);
        std::filesystem::remove(m_cacheDir / (e.keyHex + ".o"), ec);
        std::filesystem::remove(m_cacheDir / (e.keyHex + ".sphir"), ec);
        ++m_evictions;
        if (totalBytes >= e.bytes) totalBytes -= e.bytes;
        else totalBytes = 0;
        if (remaining > 0) --remaining;
    }
}

} // namespace sph

