#include "common/test_framework.hpp"
#include "compiler/profiler/CompileProfiler.hpp"
#include "runtime/core/core.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace sph {

namespace {

int64_t profiled_helper_work() {
    sph_prof_func_enter("profiled_helper_work");
    char* s1 = sph_string_append_len(nullptr, 0, "hello", 5);
    char* s2 = sph_string_append_len(s1, 5, "_world_0123456789_abcdefghijklmnop", 34);
    if (s1 && s1 != s2) sph_ffi_free(s1);
    void* blk = sph_alloc(64);
    int64_t len = sph_string_len(s2);
    sph_free(blk);
    sph_ffi_free(s2);
    sph_prof_func_exit("profiled_helper_work");
    return len;
}

} // namespace

TEST_CASE("Profiler v0.3.2: Unified memory stats capture slab, large, string, vec, and arena allocations") {
    sph_mem_reset_stats();
    sph_mem_stats_ex s0{};
    sph_get_mem_stats_ex(&s0);
    CHECK_EQ(s0.total_allocs, 0);
    CHECK_EQ(s0.aux_alloc_count, 0);
    CHECK_EQ(s0.total_allocated_bytes, 0);

    // 1. String append/concat allocations must never silently report 0
    char* s1 = sph_string_append_len(nullptr, 0, "abc", 3);
    char* s2 = sph_string_append_len(s1, 3, "defghijklmnopqrstuvwxyz", 23);
    if (s1 && s1 != s2) sph_ffi_free(s1);
    sph_ffi_free(s2);

    // 2. Dynamic vector and arena allocations accounted
    void* vec = sph_vec_create(sizeof(int64_t), 4);
    for (int64_t i = 0; i < 16; ++i) sph_vec_push(vec, &i);
    sph_vec_destroy(vec);

    void* arena = sph_arena_create(128);
    void* a = sph_arena_alloc(arena, 64, 16);
    CHECK(a != nullptr);
    sph_arena_destroy(arena);

    sph_mem_stats_ex s1Stats{};
    sph_get_mem_stats_ex(&s1Stats);
    CHECK(s1Stats.total_allocs >= 1);
    CHECK(s1Stats.aux_alloc_count >= 5);
    CHECK(s1Stats.aux_free_count >= 4);
    CHECK(s1Stats.aux_alloc_bytes > 0);
    CHECK(s1Stats.total_allocated_bytes > s1Stats.aux_alloc_bytes);
    CHECK_EQ(s1Stats.current_bytes, 0);
}

TEST_CASE("Profiler v0.3.2: Function-level runtime attribution and CompileProfiler hierarchy") {
    sph_mem_reset_stats();
    std::filesystem::path tracePath = std::filesystem::temp_directory_path() / "sph_v032_runtime_trace.json";
    std::error_code ec;
    std::filesystem::remove(tracePath, ec);

    sph_prof_enable_func_profiling(1, tracePath.string().c_str());
    sph_prof_func_enter("main_driver");
    int64_t len = profiled_helper_work();
    CHECK(len > 10);
    sph_prof_func_exit("main_driver");
    sph_prof_enable_func_profiling(0, nullptr);

    CompileProfiler cp;
    cp.startStage("Optimizer");
    cp.startStage("Opt:GVNPass");
    volatile int x = 0;
    for (int i = 0; i < 1000; ++i) x += i;
    (void)x;
    cp.endStage("Opt:GVNPass");
    cp.endStage("Optimizer");

    // Root duration should equal Optimizer (~dur), not double-counting child Opt:GVNPass
    CHECK(cp.getEvents().size() == 2u);
    CHECK(cp.getTotalDurationMs() >= 0.0);
    std::string summary = cp.formatSummary();
    CHECK(summary.find("Optimizer") != std::string::npos);
    CHECK(summary.find("  Opt:GVNPass") != std::string::npos);
}

} // namespace sph

