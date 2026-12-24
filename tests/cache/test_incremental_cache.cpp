#include "common/test_framework.hpp"
#include "compiler/cache/IncrementalCache.hpp"
#include "compiler/codegen/Linker.hpp"
#include <filesystem>
#include <fstream>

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
        m << "<?php\nimport \"helper.sph\";\nfn main(): i32 { return get_val(); }\n";
    }

    IncrementalCache cache(tmpDir / "cache");
    IncrementalCacheKeyInput in1;
    in1.sourcePath = mainSph;
    in1.target = Target::getHostTarget();
    in1.optLevel = OptimizationLevel::O2;

    std::string k1 = cache.computeKey(in1);
    std::string k2 = cache.computeKey(in1);
    CHECK_EQ(k1.size(), 64u);
    CHECK_EQ(k1, k2);
    CHECK(!cache.lookup(k1).has_value());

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

