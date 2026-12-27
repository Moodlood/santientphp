#include "common/test_framework.hpp"
#include "runtime/async/async.h"
#include "runtime/core/core.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace sph {

namespace {

int g_v032_panic_mode = 0;
void* g_v032_panic_alloc = nullptr;

void trigger_v032_panic() {
    if (g_v032_panic_mode == 1) {
        (void)sph_alloc_aligned(64, 3); // non-power-of-two alignment
    } else if (g_v032_panic_mode == 2) {
        (void)sph_alloc_aligned(INT64_MAX, 32); // size overflow
    } else if (g_v032_panic_mode == 3) {
        alignas(16) uint64_t foreignStack = 42;
        sph_free(&foreignStack); // invalid aligned foreign pointer provenance
    } else if (g_v032_panic_mode == 4) {
        g_v032_panic_alloc = sph_rc_alloc(16);
        sph_rc_header* hdr = (reinterpret_cast<sph_rc_header*>(g_v032_panic_alloc)) - 1;
        hdr->ref_count = 0;
        sph_rc_release(g_v032_panic_alloc); // underflow
    } else if (g_v032_panic_mode == 5) {
        g_v032_panic_alloc = sph_rc_alloc(16);
        sph_rc_header* hdr = (reinterpret_cast<sph_rc_header*>(g_v032_panic_alloc)) - 1;
        hdr->ref_count = INT64_MAX;
        sph_rc_retain(g_v032_panic_alloc); // overflow
    } else if (g_v032_panic_mode == 6) {
        g_v032_panic_alloc = sph_arc_alloc(16);
        sph_arc_header* hdr = (reinterpret_cast<sph_arc_header*>(g_v032_panic_alloc)) - 1;
        __atomic_store_n(&hdr->ref_count, INT64_MAX, __ATOMIC_RELEASE);
        sph_arc_retain(g_v032_panic_alloc); // overflow
    } else if (g_v032_panic_mode == 7) {
        g_v032_panic_alloc = sph_arc_alloc(16);
        sph_arc_header* hdr = (reinterpret_cast<sph_arc_header*>(g_v032_panic_alloc)) - 1;
        __atomic_store_n(&hdr->ref_count, 0, __ATOMIC_RELEASE);
        sph_arc_release(g_v032_panic_alloc); // underflow
    }
}

void* async_noop_task(void* arg) {
    sph_event_loop_yield();
    return arg;
}

} // namespace

TEST_CASE("Allocator v0.3.2: All size classes, aligned alloc, and boundary telemetry") {
    sph_mem_reset_stats();
    sph_mem_stats_ex s0{};
    sph_get_mem_stats_ex(&s0);
    CHECK_EQ(s0.current_bytes, 0);

    const int64_t classSizes[] = {1, 31, 32, 33, 64, 65, 128, 129, 256, 257, 512, 513, 4096};
    std::vector<void*> ptrs;
    int64_t expectedLive = 0;
    for (int64_t sz : classSizes) {
        void* p = sph_alloc(sz);
        CHECK(p != nullptr);
        CHECK_EQ(reinterpret_cast<uintptr_t>(p) & 0xFU, static_cast<uintptr_t>(0));
        CHECK_EQ(sph_mem_validate_ptr(p), 1);
        std::memset(p, 0x5A, static_cast<size_t>(sz));
        ptrs.push_back(p);
        expectedLive += sz;
    }

    // Aligned allocations at 32-byte and 64-byte SIMD/cacheline boundaries
    void* a32 = sph_alloc_aligned(128, 32);
    void* a64 = sph_alloc_aligned(256, 64);
    CHECK(a32 != nullptr);
    CHECK(a64 != nullptr);
    CHECK_EQ(reinterpret_cast<uintptr_t>(a32) % 32u, 0u);
    CHECK_EQ(reinterpret_cast<uintptr_t>(a64) % 64u, 0u);
    CHECK_EQ(sph_mem_validate_ptr(a32), 1);
    CHECK_EQ(sph_mem_validate_ptr(a64), 1);
    std::memset(a32, 0x33, 128);
    std::memset(a64, 0x66, 256);
    expectedLive += 128 + 256;

    sph_mem_stats_ex s1{};
    sph_get_mem_stats_ex(&s1);
    CHECK_EQ(s1.current_bytes, expectedLive);
    CHECK(s1.peak_bytes >= expectedLive);
    CHECK(s1.tier_hits[0] >= 2);
    CHECK(s1.tier_hits[1] >= 2);
    CHECK(s1.tier_hits[2] >= 2);
    CHECK(s1.tier_hits[3] >= 2);
    CHECK(s1.tier_hits[4] >= 2);
    CHECK(s1.large_hits >= 4);

    for (void* p : ptrs) sph_free(p);
    sph_free(a32);
    sph_free(a64);
    CHECK_EQ(sph_mem_validate_ptr(a32), 0);
    CHECK_EQ(sph_mem_validate_ptr(a64), 0);
    // Double free after aligned quarantine push is safely ignored
    sph_free(a64);

    sph_runtime_shutdown_cleanup();
    sph_mem_stats_ex s2{};
    sph_get_mem_stats_ex(&s2);
    CHECK_EQ(s2.current_bytes, 0);
    CHECK_EQ(s2.total_allocs, s2.total_frees);
}

