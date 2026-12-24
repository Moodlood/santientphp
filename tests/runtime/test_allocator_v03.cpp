#include "common/test_framework.hpp"
#include "runtime/compat/compat.h"
#include "runtime/core/core.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace sph {

namespace {

int g_panic_test_kind = 0;

void trigger_negative_alloc_panic() {
    if (g_panic_test_kind == 1) {
        (void)sph_alloc(-16);
    } else if (g_panic_test_kind == 2) {
        (void)sph_alloc(INT64_MAX);
    } else if (g_panic_test_kind == 3) {
        (void)sph_vec_create(1024, INT64_MAX / 8);
    }
}

} // namespace

TEST_CASE("Allocator v0.3: TLS slab fast-path stats, chunk reclamation, and trim") {
    sph_mem_reset_stats();
    const int64_t before = sph_current_bytes();

    // Allocate across 3 chunks in Tier 1 (64B), then free all blocks to trigger chunk reclamation
    std::vector<void*> ptrs;
    ptrs.reserve(2400);
    for (int i = 0; i < 2400; ++i) {
        void* p = sph_alloc(64);
        CHECK(p != nullptr);
        ptrs.push_back(p);
    }
    CHECK_EQ(sph_alloc_count(), 2400);
    CHECK_EQ(sph_current_bytes(), before + 2400 * 64);
    CHECK(sph_peak_bytes() >= before + 2400 * 64);

    for (void* p : ptrs) {
        sph_free(p);
    }
    sph_slab_trim_thread_cache();
    CHECK_EQ(sph_free_count(), 2400);
    CHECK_EQ(sph_current_bytes(), before);
}

TEST_CASE("Allocator v0.3: CSPRNG block cookie detects header tampering on slab and large blocks") {
    void* slabPtr = sph_alloc(48);
    CHECK(slabPtr != nullptr);
    CHECK_EQ(sph_mem_validate_ptr(slabPtr), 1);

    // Corrupt cookie at offset -20 (bytes [12..15] of the 32-byte sph_slab_block header)
    uint32_t* slabCookie = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(slabPtr) - 20);
    uint32_t savedSlabCookie = *slabCookie;
    *slabCookie ^= 0x12345678U;
    CHECK_EQ(sph_mem_validate_ptr(slabPtr), 0);
    *slabCookie = savedSlabCookie;
    CHECK_EQ(sph_mem_validate_ptr(slabPtr), 1);
    sph_free(slabPtr);

    void* largePtr = sph_alloc(2048);
    CHECK(largePtr != nullptr);
    CHECK_EQ(sph_mem_validate_ptr(largePtr), 1);
    uint32_t* largeCookie = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(largePtr) - 28);
    uint32_t savedLargeCookie = *largeCookie;
    *largeCookie ^= 0x87654321U;
    CHECK_EQ(sph_mem_validate_ptr(largePtr), 0);
    *largeCookie = savedLargeCookie;
    sph_free(largePtr);
    CHECK_EQ(sph_mem_validate_ptr(largePtr), 0);
}

TEST_CASE("Allocator v0.3: 64-bit size overflow and negative size trap cleanly") {
    g_panic_test_kind = 1;
    CHECK_EQ(sph_test_exec("neg_alloc", trigger_negative_alloc_panic, 1), 1);
    g_panic_test_kind = 2;
    CHECK_EQ(sph_test_exec("overflow_alloc", trigger_negative_alloc_panic, 1), 1);
    g_panic_test_kind = 3;
    CHECK_EQ(sph_test_exec("vec_overflow", trigger_negative_alloc_panic, 1), 1);
}

