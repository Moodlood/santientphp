#include "common/test_framework.hpp"
#include "runtime/core/core.h"
#include "compiler/common/Process.hpp"
#include "compiler/config/IniConfig.hpp"
#include <filesystem>
#include <fstream>
#include <string>

namespace sph {

namespace {

std::filesystem::path findBuiltSphc() {
    for (const char* p : {"build/bin/sphc.exe", "build/bin/sphc", "bin/sphc.exe", "bin/sphc",
                          "build_debug/bin/sphc.exe", "build_debug/bin/sphc"}) {
        if (std::filesystem::exists(p)) return std::filesystem::path(p);
    }
    return {};
}

} // namespace

TEST_CASE("Config v0.3.4: IniConfig parses sph.ini sections, byte sizes, booleans, and opt levels") {
    const char* rawIni =
        "; comment line\n"
        "[santientphp]\n"
        "version = \"0.3.4\"\n"
        "default_target = \"host\"\n"
        "default_optimization = \"3\"\n"
        "color_diagnostics = Off\n"
        "show_source_context = Off\n"
        "[paths]\n"
        "include_path = \".;lib;stdlib\"\n"
        "[runtime]\n"
        "arena_initial_mb = 24\n"
        "memory_limit = 128M\n"
        "[debug]\n"
        "debug_symbols = On\n";

    std::string err;
    auto cfg = IniConfig::parseString(rawIni, &err);
    CHECK(cfg.has_value());
    if (!cfg) return;

    CHECK_EQ(*cfg->version, std::string("0.3.4"));
    CHECK_EQ(*cfg->defaultTarget, std::string("host"));
    CHECK(cfg->defaultOptimization.has_value());
    CHECK(*cfg->defaultOptimization == OptimizationLevel::O3);
    CHECK_EQ(*cfg->colorDiagnostics, false);
    CHECK_EQ(*cfg->showSourceContext, false);
    CHECK_EQ(cfg->includePaths.size(), static_cast<size_t>(3));
    CHECK_EQ(*cfg->arenaInitialBytes, 24LL * 1024LL * 1024LL);
    CHECK_EQ(*cfg->memoryLimitBytes, 128LL * 1024LL * 1024LL);
    CHECK_EQ(*cfg->debugSymbols, true);

    CHECK_EQ(*IniConfig::parseByteSize("-1"), 0LL);
    CHECK_EQ(*IniConfig::parseByteSize("0"), 0LL);
    CHECK_EQ(*IniConfig::parseByteSize("64K"), 64LL * 1024LL);
    CHECK_EQ(*IniConfig::parseByteSize("512M"), 512LL * 1024LL * 1024LL);
    CHECK_EQ(*IniConfig::parseByteSize("2G"), 2LL * 1024LL * 1024LL * 1024LL);
    CHECK(!IniConfig::parseByteSize("9999999999999G").has_value());
}

TEST_CASE("Runtime v0.3.4: Arena default capacity and runtime memory_limit soft ceiling") {
    sph_mem_reset_stats();
    int64_t prevArena = sph_get_arena_default_capacity();
    int64_t prevLimit = sph_get_memory_limit();

    sph_set_arena_default_capacity(131072);
    CHECK_EQ(sph_get_arena_default_capacity(), 131072LL);
    void* ar = sph_arena_create(0);
    CHECK(ar != nullptr);
    auto* arenaStruct = static_cast<sph_arena*>(ar);
    CHECK_EQ(arenaStruct->default_chunk_size, 131072LL);
    sph_arena_destroy(ar);

    // Allocations within limit succeed cleanly
    sph_set_memory_limit(1024 * 1024);
    CHECK_EQ(sph_get_memory_limit(), 1024LL * 1024LL);
    void* p1 = sph_alloc(64);
    void* p2 = sph_alloc(4096);
    CHECK(p1 != nullptr);
    CHECK(p2 != nullptr);
    sph_free(p2);
    sph_free(p1);

    // Restore unlimited (-1 -> 0)
    sph_set_memory_limit(-1);
    CHECK_EQ(sph_get_memory_limit(), 0LL);
    sph_set_arena_default_capacity(prevArena);
    if (prevLimit > 0) sph_set_memory_limit(prevLimit);
}

TEST_CASE("Runtime v0.3.4: Baked sph.ini memory_limit traps runaway allocations and honors SPH_MEMORY_LIMIT override") {
    auto sphcExe = findBuiltSphc();
    if (sphcExe.empty()) return;

    auto tmpDir = std::filesystem::temp_directory_path() / "sph_v034_memlimit_test";
    std::error_code ec;
    std::filesystem::create_directories(tmpDir, ec);
    auto iniPath = tmpDir / "strict.ini";
    auto srcPath = tmpDir / "boom.sph";
    auto exePath = tmpDir /
#if defined(_WIN32)
                   "boom.exe";
#else
                   "boom";
#endif

    {
        std::ofstream iniOut(iniPath);
        iniOut << "[santientphp]\n"
               << "default_optimization = \"2\"\n"
               << "[runtime]\n"
               << "memory_limit = 2M\n"
               << "arena_initial_mb = 1\n";
    }
    {
        std::ofstream srcOut(srcPath);
        srcOut << "<?php\n"
               << "extern \"C\" fn sph_alloc(sz: i64): *u8;\n"
               << "extern \"C\" fn sph_free(p: *u8): void;\n"
               << "fn main(): i32 {\n"
               << "    let p: *u8 = sph_alloc(8 * 1024 * 1024);\n"
               << "    unsafe { if ((p as i64) == 0) { return 2; } }\n"
               << "    sph_free(p);\n"
               << "    println(42);\n"
               << "    return 0;\n"
               << "}\n";
    }

    ProcessOptions captureOpts;
    captureOpts.captureStdout = true;
    captureOpts.captureStderr = true;

    auto buildRes = Process::run(sphcExe.string(),
                                 {"build", "--no-cache", "--config=" + iniPath.string(),
                                  srcPath.string(), "-o", exePath.string()},
                                 captureOpts);
    CHECK(buildRes.started);
    CHECK_EQ(buildRes.exitCode, 0);

    // 1. Default baked 2M limit must trap 8 MB allocation
    auto trapRes = Process::run(exePath.string(), {}, captureOpts);
    CHECK(trapRes.started);
    CHECK(trapRes.exitCode != 0);
    CHECK((trapRes.stderrData + trapRes.stdoutData).find("memory_limit exceeded") != std::string::npos);

    // 2. Runtime SPH_MEMORY_LIMIT=32M override must permit the same binary to succeed
    ProcessOptions overrideOpts = captureOpts;
    overrideOpts.envOverrides.emplace_back("SPH_MEMORY_LIMIT", "32M");
    auto okRes = Process::run(exePath.string(), {}, overrideOpts);
    CHECK(okRes.started);
    CHECK_EQ(okRes.exitCode, 0);
    CHECK(okRes.stdoutData.find("42") != std::string::npos);

    std::filesystem::remove_all(tmpDir, ec);
}

} // namespace sph