TEST_CASE("Allocator v0.3.2: Abrupt worker termination, remote freeing, and quarantine reclamation") {
    sph_mem_reset_stats();
    constexpr int kWorkers = 4;
    constexpr int kPerWorker = 300;
    std::vector<std::vector<void*>> handoff(kWorkers);

    // Workers allocate across all tiers and exit WITHOUT freeing (exercising TLS retirement & orphan chunks)
    std::vector<std::thread> producers;
    for (int w = 0; w < kWorkers; ++w) {
        producers.emplace_back([&, w]() {
            handoff[w].reserve(kPerWorker);
            for (int i = 0; i < kPerWorker; ++i) {
                int64_t sz = (i % 7 == 0) ? 1024 : (16 * ((i % 16) + 1));
                void* p = sph_alloc(sz);
                CHECK(p != nullptr);
                handoff[w].push_back(p);
            }
        });
    }
    for (auto& t : producers) t.join();

    // Consumer threads free orphaned blocks remotely after original owners exited
    std::vector<std::thread> consumers;
    for (int w = 0; w < kWorkers; ++w) {
        consumers.emplace_back([&, w]() {
            for (void* p : handoff[w]) {
                sph_free(p);
            }
        });
    }
    for (auto& t : consumers) t.join();

    sph_runtime_shutdown_cleanup();
    CHECK_EQ(sph_current_bytes(), 0);
    CHECK_EQ(sph_alloc_count(), sph_free_count());
}

TEST_CASE("Allocator v0.3.2: Alignment, provenance, and Rc/Arc overflow-underflow panic traps") {
    for (int mode = 1; mode <= 7; ++mode) {
        g_v032_panic_mode = mode;
        g_v032_panic_alloc = nullptr;
        std::string label = "v032_panic_" + std::to_string(mode);
        CHECK_EQ(sph_test_exec(label.c_str(), trigger_v032_panic, 1), 1);
        if (g_v032_panic_alloc) {
            if (mode == 4 || mode == 5) {
                sph_rc_header* hdr = (reinterpret_cast<sph_rc_header*>(g_v032_panic_alloc)) - 1;
                hdr->ref_count = 1;
                sph_rc_release(g_v032_panic_alloc);
            } else if (mode == 6 || mode == 7) {
                sph_arc_header* hdr = (reinterpret_cast<sph_arc_header*>(g_v032_panic_alloc)) - 1;
                __atomic_store_n(&hdr->ref_count, 1, __ATOMIC_RELEASE);
                sph_arc_release(g_v032_panic_alloc);
            }
            g_v032_panic_alloc = nullptr;
        }
    }
    sph_mem_reset_stats();
}

TEST_CASE("Arc/Weak v0.3.2: Concurrent upgrade vs release destroys payload safely") {
    sph_mem_reset_stats();
    constexpr int kRounds = 400;
    for (int r = 0; r < kRounds; ++r) {
        void* obj = sph_arc_alloc(sizeof(std::atomic<uint64_t>));
        auto* payload = new (obj) std::atomic<uint64_t>(0xCAFEBABE12345678ULL);
        (void)payload;
        void* weak = sph_arc_downgrade(obj);
        CHECK(weak == obj);

        std::atomic<bool> go{false};

        std::thread releaser([&]() {
            while (!go.load(std::memory_order_acquire)) {}
            sph_arc_release(obj);
        });

        std::thread upgrader([&]() {
            while (!go.load(std::memory_order_acquire)) {}
            void* up = sph_arc_upgrade(weak);
            if (up != nullptr) {
                auto* liveVal = static_cast<std::atomic<uint64_t>*>(up);
                CHECK_EQ(liveVal->load(std::memory_order_acquire), 0xCAFEBABE12345678ULL);
                sph_arc_release(up);
            }
            sph_arc_weak_release(weak);
        });

        go.store(true, std::memory_order_release);
        releaser.join();
        upgrader.join();
    }

    // Verify weak-broken cycle releases cleanly without leaking
    void* a = sph_arc_alloc(sizeof(void*));
    void* b = sph_arc_alloc(sizeof(void*));
    *static_cast<void**>(a) = sph_arc_downgrade(b); // A holds Weak<B>
    sph_arc_retain(a);
    *static_cast<void**>(b) = a; // B holds Strong<A>
    sph_arc_release(a);          // drop external ref to A
    sph_arc_weak_release(*static_cast<void**>(a));
    sph_arc_release(*static_cast<void**>(b));
    sph_arc_release(b);

    sph_runtime_shutdown_cleanup();
    CHECK_EQ(sph_current_bytes(), 0);
}

TEST_CASE("Async v0.3.2: Pending coroutine shutdown frees unexecuted fiber stacks cleanly") {
    void* token = sph_cancel_token_create();
    void* p = sph_event_loop_spawn(reinterpret_cast<void*>(async_noop_task), nullptr);
    CHECK(p != nullptr);
    sph_promise_set_cancel_token(p, token);
    sph_cancel_token_cancel(token);
    sph_event_loop_shutdown();
    CHECK_EQ(sph_promise_is_cancelled(p), 1);
    sph_promise_release(p);
    sph_cancel_token_destroy(token);
}

} // namespace sph