TEST_CASE("Allocator v0.3: Slab-backed Rc<T>/Arc<T> and Weak<T> cycle-safe lifecycle") {
    sph_mem_reset_stats();
    void* rc = sph_rc_alloc(32);
    CHECK(rc != nullptr);
    CHECK_EQ(sph_rc_count(rc), 1);
    CHECK_EQ(sph_rc_weak_count(rc), 0);

    void* weak = sph_rc_downgrade(rc);
    CHECK(weak == rc);
    CHECK_EQ(sph_rc_weak_count(rc), 1);

    void* up1 = sph_rc_upgrade(weak);
    CHECK(up1 == rc);
    CHECK_EQ(sph_rc_count(rc), 2);

    sph_rc_release(up1);
    sph_rc_release(rc);
    CHECK_EQ(sph_rc_count(weak), 0);
    CHECK(sph_rc_upgrade(weak) == nullptr);
    // Still 1 weak ref keeping header alive until weak_release
    CHECK(sph_current_bytes() > 0);
    sph_rc_weak_release(weak);
    CHECK_EQ(sph_current_bytes(), 0);

    // Concurrent Arc<T> Weak upgrade stress
    void* arc = sph_arc_alloc(16);
    CHECK(arc != nullptr);
    void* aweak = sph_arc_downgrade(arc);
    std::thread t1([aweak]() {
        for (int i = 0; i < 1000; ++i) {
            void* p = sph_arc_upgrade(aweak);
            if (p) sph_arc_release(p);
        }
    });
    t1.join();
    sph_arc_release(arc);
    CHECK(sph_arc_upgrade(aweak) == nullptr);
    sph_arc_weak_release(aweak);
    CHECK_EQ(sph_current_bytes(), 0);
}

TEST_CASE("Allocator v0.3: Tagged-pointer SphValue immediates are lock-free and collision-proof with odd raw strings") {
    sph_mem_reset_stats();

    void* i1 = sph_value_create_int(42);
    void* i2 = sph_value_create_int(-123456);
    void* b1 = sph_value_create_bool(1);
    void* b0 = sph_value_create_bool(0);

    // Immediate i61 and bool values do zero heap allocations
    CHECK_EQ(sph_alloc_count(), 0);
    CHECK_EQ(sph_value_get_type(i1), SPH_TYPE_INT);
    CHECK_EQ(sph_value_to_int(i1), 42);
    CHECK_EQ(sph_value_to_int(i2), -123456);
    CHECK_EQ(sph_value_get_type(b1), SPH_TYPE_BOOL);
    CHECK_EQ(sph_value_to_bool(b1), 1);
    CHECK_EQ(sph_value_to_bool(b0), 0);

    // Out-of-i61-range integer falls back cleanly to slab-pooled heap sph_value
    void* big = sph_value_create_int(INT64_MAX);
    CHECK((((uintptr_t)big) >> 63) == 0ULL);
    CHECK_EQ(sph_value_get_type(big), SPH_TYPE_INT);
    CHECK_EQ(sph_value_to_int(big), INT64_MAX);
    CHECK_EQ(sph_alloc_count(), 0);
    sph_value_destroy(big);
    CHECK_EQ(sph_current_bytes(), 0);

    // Odd-aligned raw C string must NEVER collide with tagged pointers
    char rawBuf[16] = "X42";
    char* oddStr = rawBuf + ((reinterpret_cast<uintptr_t>(rawBuf) & 1ULL) == 0 ? 1 : 0);
    oddStr[0] = '9';
    oddStr[1] = '9';
    oddStr[2] = '\0';
    CHECK_EQ(sph_value_get_type(oddStr), SPH_TYPE_STRING);
    CHECK_EQ(sph_value_to_int(oddStr), 99);

    sph_value_destroy(i1);
    sph_value_destroy(i2);
    sph_value_destroy(b1);
    sph_value_destroy(b0);
}

TEST_CASE("Allocator v0.3: sph_string_concat_n joins multiple segments in single allocation") {
    const char* parts[4] = {"Santient", "PHP-", "v0.", "3.0"};
    int64_t lens[4] = {8, 4, 3, 3};
    char* joined = sph_string_concat_n(4, parts, lens);
    CHECK(joined != nullptr);
    if (joined) {
        CHECK_EQ(std::string(joined), "SantientPHP-v0.3.0");
        sph_ffi_free(joined);
    }
}

} // namespace sph

