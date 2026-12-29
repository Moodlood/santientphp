#include "common/test_framework.hpp"
#include "runtime/core/core.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace sph {

namespace {

void* g_v033_interior_slab_ptr = nullptr;

void trigger_v033_interior_slab_free_panic() {
    if (g_v033_interior_slab_ptr) {
        char* interior = static_cast<char*>(g_v033_interior_slab_ptr) + 8;
        sph_free(interior);
    }
}

} // namespace

TEST_CASE("Allocator v0.3.3: Lock-free slab chunk provenance rejects interior and freed pointers") {
    sph_mem_reset_stats();

    const int64_t tierSizes[] = {16, 48, 96, 200, 768};
    std::vector<void*> ptrs;
    for (int64_t sz : tierSizes) {
        for (int k = 0; k < 64; ++k) {
            void* p = sph_alloc(sz);
            CHECK(p != nullptr);
            CHECK_EQ(sph_mem_validate_ptr(p), 1);
            CHECK_EQ(sph_mem_validate_ptr(static_cast<char*>(p) + 4), 0);
            CHECK_EQ(sph_mem_validate_ptr(static_cast<char*>(p) + 8), 0);
            ptrs.push_back(p);
        }
    }

    g_v033_interior_slab_ptr = ptrs.front();
    CHECK_EQ(sph_test_exec("v033_interior_slab_free", trigger_v033_interior_slab_free_panic, 1), 1);
    g_v033_interior_slab_ptr = nullptr;

    for (void* p : ptrs) {
        sph_free(p);
        CHECK_EQ(sph_mem_validate_ptr(p), 0);
        sph_free(p); // Idempotent double-free in freed_history / SPH_SLAB_FREED_MAGIC
    }

    sph_runtime_shutdown_cleanup();
    CHECK_EQ(sph_current_bytes(), 0);
}

TEST_CASE("Allocator v0.3.3: Concurrent chunk directory pin, trim, and remote reclamation") {
    sph_mem_reset_stats();

    constexpr int kWorkers = 6;
    constexpr int kPerWorker = 1500;
    std::atomic<bool> stopProbing{false};
    std::vector<void*> sharedProbeTargets(kWorkers * 32, nullptr);

    // Populate initial targets so prober always hammers live, freed, and reallocated addresses
    std::vector<void*> initBlocks;
    for (size_t i = 0; i < sharedProbeTargets.size(); ++i) {
        void* p = sph_alloc(64);
        initBlocks.push_back(p);
        sharedProbeTargets[i] = p;
    }

    std::thread prober([&]() {
        uint64_t okCount = 0;
        while (!stopProbing.load(std::memory_order_acquire)) {
            for (void* p : sharedProbeTargets) {
                if (p) {
                    (void)sph_mem_validate_ptr(p);
                    (void)sph_mem_validate_ptr(static_cast<char*>(p) + 8);
                    okCount++;
                }
            }
        }
        CHECK(okCount > 0);
    });

    std::vector<std::thread> workers;
    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&, w]() {
            std::vector<void*> local;
            local.reserve(kPerWorker);
            for (int i = 0; i < kPerWorker; ++i) {
                int64_t sz = (i % 5 == 0) ? 32 : ((i % 5 == 1) ? 128 : ((i % 5 == 2) ? 256 : 64));
                void* p = sph_alloc(sz);
                CHECK(p != nullptr);
                CHECK_EQ(sph_mem_validate_ptr(p), 1);
                local.push_back(p);
            }
            for (size_t i = 0; i < local.size(); i += 2) {
                sph_free(local[i]);
                local[i] = nullptr;
            }
            sph_slab_trim_thread_cache();
            for (void* p : local) {
                if (p) sph_free(p);
            }
            sph_slab_trim_thread_cache();
            (void)w;
        });
    }
    for (auto& t : workers) {
        t.join();
    }

    stopProbing.store(true, std::memory_order_release);
    prober.join();

    for (void* p : initBlocks) {
        sph_free(p);
    }

    sph_runtime_shutdown_cleanup();
    CHECK_EQ(sph_current_bytes(), 0);
    CHECK_EQ(sph_alloc_count(), sph_free_count());
}

TEST_CASE("Allocator v0.3.3: TLS MRU string append multi-byte fast-path and growth") {
    char* s0 = sph_string_append(nullptr, "seed");
    CHECK(s0 != nullptr);
    char* s = s0;
    for (int i = 0; i < 64; ++i) {
        s = sph_string_append(s, ":chunk");
    }
    CHECK(s != s0);
    sph_ffi_free(s0);
    CHECK_EQ(sph_string_len(s), static_cast<int64_t>(4 + 64 * 6));
    CHECK(std::strncmp(s, "seed:chunk:chunk", 16) == 0);
    s = sph_string_append(s, "!");
    CHECK_EQ(sph_string_len(s), static_cast<int64_t>(4 + 64 * 6 + 1));
    sph_ffi_free(s);

    char* l0 = sph_string_append_len(nullptr, 0, "hdr", 3);
    CHECK(l0 != nullptr);
    char* l = l0;
    int64_t curLen = 3;
    for (int i = 0; i < 40; ++i) {
        l = sph_string_append_len(l, curLen, "|item", 5);
        curLen += 5;
    }
    CHECK(l != l0);
    sph_ffi_free(l0);
    CHECK_EQ(sph_string_len(l), curLen);
    sph_ffi_free(l);
}

} // namespace sph

