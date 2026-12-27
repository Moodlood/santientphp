#include "common/test_framework.hpp"
#include "compiler/cache/IncrementalCache.hpp"
#include "compiler/codegen/Linker.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace sph;

TEST_CASE("IncrementalCache: computes deterministic keys across transitive imports and hits stored .o/.sphir") {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "sph_inc_cache_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "cache", ec);

    std::filesystem::path helperSph = tmpDir / "helper.sph";
    std::filesystem::path mainSph = tmpDir / "main.sph";
    {
        std::ofstream h(helperSph);
        h << "<?php\nfn get_val(): i32 { return 7; }\n";
        std::ofstream m(mainSph);
        m << "<?php\nimport \"helper.sph\";\n// import \"ignored_comment.sph\";\nfn main(): i32 { return get_val(); }\n";
    }

    IncrementalCache cache(tmpDir / "cache");
    IncrementalCacheKeyInput in1;
    in1.sourcePath = mainSph;
    in1.target = Target::getHostTarget();
    in1.optLevel = OptimizationLevel::O2;
    in1.compilerAbiTag = "abi-v0.3.1";

    std::string k1 = cache.computeKey(in1);
    std::string k2 = cache.computeKey(in1);
    CHECK_EQ(k1.size(), 64u);
    CHECK_EQ(k1, k2);
    CHECK(!cache.lookup(k1).has_value());

    // Changing ABI tag, triple, or GUI/noPie flags must invalidate key
    auto inAbi = in1;
    inAbi.compilerAbiTag = "abi-v0.3.2";
    CHECK(cache.computeKey(inAbi) != k1);
    auto inNoPie = in1;
    inNoPie.noPie = true;
    CHECK(cache.computeKey(inNoPie) != k1);

    std::filesystem::path dummyObj = tmpDir / "dummy.o";
    {
        std::ofstream o(dummyObj, std::ios::binary);
        o << "ELF_OR_COFF_OBJ_DATA";
    }
    CHECK(cache.storeObject(k1, dummyObj, "fn @main() -> i32", true, false, false, false));

    auto hit = cache.lookup(k1);
    CHECK(hit.has_value());
    if (hit) {
        CHECK(std::filesystem::exists(hit->objPath));
        CHECK(std::filesystem::exists(hit->irPath));
        CHECK(hit->linkNet);
        CHECK(!hit->needsGui);
    }

    // Corrupt .o payload -> lookup MUST reject it!
    {
        std::ofstream corruptObj(tmpDir / "cache" / (k1 + ".o"), std::ios::binary | std::ios::trunc);
        corruptObj << "TAMPERED_OBJECT_BYTES";
    }
    CHECK(!cache.lookup(k1).has_value());

    // Restore clean entry and verify corrupt .meta header / version mismatch is rejected
    CHECK(cache.storeObject(k1, dummyObj, "fn @main() -> i32", true, false, false, false));
    {
        std::ofstream badMeta(tmpDir / "cache" / (k1 + ".meta"), std::ios::binary | std::ios::trunc);
        badMeta << "SPHCACHE1\nflags=1000\nver=0.0.1\nobj_size=20\n"
                   "obj_sha256=0000000000000000000000000000000000000000000000000000000000000000\n"
                   "ir_sha256=0000000000000000000000000000000000000000000000000000000000000000\n";
    }
    CHECK(!cache.lookup(k1).has_value());

    // Mutate transitive import -> key must invalidate automatically!
    {
        std::ofstream h(helperSph);
        h << "<?php\nfn get_val(): i32 { return 8; }\n";
    }
    std::string k3 = cache.computeKey(in1);
    CHECK(k3 != k1);
    CHECK(!cache.lookup(k3).has_value());

    std::filesystem::remove_all(tmpDir, ec);
}

TEST_CASE("IncrementalCache: supports concurrent writes and enforces LRU eviction") {
    std::filesystem::path tmpDir = std::filesystem::temp_directory_path() / "sph_inc_cache_evict_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir / "cache", ec);

    std::filesystem::path dummyObj = tmpDir / "dummy.o";
    {
        std::ofstream o(dummyObj, std::ios::binary);
        o << "OBJECT_PAYLOAD_FOR_CONCURRENCY";
    }

    // Small budget: max 3 entries
    IncrementalCache cache(tmpDir / "cache", 3, 1024 * 1024);

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 5; ++iter) {
                std::string key(63, 'a' + t);
                key += static_cast<char>('0' + iter);
                (void)cache.storeObject(key, dummyObj, "fn @main() -> i32", false, false, false, false);
            }
        });
    }
    for (auto& w : workers) w.join();

    size_t metaCount = 0;
    for (const auto& entry : std::filesystem::directory_iterator(tmpDir / "cache", ec)) {
        if (entry.is_regular_file(ec) && entry.path().extension() == ".meta") {
            ++metaCount;
        }
    }
    CHECK(metaCount <= 3u);

    auto stats = cache.getStats();
    CHECK(stats.stores > 0u);
    CHECK(stats.entries <= 3u);
    CHECK(stats.totalBytes > 0u);
    CHECK(!std::filesystem::exists(tmpDir / "cache" / ".write.lock", ec));

    // Corrupt rejection counter increment check
    IncrementalCache singleCache(tmpDir / "cache_single");
    std::string dummyKey(64, 'f');
    CHECK(!singleCache.lookup(dummyKey).has_value());
    CHECK_EQ(singleCache.getStats().misses, uint64_t(1));
    std::filesystem::create_directories(tmpDir / "cache_single", ec);
    {
        std::ofstream partial(tmpDir / "cache_single" / (dummyKey + ".o"), std::ios::binary);
        partial << "orphan";
    }
    CHECK(!singleCache.lookup(dummyKey).has_value());
    CHECK_EQ(singleCache.getStats().corruptRejected, uint64_t(1));

    std::filesystem::remove_all(tmpDir, ec);
}

