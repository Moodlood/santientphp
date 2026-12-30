#define SPH_CORE_INCLUDED 1
#include "core.h"
#include "sha256.h"
#include "../pal.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <sys/stat.h>
#if defined(_WIN32)
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dbghelp.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#if !defined(__EMSCRIPTEN__)
#include <execinfo.h>
#include <signal.h>
#endif
#endif
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#include <xmmintrin.h>
#include <emmintrin.h>
#endif
#endif

void sph_println_i32(int32_t val) {
    printf("%d\n", val);
}

void sph_println_i64(int64_t val) {
    printf("%lld\n", (long long)val);
}

void sph_println_f32(float val) {
    printf("%g\n", (double)val);
}

void sph_println_f64(double val) {
    printf("%g\n", val);
}

void sph_println_bool(int32_t val) {
    printf("%s\n", val ? "true" : "false");
}

void sph_println_string(const char* val) {
    printf("%s\n", val ? val : "");
}

void sph_println_str_slice(const char* ptr, int64_t len) {
    if (ptr && len > 0) {
        fwrite(ptr, 1, (size_t)len, stdout);
    }
    putchar('\n');
}

// ============================================================================
// Multi-Tier Thread-Local Slab Allocator (32B..512B) + Cross-Thread Reclamation
// ============================================================================

#define SPH_SLAB_MAGIC          0x53504853U // "SPHS"
#define SPH_SLAB_FREED_MAGIC    0x44454144U // "DEAD"
#define SPH_LARGE_MAGIC         0x4C415247U // "LARG"
#define SPH_LARGE_FREED_MAGIC   0x4C444541U // "LDEA"
#define SPH_SLAB_UNTRACKED_FLAG 0x80000000U
#define SPH_LARGE_UNTRACKED_FLAG UINT64_C(1)
#define SPH_SLAB_NUM_TIERS      5
#define SPH_SLAB_MAX_PAYLOAD  512
#define SPH_SLAB_CHUNK_CAPACITY 65536
#define SPH_QUARANTINE_SLOTS  64
#define SPH_PROFILE_SITE_BUCKETS 128

static const uint32_t SPH_SLAB_TIER_SIZES[SPH_SLAB_NUM_TIERS] = {32, 64, 128, 256, 512};

struct sph_slab_chunk;
struct sph_slab_thread_cache;

typedef struct sph_slab_block {
    uint32_t magic;
    uint32_t size;
    uint32_t tier;
    uint32_t cookie;
    struct sph_slab_block* next;
    struct sph_slab_chunk* chunk;
} sph_slab_block; // 32 bytes (16-byte aligned user payload)

typedef struct sph_large_block {
    uint32_t magic;
    uint32_t cookie;
    uint64_t size;
    uint64_t flags;
    uint64_t _pad;
} sph_large_block; // 32 bytes (exact offset parity with sph_slab_block)

_Static_assert(sizeof(sph_slab_block) == 32, "sph_slab_block must be 32 bytes");
_Static_assert(sizeof(sph_large_block) == 32, "sph_large_block must be 32 bytes");

typedef struct sph_slab_chunk {
    struct sph_slab_chunk* next;
    sph_slab_block* remote_free;         // Protected by remote_lock when owner != NULL
    struct sph_slab_thread_cache* owner; // Atomic: cleared to NULL on owner thread exit
    int64_t owner_allocs;                // Owner-thread non-atomic counter
    int64_t owner_frees;                 // Owner-thread non-atomic counter
    int64_t remote_freed_count;          // Atomic mirror of remote_freed_locked for fast owner check
    int64_t remote_freed_locked;         // Protected by remote_lock
    int64_t orphan_live;                 // Protected by remote_lock once owner == NULL
    volatile int remote_lock;            // Touched ONLY on cross-thread free and thread exit
    uint32_t tier;
    uint32_t committed_charged;
    uint32_t _pad_align32;
    uint8_t memory[SPH_SLAB_CHUNK_CAPACITY - 80];
} sph_slab_chunk;

/* Compile-time check: sph_slab_chunk.memory must start at byte 80 (16-byte aligned). */
typedef char sph_check_chunk_offset_[(offsetof(sph_slab_chunk, memory) == 80) ? 1 : -1];

typedef struct sph_slab_tier_cache {
    sph_slab_block* free_pool;
    uint8_t* bump;
    uint8_t* limit;
    sph_slab_chunk* current_chunk;
    sph_slab_chunk* chunk_head;
    size_t chunk_count;
} sph_slab_tier_cache;

#define SPH_FREED_HISTORY_SIZE 512
#define SPH_FREED_HISTORY_MASK (SPH_FREED_HISTORY_SIZE - 1)
#define SPH_STR_CACHE_SIZE 256
#define SPH_STR_CACHE_MASK (SPH_STR_CACHE_SIZE - 1)
#define SPH_OWNED_PAGE_SLOTS 32
#define SPH_OWNED_PAGE_MASK (SPH_OWNED_PAGE_SLOTS - 1)

typedef struct {
    char* ptr;
    size_t len;
    size_t cap;
} sph_str_cache_entry;

typedef struct {
    uintptr_t page_tag;
    uintptr_t min_p;
    uintptr_t mem_end;
    sph_slab_chunk* chunk;
    uint32_t stride;
    uint32_t stride_is_pow2;
} sph_owned_page_slot;

typedef struct sph_slab_thread_cache {
    sph_slab_tier_cache tiers[SPH_SLAB_NUM_TIERS];
    sph_owned_page_slot owned_pages[SPH_OWNED_PAGE_SLOTS];
    void* freed_history[SPH_FREED_HISTORY_SIZE];
    sph_str_cache_entry str_cache[SPH_STR_CACHE_SIZE];
    sph_str_cache_entry str_mru;
    sph_exception_state exc_state;
    int64_t local_alloc_count;
    int64_t local_free_count;
    int64_t local_current_bytes;
    int64_t local_peak_bytes;
    int64_t local_total_alloc_bytes;
    int64_t local_total_freed_bytes;
    uint64_t local_tier_hits[SPH_SLAB_NUM_TIERS];
    uint64_t local_large_hits;
    struct sph_slab_thread_cache* active_prev;
    struct sph_slab_thread_cache* active_next;
    void* hazard_chunk;
    void* hazard_table;
} sph_slab_thread_cache;

static volatile int g_tc_registry_lock = 0;
static sph_slab_thread_cache* g_active_tc_head = NULL;
static int64_t g_retired_alloc_count = 0;
static int64_t g_retired_free_count = 0;
static int64_t g_retired_current_bytes = 0;
static int64_t g_retired_peak_bytes = 0;
static int64_t g_retired_total_alloc_bytes = 0;
static int64_t g_retired_total_freed_bytes = 0;
static int64_t g_global_live_bytes = 0;
static int64_t g_global_peak_bytes = 0;
static int64_t g_global_total_alloc_bytes = 0;
static int64_t g_global_total_freed_bytes = 0;
static int64_t g_aux_alloc_count = 0;
static int64_t g_aux_free_count = 0;
static int64_t g_aux_alloc_bytes = 0;
static int64_t g_sized_aux_live_bytes = 0;
static volatile int32_t g_allow_url_fopen = 0;
static uint64_t g_retired_tier_hits[SPH_SLAB_NUM_TIERS] = {0};
static uint64_t g_retired_large_hits = 0;

static int64_t g_sph_memory_limit_bytes = 0;
static int64_t g_sph_arena_default_bytes = 65536;
static int64_t g_sph_committed_bytes = 0;
static volatile int g_sph_limit_env_init = 0;
static volatile int g_sph_mem_limit_locked = 0;
static volatile int g_sph_arena_cap_locked = 0;

static uint64_t g_heap_cookie_secret = 0;
static volatile int g_heap_cookie_init = 0;

static inline void sph_cpu_relax(void) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#if defined(_MSC_VER)
    YieldProcessor();
#else
    __builtin_ia32_pause();
#endif
#endif
}

static inline void sph_tc_lock(void) {
    while (__atomic_exchange_n(&g_tc_registry_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
}

static inline void sph_tc_unlock(void) {
    __atomic_store_n(&g_tc_registry_lock, 0, __ATOMIC_RELEASE);
}

static inline void sph_chunk_lock(sph_slab_chunk* c) {
    while (__atomic_exchange_n(&c->remote_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
}

static inline void sph_chunk_unlock(sph_slab_chunk* c) {
    __atomic_store_n(&c->remote_lock, 0, __ATOMIC_RELEASE);
}

static inline void sph_global_add_live_bytes(int64_t delta) {
    int64_t live = __atomic_add_fetch(&g_global_live_bytes, delta, __ATOMIC_RELAXED);
    int64_t peak = __atomic_load_n(&g_global_peak_bytes, __ATOMIC_RELAXED);
    while (live > peak) {
        if (__atomic_compare_exchange_n(&g_global_peak_bytes, &peak, live, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

static inline void sph_global_sub_live_bytes(int64_t delta) {
    __atomic_sub_fetch(&g_global_live_bytes, delta, __ATOMIC_RELAXED);
}

static inline uint32_t sph_get_heap_cookie_secret(void) {
    if (__atomic_load_n(&g_heap_cookie_init, __ATOMIC_ACQUIRE) == 2) {
        return (uint32_t)__atomic_load_n(&g_heap_cookie_secret, __ATOMIC_RELAXED);
    }
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_heap_cookie_init, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        uint64_t s = ((uint64_t)sph_random_u32() << 32) | (uint64_t)sph_random_u32();
        if (s == 0) s = UINT64_C(0x9e3779b97f4a7c15);
        __atomic_store_n(&g_heap_cookie_secret, s, __ATOMIC_RELAXED);
        __atomic_store_n(&g_heap_cookie_init, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_heap_cookie_init, __ATOMIC_ACQUIRE) != 2) {}
    }
    return (uint32_t)__atomic_load_n(&g_heap_cookie_secret, __ATOMIC_RELAXED);
}

static inline uint32_t sph_compute_block_cookie(const void* blk, uint32_t magic) {
    uintptr_t addr = (uintptr_t)blk;
    uint32_t secret = sph_get_heap_cookie_secret();
    return (uint32_t)((addr >> 4) ^ (addr >> 20) ^ (uint64_t)secret ^ (uint64_t)magic);
}

static inline int sph_checked_add_size(size_t a, size_t b, size_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_add_overflow(a, b, out);
#else
    if (a > SIZE_MAX - b) return 0;
    *out = a + b;
    return 1;
#endif
}

static inline int sph_checked_mul_size(size_t a, size_t b, size_t* out) {
#if defined(__GNUC__) || defined(__clang__)
    return !__builtin_mul_overflow(a, b, out);
#else
    if (a != 0 && b > SIZE_MAX / a) return 0;
    *out = a * b;
    return 1;
#endif
}

static void sph_tc_register(sph_slab_thread_cache* tc) {
    sph_tc_lock();
    tc->active_prev = NULL;
    tc->active_next = g_active_tc_head;
    if (g_active_tc_head) {
        g_active_tc_head->active_prev = tc;
    }
    g_active_tc_head = tc;
    sph_tc_unlock();
}

static void sph_tc_retire(sph_slab_thread_cache* tc) {
    __atomic_store_n(&tc->hazard_chunk, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&tc->hazard_table, NULL, __ATOMIC_RELEASE);
    sph_tc_lock();
    g_retired_alloc_count += __atomic_load_n(&tc->local_alloc_count, __ATOMIC_RELAXED);
    g_retired_free_count += __atomic_load_n(&tc->local_free_count, __ATOMIC_RELAXED);
    g_retired_current_bytes += __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED);
    g_retired_total_alloc_bytes += __atomic_load_n(&tc->local_total_alloc_bytes, __ATOMIC_RELAXED);
    g_retired_total_freed_bytes += __atomic_load_n(&tc->local_total_freed_bytes, __ATOMIC_RELAXED);
    int64_t lp = __atomic_load_n(&tc->local_peak_bytes, __ATOMIC_RELAXED);
    if (lp > 0) {
        g_retired_peak_bytes += lp;
    }
    int64_t gpeak = __atomic_load_n(&g_global_peak_bytes, __ATOMIC_RELAXED);
    while (lp > gpeak) {
        if (__atomic_compare_exchange_n(&g_global_peak_bytes, &gpeak, lp, 1,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            break;
        }
    }
    for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
        g_retired_tier_hits[t] += __atomic_load_n(&tc->local_tier_hits[t], __ATOMIC_RELAXED);
    }
    g_retired_large_hits += __atomic_load_n(&tc->local_large_hits, __ATOMIC_RELAXED);
    if (tc->active_prev) {
        tc->active_prev->active_next = tc->active_next;
    } else if (g_active_tc_head == tc) {
        g_active_tc_head = tc->active_next;
    }
    if (tc->active_next) {
        tc->active_next->active_prev = tc->active_prev;
    }
    tc->active_prev = NULL;
    tc->active_next = NULL;
    sph_tc_unlock();
}

static void sph_chunk_dir_retire_and_free(sph_slab_chunk* chunk);

static void sph_slab_retire_chunks(sph_slab_thread_cache* tc) {
    for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
        sph_slab_chunk* c = tc->tiers[t].chunk_head;
        while (c) {
            sph_slab_chunk* next = c->next;
            sph_chunk_lock(c);
            int64_t live = c->owner_allocs - c->owner_frees - c->remote_freed_locked;
            c->orphan_live = live;
            __atomic_store_n(&c->owner, NULL, __ATOMIC_RELEASE);
            sph_chunk_unlock(c);
            if (live <= 0) {
                sph_chunk_dir_retire_and_free(c);
            }
            c = next;
        }
        tc->tiers[t].free_pool = NULL;
        tc->tiers[t].bump = NULL;
        tc->tiers[t].limit = NULL;
        tc->tiers[t].current_chunk = NULL;
        tc->tiers[t].chunk_head = NULL;
        tc->tiers[t].chunk_count = 0;
    }
}

#if defined(_WIN32)
static DWORD g_core_tls_index = TLS_OUT_OF_INDEXES;
static DWORD g_slab_fls_index = FLS_OUT_OF_INDEXES;
#if defined(__GNUC__) || defined(__clang__)
static __thread sph_slab_thread_cache* t_slab_fast = NULL;
static __thread int t_slab_exiting = 0;
#endif

static void sph_slab_thread_cleanup(void* arg);

static VOID WINAPI sph_slab_fls_destructor(PVOID lpFlsData) {
    sph_slab_thread_cleanup(lpFlsData);
}

static inline DWORD sph_ensure_win32_tls_slot(void) {
    DWORD idx = __atomic_load_n(&g_core_tls_index, __ATOMIC_ACQUIRE);
    if (idx == TLS_OUT_OF_INDEXES) {
        DWORD new_idx = TlsAlloc();
        if (new_idx != TLS_OUT_OF_INDEXES) {
            DWORD expected = TLS_OUT_OF_INDEXES;
            if (!__atomic_compare_exchange_n(&g_core_tls_index, &expected, new_idx, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                TlsFree(new_idx);
                idx = expected;
            } else {
                idx = new_idx;
            }
        }
    }
    return idx;
}

static inline void sph_slab_register_tls_destructor(sph_slab_thread_cache* tc) {
    DWORD fls = __atomic_load_n(&g_slab_fls_index, __ATOMIC_ACQUIRE);
    if (fls == FLS_OUT_OF_INDEXES) {
        DWORD new_fls = FlsAlloc(sph_slab_fls_destructor);
        if (new_fls != FLS_OUT_OF_INDEXES) {
            DWORD expected = FLS_OUT_OF_INDEXES;
            if (!__atomic_compare_exchange_n(&g_slab_fls_index, &expected, new_fls, 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                FlsFree(new_fls);
                fls = expected;
            } else {
                fls = new_fls;
            }
        }
    }
    if (fls != FLS_OUT_OF_INDEXES) {
        FlsSetValue(fls, tc);
    }
}

static void sph_slab_thread_cleanup(void* arg) {
    sph_slab_thread_cache* tc = (sph_slab_thread_cache*)arg;
    if (!tc) return;
#if defined(__GNUC__) || defined(__clang__)
    if (t_slab_fast == tc) {
        t_slab_exiting = 1;
        t_slab_fast = NULL;
    }
#endif
    DWORD tls_idx = __atomic_load_n(&g_core_tls_index, __ATOMIC_ACQUIRE);
    if (tls_idx != TLS_OUT_OF_INDEXES && TlsGetValue(tls_idx) == tc) {
        TlsSetValue(tls_idx, NULL);
    }
    sph_tc_retire(tc);
    sph_slab_retire_chunks(tc);
    free(tc);
}

static inline sph_slab_thread_cache* sph_slab_get_tls(void) {
#if defined(__GNUC__) || defined(__clang__)
    return t_slab_fast;
#else
    DWORD idx = __atomic_load_n(&g_core_tls_index, __ATOMIC_ACQUIRE);
    if (idx == TLS_OUT_OF_INDEXES) return NULL;
    return (sph_slab_thread_cache*)TlsGetValue(idx);
#endif
}

static inline sph_slab_thread_cache* sph_slab_get_or_init_cache(void) {
#if defined(__GNUC__) || defined(__clang__)
    if (t_slab_exiting) return NULL;
    sph_slab_thread_cache* tc = t_slab_fast;
    if (tc) return tc;
#endif
    DWORD idx = sph_ensure_win32_tls_slot();
    if (idx == TLS_OUT_OF_INDEXES) return NULL;
    sph_slab_thread_cache* found = (sph_slab_thread_cache*)TlsGetValue(idx);
    if (!found) {
        found = (sph_slab_thread_cache*)calloc(1, sizeof(sph_slab_thread_cache));
        if (!found) return NULL;
        TlsSetValue(idx, found);
        sph_tc_register(found);
        sph_slab_register_tls_destructor(found);
    }
#if defined(__GNUC__) || defined(__clang__)
    t_slab_fast = found;
#endif
    return found;
}
#else
static __thread sph_slab_thread_cache* t_slab = NULL;
static __thread int t_slab_exiting = 0;
static pthread_key_t g_slab_pthread_key;
static pthread_once_t g_slab_pthread_once = PTHREAD_ONCE_INIT;
static int g_slab_pthread_ready = 0;

static void sph_slab_thread_cleanup(void* arg) {
    sph_slab_thread_cache* tc = (sph_slab_thread_cache*)arg;
    if (!tc) return;
    t_slab_exiting = 1;
    if (t_slab == tc) {
        t_slab = NULL;
    }
    sph_tc_retire(tc);
    sph_slab_retire_chunks(tc);
    free(tc);
}

static void sph_slab_pthread_init(void) {
    if (pthread_key_create(&g_slab_pthread_key, sph_slab_thread_cleanup) == 0) {
        __atomic_store_n(&g_slab_pthread_ready, 1, __ATOMIC_RELEASE);
    }
}

static inline sph_slab_thread_cache* sph_slab_get_tls(void) {
    return t_slab;
}

static inline sph_slab_thread_cache* sph_slab_get_or_init_cache(void) {
    if (t_slab_exiting) return NULL;
    sph_slab_thread_cache* tc = t_slab;
    if (!tc) {
        tc = (sph_slab_thread_cache*)calloc(1, sizeof(sph_slab_thread_cache));
        if (!tc) return NULL;
        t_slab = tc;
        sph_tc_register(tc);
        pthread_once(&g_slab_pthread_once, sph_slab_pthread_init);
        if (__atomic_load_n(&g_slab_pthread_ready, __ATOMIC_ACQUIRE)) {
            (void)pthread_setspecific(g_slab_pthread_key, tc);
        }
    }
    return tc;
}
#endif

static inline int sph_slab_tier_for_size(int64_t size) {
    if (size <= 32) return 0;
    if (size <= 64) return 1;
    if (size <= 128) return 2;
    if (size <= 256) return 3;
    if (size <= 512) return 4;
    return -1;
}

static int64_t g_fallback_alloc_count = 0;
static int64_t g_fallback_free_count = 0;
static int64_t g_fallback_current_bytes = 0;

typedef struct {
    void* ptr;
    int64_t bytes;
} sph_quarantine_entry;

static sph_quarantine_entry g_quarantine_ring[SPH_QUARANTINE_SLOTS] = {{NULL, 0}};
static size_t g_quarantine_pos = 0;
static int64_t g_quarantine_bytes = 0;
static volatile int g_quarantine_lock = 0;
static int g_quarantine_atexit = 0;

static void sph_quarantine_flush(void) {
    while (__atomic_exchange_n(&g_quarantine_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    for (size_t i = 0; i < SPH_QUARANTINE_SLOTS; ++i) {
        if (g_quarantine_ring[i].ptr) {
            free(g_quarantine_ring[i].ptr);
            g_quarantine_ring[i].ptr = NULL;
            g_quarantine_ring[i].bytes = 0;
        }
    }
    g_quarantine_pos = 0;
    g_quarantine_bytes = 0;
    __atomic_store_n(&g_quarantine_lock, 0, __ATOMIC_RELEASE);
}

static void sph_quarantine_push(void* raw_lhdr, int64_t freed_bytes) {
    int64_t sz = freed_bytes > 0 ? freed_bytes : 0;
    int64_t lim = __atomic_load_n(&g_sph_memory_limit_bytes, __ATOMIC_RELAXED);
    if (lim > 0 && sz > lim / 4) {
        sph_quarantine_flush();
        free(raw_lhdr);
        return;
    }
    if (__atomic_exchange_n(&g_quarantine_atexit, 1, __ATOMIC_ACQ_REL) == 0) {
        atexit(sph_quarantine_flush);
    }
    while (__atomic_exchange_n(&g_quarantine_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    if (lim > 0 && g_quarantine_bytes + sz > lim / 2) {
        for (size_t i = 0; i < SPH_QUARANTINE_SLOTS; ++i) {
            if (g_quarantine_ring[i].ptr) {
                free(g_quarantine_ring[i].ptr);
                g_quarantine_ring[i].ptr = NULL;
                g_quarantine_ring[i].bytes = 0;
            }
        }
        g_quarantine_bytes = 0;
    }
    void* evicted = g_quarantine_ring[g_quarantine_pos].ptr;
    int64_t evicted_sz = g_quarantine_ring[g_quarantine_pos].bytes;
    g_quarantine_ring[g_quarantine_pos].ptr = raw_lhdr;
    g_quarantine_ring[g_quarantine_pos].bytes = sz;
    g_quarantine_bytes = g_quarantine_bytes - evicted_sz + sz;
    if (g_quarantine_bytes < 0) g_quarantine_bytes = 0;
    g_quarantine_pos = (g_quarantine_pos + 1) % SPH_QUARANTINE_SLOTS;
    __atomic_store_n(&g_quarantine_lock, 0, __ATOMIC_RELEASE);
    if (evicted) {
        free(evicted);
    }
}

typedef struct {
    const char* site;
    int64_t allocs;
    int64_t bytes;
} sph_profile_site_entry;

static int32_t g_mem_profile_enabled = 0;
static int32_t g_mem_profile_atexit_registered = 0;
static int32_t g_func_profile_enabled = 0;
static int32_t g_func_profile_atexit_registered = 0;
static char g_func_trace_path[512] = {0};
static int64_t g_prof_overhead_ns = 0;
static volatile int g_mem_profile_lock = 0;
static sph_profile_site_entry g_mem_profile_sites[SPH_PROFILE_SITE_BUCKETS];

#define SPH_PROF_MAX_STACK 128
#define SPH_PROF_FUNC_BUCKETS 256
#define SPH_PROF_MAX_TRACE_EVENTS 16384

typedef struct {
    const char* name;
    int64_t enter_ns;
    int64_t child_ns;
    int64_t direct_allocs;
    int64_t direct_bytes;
} sph_prof_frame;

typedef struct {
    const char* name;
    int64_t calls;
    int64_t inclusive_ns;
    int64_t exclusive_ns;
    int64_t allocs;
    int64_t alloc_bytes;
} sph_prof_func_stat;

typedef struct {
    const char* name;
    int64_t ts_ns;
    char ph;
    uint32_t tid;
} sph_prof_trace_ev;

static volatile int g_func_prof_lock = 0;
static sph_prof_func_stat* g_func_prof_stats = NULL;
static sph_prof_trace_ev* g_func_trace_events = NULL;
static size_t g_func_trace_count = 0;
static int64_t g_func_trace_origin_ns = 0;

static __thread sph_prof_frame t_prof_stack[SPH_PROF_MAX_STACK];
static __thread int t_prof_depth = 0;
static __thread uint32_t t_prof_tid_cached = 0;

static inline int64_t sph_prof_now_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    if (freq.QuadPart <= 0) return 0;
    return (int64_t)(((double)count.QuadPart * 1000000000.0) / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

static inline uint32_t sph_prof_get_tid(void) {
    if (t_prof_tid_cached != 0) return t_prof_tid_cached;
#ifdef _WIN32
    t_prof_tid_cached = (uint32_t)GetCurrentThreadId();
#else
    t_prof_tid_cached = (uint32_t)(uintptr_t)pthread_self();
#endif
    if (t_prof_tid_cached == 0) t_prof_tid_cached = 1;
    return t_prof_tid_cached;
}

static inline void sph_prof_note_alloc_frame(int64_t bytes) {
    if (__atomic_load_n(&g_func_profile_enabled, __ATOMIC_RELAXED) && t_prof_depth > 0) {
        int idx = t_prof_depth - 1;
        if (idx >= SPH_PROF_MAX_STACK) idx = SPH_PROF_MAX_STACK - 1;
        t_prof_stack[idx].direct_allocs++;
        t_prof_stack[idx].direct_bytes += (bytes > 0 ? bytes : 0);
    }
}

void sph_panic(const char* msg);

static int sph_parse_byte_limit_cstr(const char* raw, int default_mib_when_unitless, int64_t* out_bytes) {
    if (!raw || !out_bytes) return 0;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    if (*raw == '\0') return 0;
    if ((raw[0] == '-' && raw[1] == '1' && raw[2] == '\0') ||
        (raw[0] == '0' && raw[1] == '\0')) {
        *out_bytes = 0;
        return 1;
    }
    if (*raw == '-') return 0;
    uint64_t val = 0;
    int has_digit = 0;
    while (*raw && isdigit((unsigned char)*raw)) {
        uint64_t d = (uint64_t)(*raw - '0');
        if (val > ((uint64_t)INT64_MAX - d) / 10ULL) return 0;
        val = val * 10ULL + d;
        has_digit = 1;
        raw++;
    }
    if (!has_digit) return 0;
    while (*raw && isspace((unsigned char)*raw)) raw++;
    uint64_t mult = default_mib_when_unitless ? (1024ULL * 1024ULL) : 1ULL;
    if (*raw != '\0') {
        char c0 = (char)tolower((unsigned char)raw[0]);
        if (c0 == 'b') mult = 1ULL;
        else if (c0 == 'k') mult = 1024ULL;
        else if (c0 == 'm') mult = 1024ULL * 1024ULL;
        else if (c0 == 'g') mult = 1024ULL * 1024ULL * 1024ULL;
        else return 0;
    }
    if (val > (uint64_t)INT64_MAX / mult) return 0;
    *out_bytes = (int64_t)(val * mult);
    return 1;
}

static inline void sph_ensure_limit_env_init(void) {
    if (__atomic_load_n(&g_sph_limit_env_init, __ATOMIC_ACQUIRE) == 2) return;
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_sph_limit_env_init, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        const char* mlim = getenv("SPH_MEMORY_LIMIT");
        int64_t parsed = 0;
        if (mlim && mlim[0] != '\0' && sph_parse_byte_limit_cstr(mlim, 0, &parsed)) {
            __atomic_store_n(&g_sph_memory_limit_bytes, parsed > 0 ? parsed : 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_sph_mem_limit_locked, 1, __ATOMIC_RELAXED);
        }
        const char* ainit = getenv("SPH_ARENA_INITIAL_MB");
        int64_t aparsed = 0;
        if (ainit && ainit[0] != '\0' && sph_parse_byte_limit_cstr(ainit, 1, &aparsed) && aparsed > 0) {
            __atomic_store_n(&g_sph_arena_default_bytes, aparsed, __ATOMIC_RELAXED);
            __atomic_store_n(&g_sph_arena_cap_locked, 1, __ATOMIC_RELAXED);
        }
        const char* url_fopen_env = getenv("SPH_ALLOW_URL_FOPEN");
        if (url_fopen_env && (strcmp(url_fopen_env, "1") == 0 ||
                              strcmp(url_fopen_env, "true") == 0 ||
                              strcmp(url_fopen_env, "on") == 0)) {
            __atomic_store_n(&g_allow_url_fopen, 1, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&g_sph_limit_env_init, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_sph_limit_env_init, __ATOMIC_ACQUIRE) != 2) {
            sph_cpu_relax();
        }
    }
}

static inline int64_t sph_effective_memory_limit(void) {
    if (__builtin_expect(__atomic_load_n(&g_sph_limit_env_init, __ATOMIC_ACQUIRE) != 2, 0)) {
        sph_ensure_limit_env_init();
    }
    return __atomic_load_n(&g_sph_memory_limit_bytes, __ATOMIC_RELAXED);
}

static inline void sph_committed_reserve(int64_t delta) {
    if (delta <= 0) return;
    int64_t lim = sph_effective_memory_limit();
    int64_t next = __atomic_add_fetch(&g_sph_committed_bytes, delta, __ATOMIC_RELAXED);
    if (__builtin_expect(lim > 0 && next > lim, 0)) {
        __atomic_sub_fetch(&g_sph_committed_bytes, delta, __ATOMIC_RELAXED);
        sph_panic("Out of memory: runtime memory_limit exceeded");
    }
}

static inline void sph_committed_release(int64_t delta) {
    if (delta <= 0) return;
    int64_t next = __atomic_sub_fetch(&g_sph_committed_bytes, delta, __ATOMIC_RELAXED);
    if (next < 0) {
        __atomic_store_n(&g_sph_committed_bytes, 0, __ATOMIC_RELAXED);
    }
}

void sph_set_memory_limit(int64_t max_bytes) {
    sph_ensure_limit_env_init();
    __atomic_store_n(&g_sph_memory_limit_bytes, max_bytes > 0 ? max_bytes : 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_sph_mem_limit_locked, max_bytes >= 0 ? 1 : 0, __ATOMIC_RELEASE);
}

int64_t sph_get_memory_limit(void) {
    return sph_effective_memory_limit();
}

void sph_set_arena_default_capacity(int64_t initial_bytes) {
    sph_ensure_limit_env_init();
    if (initial_bytes > 0) {
        __atomic_store_n(&g_sph_arena_default_bytes, initial_bytes, __ATOMIC_RELEASE);
        __atomic_store_n(&g_sph_arena_cap_locked, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&g_sph_arena_default_bytes, 65536, __ATOMIC_RELEASE);
        __atomic_store_n(&g_sph_arena_cap_locked, 0, __ATOMIC_RELEASE);
    }
}

int64_t sph_get_arena_default_capacity(void) {
    sph_ensure_limit_env_init();
    return __atomic_load_n(&g_sph_arena_default_bytes, __ATOMIC_RELAXED);
}

void sph_runtime_configure_limits(int64_t memory_limit_bytes, int64_t arena_initial_bytes) {
    sph_ensure_limit_env_init();
    if (!__atomic_load_n(&g_sph_mem_limit_locked, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&g_sph_memory_limit_bytes,
                         memory_limit_bytes > 0 ? memory_limit_bytes : 0,
                         __ATOMIC_RELEASE);
    }
    if (!__atomic_load_n(&g_sph_arena_cap_locked, __ATOMIC_ACQUIRE) && arena_initial_bytes > 0) {
        __atomic_store_n(&g_sph_arena_default_bytes, arena_initial_bytes, __ATOMIC_RELEASE);
    }
}

static inline void sph_aux_check_limit(int64_t bytes) {
    int64_t sz = bytes > 0 ? bytes : 0;
    int64_t lim = sph_effective_memory_limit();
    if (__builtin_expect(lim > 0 && sz > 0, 0)) {
        int64_t glive = __atomic_load_n(&g_global_live_bytes, __ATOMIC_RELAXED);
        int64_t comm = __atomic_load_n(&g_sph_committed_bytes, __ATOMIC_RELAXED);
        int64_t heap_used = (glive > comm) ? glive : comm;
        if (heap_used < 0) heap_used = 0;
        int64_t aux_live = __atomic_load_n(&g_sized_aux_live_bytes, __ATOMIC_RELAXED);
        if (aux_live < 0) aux_live = 0;
        int64_t total_live = (aux_live <= INT64_MAX - heap_used) ? (heap_used + aux_live) : INT64_MAX;
        if (sz > lim || total_live > lim - sz) {
            sph_panic("Out of memory: runtime memory_limit exceeded");
        }
    }
}

static inline void sph_aux_account_alloc(int64_t bytes) {
    int64_t sz = bytes > 0 ? bytes : 0;
    sph_aux_check_limit(sz);
    __atomic_fetch_add(&g_aux_alloc_count, 1, __ATOMIC_RELAXED);
    if (sz > 0) {
        __atomic_fetch_add(&g_aux_alloc_bytes, sz, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_global_total_alloc_bytes, sz, __ATOMIC_RELAXED);
    }
    sph_prof_note_alloc_frame(sz);
}

static inline void sph_aux_account_sized_reserve(int64_t delta) {
    if (delta <= 0) return;
    sph_aux_check_limit(delta);
    __atomic_fetch_add(&g_sized_aux_live_bytes, delta, __ATOMIC_RELAXED);
}

static inline void sph_aux_account_sized_release(int64_t delta) {
    if (delta <= 0) return;
    int64_t next = __atomic_sub_fetch(&g_sized_aux_live_bytes, delta, __ATOMIC_RELAXED);
    if (next < 0) {
        __atomic_store_n(&g_sized_aux_live_bytes, 0, __ATOMIC_RELAXED);
    }
}

static inline void sph_aux_account_free(void) {
    __atomic_fetch_add(&g_aux_free_count, 1, __ATOMIC_RELAXED);
}

static void sph_prof_record_trace_ev(const char* name, char ph, int64_t ts_ns, uint32_t tid) {
    if (g_func_trace_path[0] == '\0') return;
    while (__atomic_exchange_n(&g_func_prof_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    if (!g_func_trace_events) {
        g_func_trace_events = (sph_prof_trace_ev*)calloc(SPH_PROF_MAX_TRACE_EVENTS, sizeof(sph_prof_trace_ev));
    }
    if (g_func_trace_origin_ns == 0) {
        g_func_trace_origin_ns = ts_ns;
    }
    if (g_func_trace_events && g_func_trace_count < SPH_PROF_MAX_TRACE_EVENTS) {
        g_func_trace_events[g_func_trace_count].name = name ? name : "<anon>";
        g_func_trace_events[g_func_trace_count].ph = ph;
        g_func_trace_events[g_func_trace_count].ts_ns = ts_ns - g_func_trace_origin_ns;
        g_func_trace_events[g_func_trace_count].tid = tid;
        g_func_trace_count++;
    }
    __atomic_store_n(&g_func_prof_lock, 0, __ATOMIC_RELEASE);
}

void sph_prof_func_enter(const char* name) {
    if (!__atomic_load_n(&g_func_profile_enabled, __ATOMIC_RELAXED)) return;
    int64_t t0 = sph_prof_now_ns();
    if (t_prof_depth < SPH_PROF_MAX_STACK) {
        sph_prof_frame* fr = &t_prof_stack[t_prof_depth];
        fr->name = name ? name : "<anon>";
        fr->enter_ns = t0;
        fr->child_ns = 0;
        fr->direct_allocs = 0;
        fr->direct_bytes = 0;
    }
    t_prof_depth++;
    sph_prof_record_trace_ev(name, 'B', t0, sph_prof_get_tid());
    int64_t t1 = sph_prof_now_ns();
    if (t1 > t0) {
        __atomic_fetch_add(&g_prof_overhead_ns, t1 - t0, __ATOMIC_RELAXED);
    }
}

void sph_prof_func_exit(const char* name) {
    if (!__atomic_load_n(&g_func_profile_enabled, __ATOMIC_RELAXED)) return;
    int64_t t0 = sph_prof_now_ns();
    if (t_prof_depth <= 0) return;
    t_prof_depth--;
    if (t_prof_depth < SPH_PROF_MAX_STACK) {
        sph_prof_frame fr = t_prof_stack[t_prof_depth];
        const char* fn = fr.name ? fr.name : (name ? name : "<anon>");
        int64_t total_ns = (t0 >= fr.enter_ns) ? (t0 - fr.enter_ns) : 0;
        int64_t self_ns = (total_ns >= fr.child_ns) ? (total_ns - fr.child_ns) : 0;
        if (t_prof_depth > 0) {
            t_prof_stack[t_prof_depth - 1].child_ns += total_ns;
        }
        int is_recursive = 0;
        for (int i = 0; i < t_prof_depth; ++i) {
            if (t_prof_stack[i].name == fn ||
                (t_prof_stack[i].name && fn && strcmp(t_prof_stack[i].name, fn) == 0)) {
                is_recursive = 1;
                break;
            }
        }
        while (__atomic_exchange_n(&g_func_prof_lock, 1, __ATOMIC_ACQUIRE) != 0) {
            sph_cpu_relax();
        }
        if (!g_func_prof_stats) {
            g_func_prof_stats = (sph_prof_func_stat*)calloc(SPH_PROF_FUNC_BUCKETS, sizeof(sph_prof_func_stat));
        }
        if (g_func_prof_stats) {
            for (size_t i = 0; i < SPH_PROF_FUNC_BUCKETS; ++i) {
                if (!g_func_prof_stats[i].name || g_func_prof_stats[i].name == fn ||
                    strcmp(g_func_prof_stats[i].name, fn) == 0) {
                    g_func_prof_stats[i].name = fn;
                    g_func_prof_stats[i].calls++;
                    if (!is_recursive) {
                        g_func_prof_stats[i].inclusive_ns += total_ns;
                    }
                    g_func_prof_stats[i].exclusive_ns += self_ns;
                    g_func_prof_stats[i].allocs += fr.direct_allocs;
                    g_func_prof_stats[i].alloc_bytes += fr.direct_bytes;
                    break;
                }
            }
        }
        __atomic_store_n(&g_func_prof_lock, 0, __ATOMIC_RELEASE);
        sph_prof_record_trace_ev(fn, 'E', t0, sph_prof_get_tid());
    }
    int64_t t1 = sph_prof_now_ns();
    if (t1 > t0) {
        __atomic_fetch_add(&g_prof_overhead_ns, t1 - t0, __ATOMIC_RELAXED);
    }
}

static void sph_write_json_escaped(FILE* f, const char* s) {
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    while (*p) {
        unsigned char c = *p++;
        if (c == '"') fputs("\\\"", f);
        else if (c == '\\') fputs("\\\\", f);
        else if (c == '\b') fputs("\\b", f);
        else if (c == '\f') fputs("\\f", f);
        else if (c == '\n') fputs("\\n", f);
        else if (c == '\r') fputs("\\r", f);
        else if (c == '\t') fputs("\\t", f);
        else if (c < 0x20) fprintf(f, "\\u%04x", (unsigned)c);
        else fputc((int)c, f);
    }
}

static void sph_prof_dump_func_report(void) {
    while (__atomic_exchange_n(&g_func_prof_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    int hasAny = 0;
    if (g_func_prof_stats) {
        for (size_t i = 0; i < SPH_PROF_FUNC_BUCKETS; ++i) {
            if (g_func_prof_stats[i].name) {
                if (!hasAny) {
                    fprintf(stderr, "\n=== SantientPHP Function Runtime Profile ===\n");
                    fprintf(stderr, "  %-28s %10s %10s %10s %10s %12s\n",
                            "Function", "Calls", "Self (ms)", "Incl (ms)", "Allocs", "AllocBytes");
                    hasAny = 1;
                }
                fprintf(stderr, "  %-28s %10lld %10.3f %10.3f %10lld %12lld\n",
                        g_func_prof_stats[i].name,
                        (long long)g_func_prof_stats[i].calls,
                        (double)g_func_prof_stats[i].exclusive_ns / 1000000.0,
                        (double)g_func_prof_stats[i].inclusive_ns / 1000000.0,
                        (long long)g_func_prof_stats[i].allocs,
                        (long long)g_func_prof_stats[i].alloc_bytes);
            }
        }
    }
    if (hasAny) {
        fprintf(stderr, "  Measured Profiler Overhead: %.3f ms\n",
                (double)__atomic_load_n(&g_prof_overhead_ns, __ATOMIC_RELAXED) / 1000000.0);
    }
    if (g_func_trace_path[0] != '\0') {
        FILE* tf = fopen(g_func_trace_path, "wb");
        if (tf) {
            fprintf(tf, "{\"traceEvents\":[");
            fprintf(tf, "{\"name\":\"process_name\",\"ph\":\"M\",\"pid\":1,\"tid\":1,\"args\":{\"name\":\"sph_runtime\"}}");
            if (g_func_trace_events) {
                for (size_t i = 0; i < g_func_trace_count; ++i) {
                    const sph_prof_trace_ev* ev = &g_func_trace_events[i];
                    fputs(",{\"name\":\"", tf);
                    sph_write_json_escaped(tf, ev->name);
                    fprintf(tf, "\",\"cat\":\"runtime\",\"ph\":\"%c\",\"ts\":%.3f,\"pid\":1,\"tid\":%u}",
                            ev->ph, (double)ev->ts_ns / 1000.0, (unsigned)ev->tid);
                }
            }
            fprintf(tf, "],\"displayTimeUnit\":\"ms\"}");
            fclose(tf);
        }
    }
    __atomic_store_n(&g_func_prof_lock, 0, __ATOMIC_RELEASE);
}

void sph_prof_enable_func_profiling(int32_t enable, const char* trace_out_path) {
    if (trace_out_path && trace_out_path[0]) {
        while (__atomic_exchange_n(&g_func_prof_lock, 1, __ATOMIC_ACQUIRE) != 0) {
            sph_cpu_relax();
        }
        snprintf(g_func_trace_path, sizeof(g_func_trace_path), "%s", trace_out_path);
        __atomic_store_n(&g_func_prof_lock, 0, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_func_profile_enabled, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (enable && __atomic_exchange_n(&g_func_profile_atexit_registered, 1, __ATOMIC_ACQ_REL) == 0) {
        atexit(sph_prof_dump_func_report);
    }
}

static void sph_mem_record_site(const char* site, int64_t size) {
    if (!__atomic_load_n(&g_mem_profile_enabled, __ATOMIC_RELAXED) || !site) return;
    while (__atomic_exchange_n(&g_mem_profile_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    int recorded = 0;
    for (size_t i = 0; i + 1 < SPH_PROFILE_SITE_BUCKETS; ++i) {
        if (!g_mem_profile_sites[i].site || g_mem_profile_sites[i].site == site ||
            strcmp(g_mem_profile_sites[i].site, site) == 0) {
            g_mem_profile_sites[i].site = site;
            g_mem_profile_sites[i].allocs++;
            g_mem_profile_sites[i].bytes += size;
            recorded = 1;
            break;
        }
    }
    if (!recorded) {
        size_t ov = SPH_PROFILE_SITE_BUCKETS - 1;
        g_mem_profile_sites[ov].site = "<overflow>";
        g_mem_profile_sites[ov].allocs++;
        g_mem_profile_sites[ov].bytes += size;
    }
    __atomic_store_n(&g_mem_profile_lock, 0, __ATOMIC_RELEASE);
}

static inline size_t hash_freed_ptr(void* ptr) {
    uintptr_t v = (uintptr_t)ptr;
    v ^= v >> 16;
    v ^= v >> 8;
    return (size_t)(v & SPH_FREED_HISTORY_MASK);
}

static inline int is_in_freed_history(void* ptr) {
    if (!ptr) return 0;
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (!tc) return 0;
    return tc->freed_history[hash_freed_ptr(ptr)] == ptr;
}

static inline void add_to_freed_history(void* ptr) {
    if (!ptr) return;
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (!tc) return;
    tc->freed_history[hash_freed_ptr(ptr)] = ptr;
}

static void sph_collect_mem_stats_ex(int64_t* out_allocs, int64_t* out_frees,
                                     int64_t* out_cur, int64_t* out_peak,
                                     uint64_t* out_tier_hits, uint64_t* out_large_hits) {
    sph_tc_lock();
    int64_t allocs = g_retired_alloc_count + __atomic_load_n(&g_fallback_alloc_count, __ATOMIC_RELAXED);
    int64_t frees = g_retired_free_count + __atomic_load_n(&g_fallback_free_count, __ATOMIC_RELAXED);
    int64_t cur = g_retired_current_bytes + __atomic_load_n(&g_fallback_current_bytes, __ATOMIC_RELAXED);
    if (out_tier_hits) {
        for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
            out_tier_hits[t] = g_retired_tier_hits[t];
        }
    }
    uint64_t large_hits = g_retired_large_hits;
    sph_slab_thread_cache* tc = g_active_tc_head;
    while (tc) {
        allocs += __atomic_load_n(&tc->local_alloc_count, __ATOMIC_RELAXED);
        frees += __atomic_load_n(&tc->local_free_count, __ATOMIC_RELAXED);
        cur += __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED);
        if (out_tier_hits) {
            for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
                out_tier_hits[t] += __atomic_load_n(&tc->local_tier_hits[t], __ATOMIC_RELAXED);
            }
        }
        large_hits += __atomic_load_n(&tc->local_large_hits, __ATOMIC_RELAXED);
        tc = tc->active_next;
    }
    if (cur < 0) {
        cur = 0;
    }
    int64_t peak = __atomic_load_n(&g_global_peak_bytes, __ATOMIC_ACQUIRE);
    if (g_retired_peak_bytes > peak) {
        peak = g_retired_peak_bytes;
    }
    if (cur > peak) {
        peak = cur;
    }
    sph_tc_unlock();
    if (out_allocs) *out_allocs = allocs;
    if (out_frees) *out_frees = frees;
    if (out_cur) *out_cur = cur;
    if (out_peak) *out_peak = peak;
    if (out_large_hits) *out_large_hits = large_hits;
}

static void sph_collect_mem_stats(int64_t* out_allocs, int64_t* out_frees,
                                  int64_t* out_cur, int64_t* out_peak) {
    sph_collect_mem_stats_ex(out_allocs, out_frees, out_cur, out_peak, NULL, NULL);
}

void sph_get_mem_stats_ex(sph_mem_stats_ex* out) {
    if (!out) return;
    sph_collect_mem_stats_ex(&out->total_allocs, &out->total_frees, &out->current_bytes,
                             &out->peak_bytes, out->tier_hits, &out->large_hits);
    sph_tc_lock();
    int64_t tot_alloc_b = g_retired_total_alloc_bytes + __atomic_load_n(&g_global_total_alloc_bytes, __ATOMIC_RELAXED);
    int64_t tot_free_b = g_retired_total_freed_bytes + __atomic_load_n(&g_global_total_freed_bytes, __ATOMIC_RELAXED);
    for (sph_slab_thread_cache* tc = g_active_tc_head; tc != NULL; tc = tc->active_next) {
        tot_alloc_b += __atomic_load_n(&tc->local_total_alloc_bytes, __ATOMIC_RELAXED);
        tot_free_b += __atomic_load_n(&tc->local_total_freed_bytes, __ATOMIC_RELAXED);
    }
    sph_tc_unlock();
    out->total_allocated_bytes = tot_alloc_b;
    out->total_freed_bytes = tot_free_b;
    out->aux_alloc_count = __atomic_load_n(&g_aux_alloc_count, __ATOMIC_RELAXED);
    out->aux_free_count = __atomic_load_n(&g_aux_free_count, __ATOMIC_RELAXED);
    out->aux_alloc_bytes = __atomic_load_n(&g_aux_alloc_bytes, __ATOMIC_RELAXED);
}

void sph_runtime_shutdown_cleanup(void) {
    sph_slab_trim_thread_cache();
    sph_quarantine_flush();
}

int64_t sph_alloc_count(void) {
    int64_t allocs = 0;
    sph_collect_mem_stats(&allocs, NULL, NULL, NULL);
    return allocs;
}

int64_t sph_free_count(void) {
    int64_t frees = 0;
    sph_collect_mem_stats(NULL, &frees, NULL, NULL);
    return frees;
}

int64_t sph_current_bytes(void) {
    int64_t cur = 0;
    sph_collect_mem_stats(NULL, NULL, &cur, NULL);
    return cur;
}

int64_t sph_peak_bytes(void) {
    int64_t peak = 0;
    sph_collect_mem_stats(NULL, NULL, NULL, &peak);
    return peak;
}

void sph_mem_reset_stats(void) {
    sph_quarantine_flush();
    sph_tc_lock();
    g_retired_alloc_count = 0;
    g_retired_free_count = 0;
    g_retired_current_bytes = 0;
    g_retired_peak_bytes = 0;
    g_retired_total_alloc_bytes = 0;
    g_retired_total_freed_bytes = 0;
    __atomic_store_n(&g_global_live_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_global_peak_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_global_total_alloc_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_global_total_freed_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sph_committed_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_alloc_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_free_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_alloc_bytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_sized_aux_live_bytes, 0, __ATOMIC_RELAXED);
    for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
        g_retired_tier_hits[t] = 0;
    }
    g_retired_large_hits = 0;
    __atomic_store_n(&g_fallback_alloc_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fallback_free_count, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_fallback_current_bytes, 0, __ATOMIC_RELAXED);
    sph_slab_thread_cache* tc = g_active_tc_head;
    while (tc) {
        __atomic_store_n(&tc->local_alloc_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_free_count, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_current_bytes, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_peak_bytes, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_total_alloc_bytes, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_total_freed_bytes, 0, __ATOMIC_RELAXED);
        for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
            __atomic_store_n(&tc->local_tier_hits[t], 0, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&tc->local_large_hits, 0, __ATOMIC_RELAXED);
        tc = tc->active_next;
    }
    sph_tc_unlock();

    while (__atomic_exchange_n(&g_mem_profile_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    memset(g_mem_profile_sites, 0, sizeof(g_mem_profile_sites));
    __atomic_store_n(&g_mem_profile_lock, 0, __ATOMIC_RELEASE);

    while (__atomic_exchange_n(&g_func_prof_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
    if (g_func_prof_stats) {
        memset(g_func_prof_stats, 0, SPH_PROF_FUNC_BUCKETS * sizeof(sph_prof_func_stat));
    }
    g_func_trace_count = 0;
    g_func_trace_origin_ns = 0;
    __atomic_store_n(&g_prof_overhead_ns, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_func_prof_lock, 0, __ATOMIC_RELEASE);

    sph_slab_thread_cache* cur_tc = sph_slab_get_tls();
    if (cur_tc) {
        for (size_t i = 0; i < SPH_FREED_HISTORY_SIZE; ++i) {
            cur_tc->freed_history[i] = NULL;
        }
        memset(&cur_tc->str_mru, 0, sizeof(cur_tc->str_mru));
        memset(cur_tc->str_cache, 0, sizeof(cur_tc->str_cache));
    }
}

void sph_mem_dump_leaks(void) {
    int64_t allocs = 0, frees = 0, cur = 0, peak = 0;
    sph_collect_mem_stats(&allocs, &frees, &cur, &peak);
    if (allocs > frees || cur > 0) {
        printf("[SantientPHP Memory Leak Report]\n");
        printf("  Allocations: %lld, Frees: %lld, Leaked: %lld blocks (%lld bytes)\n",
               (long long)allocs, (long long)frees, (long long)(allocs - frees), (long long)cur);
        printf("  Peak Memory: %lld bytes\n", (long long)peak);
    }
}

void sph_mem_dump_profile(void) {
    sph_mem_stats_ex ex;
    sph_get_mem_stats_ex(&ex);
    int64_t combined_allocs = ex.total_allocs + ex.aux_alloc_count;

    fprintf(stderr, "\n=== SantientPHP Memory Profile ===\n");
    fprintf(stderr, "  Total Allocations : %lld\n", (long long)combined_allocs);
    fprintf(stderr, "  Slab/Large Allocs : %lld (Frees: %lld)\n",
            (long long)ex.total_allocs, (long long)ex.total_frees);
    fprintf(stderr, "  Aux/String Allocs : %lld (Frees: %lld, Bytes: %lld)\n",
            (long long)ex.aux_alloc_count, (long long)ex.aux_free_count, (long long)ex.aux_alloc_bytes);
    fprintf(stderr, "  Total Allocated   : %lld bytes\n", (long long)ex.total_allocated_bytes);
    fprintf(stderr, "  Total Freed       : %lld bytes\n", (long long)ex.total_freed_bytes);
    fprintf(stderr, "  Live Bytes at Exit: %lld\n", (long long)ex.current_bytes);
    fprintf(stderr, "  Peak Live Bytes   : %lld\n", (long long)ex.peak_bytes);
    fprintf(stderr, "  Slab Tiers        : 32B=%llu, 64B=%llu, 128B=%llu, 256B=%llu, 512B=%llu, Large=%llu\n",
            (unsigned long long)ex.tier_hits[0], (unsigned long long)ex.tier_hits[1],
            (unsigned long long)ex.tier_hits[2], (unsigned long long)ex.tier_hits[3],
            (unsigned long long)ex.tier_hits[4], (unsigned long long)ex.large_hits);

    while (__atomic_exchange_n(&g_mem_profile_lock, 1, __ATOMIC_ACQUIRE) != 0) {}
    int printedHeader = 0;
    for (size_t i = 0; i < SPH_PROFILE_SITE_BUCKETS; ++i) {
        if (g_mem_profile_sites[i].site) {
            if (!printedHeader) {
                fprintf(stderr, "  Allocation Sites:\n");
                printedHeader = 1;
            }
            fprintf(stderr, "    %-36s : %8lld allocs, %10lld bytes\n",
                    g_mem_profile_sites[i].site,
                    (long long)g_mem_profile_sites[i].allocs,
                    (long long)g_mem_profile_sites[i].bytes);
        }
    }
    __atomic_store_n(&g_mem_profile_lock, 0, __ATOMIC_RELEASE);
}

void sph_mem_enable_profiling(int32_t enable) {
    __atomic_store_n(&g_mem_profile_enabled, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (enable && __atomic_exchange_n(&g_mem_profile_atexit_registered, 1, __ATOMIC_ACQ_REL) == 0) {
        atexit(sph_mem_dump_profile);
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor))
static void sph_auto_profile_init(void) {
    sph_ensure_limit_env_init();
    const char* env = getenv("SPH_MEM_PROFILE");
    if (env && env[0] == '1' && env[1] == '\0') {
        sph_mem_enable_profiling(1);
    }
    const char* fenv = getenv("SPH_FUNC_PROFILE");
    const char* tenv = getenv("SPH_TRACE_OUT");
    if ((fenv && fenv[0] == '1' && fenv[1] == '\0') || (tenv && tenv[0] != '\0')) {
        sph_prof_enable_func_profiling(1, tenv);
    }
}
#endif

#define SPH_ALLOC_SHARDS    32
#define SPH_ALLOC_EMPTY     ((uintptr_t)0)
#define SPH_ALLOC_TOMBSTONE ((uintptr_t)1)

typedef struct {
    uintptr_t* slots;
    size_t cap;
    size_t count;
    size_t used;
    volatile int lock;
} sph_alloc_shard;

static sph_alloc_shard g_sph_alloc_shards[SPH_ALLOC_SHARDS];

static inline size_t sph_alloc_shard_idx(uintptr_t key) {
    return (size_t)(((key >> 5) ^ (key >> 13)) & (SPH_ALLOC_SHARDS - 1));
}

static inline size_t sph_alloc_ptr_hash(uintptr_t k, size_t mask) {
    uint64_t x = (uint64_t)k;
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    x ^= (x >> 31);
    return (size_t)x & mask;
}

static inline void sph_alloc_shard_lock(sph_alloc_shard* sh) {
    while (__atomic_exchange_n(&sh->lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
}

static inline void sph_alloc_shard_unlock(sph_alloc_shard* sh) {
    __atomic_store_n(&sh->lock, 0, __ATOMIC_RELEASE);
}

static void sph_alloc_shard_rehash(sph_alloc_shard* sh, size_t new_cap) {
    uintptr_t* next = (uintptr_t*)calloc(new_cap, sizeof(uintptr_t));
    if (!next) sph_panic("sph_alloc: out of memory growing provenance registry");
    size_t mask = new_cap - 1;
    if (sh->slots) {
        for (size_t i = 0; i < sh->cap; ++i) {
            uintptr_t cur = sh->slots[i];
            if (cur > SPH_ALLOC_TOMBSTONE) {
                size_t idx = sph_alloc_ptr_hash(cur, mask);
                while (next[idx] != SPH_ALLOC_EMPTY) {
                    idx = (idx + 1) & mask;
                }
                next[idx] = cur;
            }
        }
        free(sh->slots);
    }
    sh->slots = next;
    sh->cap = new_cap;
    sh->used = sh->count;
}

static void sph_alloc_registry_add(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key <= SPH_ALLOC_TOMBSTONE) return;
    sph_alloc_shard* sh = &g_sph_alloc_shards[sph_alloc_shard_idx(key)];
    sph_alloc_shard_lock(sh);
    if (!sh->slots) {
        sph_alloc_shard_rehash(sh, 128);
    } else if ((sh->used + 1) * 2 >= sh->cap) {
        size_t next_cap = (sh->count * 4 >= sh->cap) ? (sh->cap * 2) : sh->cap;
        sph_alloc_shard_rehash(sh, next_cap);
    }
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_alloc_ptr_hash(key, mask);
        size_t first_tomb = (size_t)-1;
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == key) {
                sph_alloc_shard_unlock(sh);
                return;
            }
            if (cur == SPH_ALLOC_TOMBSTONE && first_tomb == (size_t)-1) {
                first_tomb = idx;
            } else if (cur == SPH_ALLOC_EMPTY) {
                size_t dst = (first_tomb != (size_t)-1) ? first_tomb : idx;
                if (sh->slots[dst] == SPH_ALLOC_EMPTY) {
                    sh->used++;
                }
                sh->slots[dst] = key;
                sh->count++;
                sph_alloc_shard_unlock(sh);
                return;
            }
            idx = (idx + 1) & mask;
        }
        if (first_tomb != (size_t)-1) {
            sh->slots[first_tomb] = key;
            sh->count++;
        }
    }
    sph_alloc_shard_unlock(sh);
}

static void sph_alloc_registry_remove(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key <= SPH_ALLOC_TOMBSTONE) return;
    sph_alloc_shard* sh = &g_sph_alloc_shards[sph_alloc_shard_idx(key)];
    sph_alloc_shard_lock(sh);
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_alloc_ptr_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == SPH_ALLOC_EMPTY) break;
            if (cur == key) {
                sh->slots[idx] = SPH_ALLOC_TOMBSTONE;
                if (sh->count > 0) sh->count--;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    sph_alloc_shard_unlock(sh);
}

static int sph_alloc_registry_contains(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key <= SPH_ALLOC_TOMBSTONE) return 0;
    sph_alloc_shard* sh = &g_sph_alloc_shards[sph_alloc_shard_idx(key)];
    sph_alloc_shard_lock(sh);
    int found = 0;
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_alloc_ptr_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == SPH_ALLOC_EMPTY) break;
            if (cur == key) {
                found = 1;
                break;
            }
            idx = (idx + 1) & mask;
        }
    }
    sph_alloc_shard_unlock(sh);
    return found;
}

typedef struct {
    uintptr_t page_tag;
    uintptr_t mem_start;
    uintptr_t mem_end;
    sph_slab_chunk* chunk;
    uint32_t stride;
    uint32_t state; // 0 = empty, 1 = active, 2 = tombstone
} sph_chunk_dir_slot;

typedef struct {
    size_t cap;
    size_t mask;
    size_t count;
    size_t used;
    sph_chunk_dir_slot* slots;
} sph_chunk_dir_table;

static volatile int g_chunk_dir_write_lock = 0;
static sph_chunk_dir_table* g_chunk_dir_table = NULL;

static inline void sph_chunk_dir_lock(void) {
    while (__atomic_exchange_n(&g_chunk_dir_write_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        sph_cpu_relax();
    }
}

static inline void sph_chunk_dir_unlock(void) {
    __atomic_store_n(&g_chunk_dir_write_lock, 0, __ATOMIC_RELEASE);
}

static void sph_chunk_dir_wait_hazard(const void* ptr, int is_table) {
    if (!ptr) return;
    for (;;) {
        int busy = 0;
        sph_tc_lock();
        for (sph_slab_thread_cache* tc = g_active_tc_head; tc != NULL; tc = tc->active_next) {
            void* h = __atomic_load_n(is_table ? &tc->hazard_table : &tc->hazard_chunk, __ATOMIC_SEQ_CST);
            if (h == ptr) {
                busy = 1;
                break;
            }
        }
        sph_tc_unlock();
        if (!busy) break;
        sph_cpu_relax();
    }
}

static sph_chunk_dir_table* sph_chunk_dir_alloc_table(size_t cap) {
    sph_chunk_dir_table* tbl = (sph_chunk_dir_table*)calloc(1, sizeof(sph_chunk_dir_table));
    if (!tbl) sph_panic("sph_alloc: out of memory allocating chunk directory");
    tbl->slots = (sph_chunk_dir_slot*)calloc(cap, sizeof(sph_chunk_dir_slot));
    if (!tbl->slots) sph_panic("sph_alloc: out of memory allocating chunk directory slots");
    tbl->cap = cap;
    tbl->mask = cap - 1;
    return tbl;
}

static void sph_chunk_dir_insert_locked(sph_chunk_dir_table* tbl, uintptr_t pg,
                                        uintptr_t mem_start, uintptr_t mem_end,
                                        sph_slab_chunk* chunk, uint32_t stride) {
    size_t idx = sph_alloc_ptr_hash(pg, tbl->mask);
    for (size_t step = 0; step < tbl->cap; ++step) {
        sph_chunk_dir_slot* s = &tbl->slots[idx];
        uint32_t st = __atomic_load_n(&s->state, __ATOMIC_RELAXED);
        if (st == 0) {
            s->page_tag = pg;
            s->mem_start = mem_start;
            s->mem_end = mem_end;
            s->chunk = chunk;
            s->stride = stride;
            tbl->used++;
            tbl->count++;
            __atomic_store_n(&s->state, 1U, __ATOMIC_RELEASE);
            return;
        }
        idx = (idx + 1) & tbl->mask;
    }
}

static void sph_chunk_dir_add(sph_slab_chunk* chunk, size_t stride) {
    if (!chunk) return;
    uintptr_t mem_start = (uintptr_t)chunk->memory;
    uintptr_t mem_end = (uintptr_t)chunk + sizeof(sph_slab_chunk);
    uintptr_t p0 = mem_start >> 16;
    uintptr_t p1 = (mem_end - 1) >> 16;
    size_t need = (p1 != p0) ? 2 : 1;

    sph_chunk_dir_lock();
    sph_chunk_dir_table* tbl = __atomic_load_n(&g_chunk_dir_table, __ATOMIC_RELAXED);
    sph_chunk_dir_table* old_tbl = NULL;
    if (!tbl) {
        tbl = sph_chunk_dir_alloc_table(1024);
        __atomic_store_n(&g_chunk_dir_table, tbl, __ATOMIC_RELEASE);
    } else if ((tbl->used + need) * 2 >= tbl->cap) {
        size_t next_cap = (tbl->count * 4 >= tbl->cap) ? (tbl->cap * 2) : tbl->cap;
        if (next_cap < 1024) next_cap = 1024;
        sph_chunk_dir_table* next = sph_chunk_dir_alloc_table(next_cap);
        for (size_t i = 0; i < tbl->cap; ++i) {
            sph_chunk_dir_slot* src = &tbl->slots[i];
            if (__atomic_load_n(&src->state, __ATOMIC_RELAXED) == 1U) {
                sph_chunk_dir_insert_locked(next, src->page_tag, src->mem_start,
                                            src->mem_end, src->chunk, src->stride);
            }
        }
        old_tbl = tbl;
        tbl = next;
    }

    sph_chunk_dir_insert_locked(tbl, p0, mem_start, mem_end, chunk, (uint32_t)stride);
    if (p1 != p0) {
        sph_chunk_dir_insert_locked(tbl, p1, mem_start, mem_end, chunk, (uint32_t)stride);
    }
    if (old_tbl) {
        __atomic_store_n(&g_chunk_dir_table, tbl, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    sph_chunk_dir_unlock();

    if (old_tbl) {
        sph_chunk_dir_wait_hazard(old_tbl, 1);
        free(old_tbl->slots);
        free(old_tbl);
    }
}

static void sph_chunk_dir_retire_and_free(sph_slab_chunk* chunk) {
    if (!chunk) return;
    uintptr_t mem_start = (uintptr_t)chunk->memory;
    uintptr_t mem_end = (uintptr_t)chunk + sizeof(sph_slab_chunk);
    uintptr_t pages[2] = { mem_start >> 16, (mem_end - 1) >> 16 };
    size_t npages = (pages[1] != pages[0]) ? 2 : 1;

    sph_chunk_dir_lock();
    sph_chunk_dir_table* tbl = __atomic_load_n(&g_chunk_dir_table, __ATOMIC_RELAXED);
    if (tbl && tbl->slots && tbl->cap > 0) {
        for (size_t k = 0; k < npages; ++k) {
            size_t idx = sph_alloc_ptr_hash(pages[k], tbl->mask);
            for (size_t step = 0; step < tbl->cap; ++step) {
                sph_chunk_dir_slot* s = &tbl->slots[idx];
                uint32_t st = __atomic_load_n(&s->state, __ATOMIC_RELAXED);
                if (st == 0U) break;
                if (st == 1U && s->chunk == chunk) {
                    __atomic_store_n(&s->state, 2U, __ATOMIC_RELEASE);
                    if (tbl->count > 0) tbl->count--;
                }
                idx = (idx + 1) & tbl->mask;
            }
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    sph_chunk_dir_unlock();

    sph_chunk_dir_wait_hazard(chunk, 0);
    if (chunk->committed_charged) {
        sph_committed_release((int64_t)sizeof(sph_slab_chunk));
    }
    free(chunk);
}

static inline int sph_is_aligned_slab_offset(uintptr_t addr, uintptr_t min_p, uint32_t stride, uint32_t is_pow2) {
    uintptr_t off = addr - min_p;
    if (is_pow2) {
        return (off & (uintptr_t)(stride - 1U)) == 0;
    }
    return (off % (uintptr_t)stride) == 0;
}

static inline void sph_tc_owned_page_add(sph_slab_thread_cache* tc, sph_slab_chunk* chunk, size_t stride) {
    if (!tc || !chunk) return;
    uintptr_t mem_start = (uintptr_t)chunk->memory;
    uintptr_t min_p = mem_start + sizeof(sph_slab_block);
    uintptr_t mem_end = (uintptr_t)chunk + sizeof(sph_slab_chunk);
    uintptr_t p0 = mem_start >> 16;
    uintptr_t p1 = (mem_end - 1) >> 16;
    uint32_t st32 = (uint32_t)stride;
    uint32_t pow2 = ((st32 & (st32 - 1U)) == 0U) ? 1U : 0U;

    sph_owned_page_slot* s0 = &tc->owned_pages[p0 & SPH_OWNED_PAGE_MASK];
    s0->page_tag = p0;
    s0->min_p = min_p;
    s0->mem_end = mem_end;
    s0->chunk = chunk;
    s0->stride = st32;
    s0->stride_is_pow2 = pow2;
    if (p1 != p0) {
        sph_owned_page_slot* s1 = &tc->owned_pages[p1 & SPH_OWNED_PAGE_MASK];
        s1->page_tag = p1;
        s1->min_p = min_p;
        s1->mem_end = mem_end;
        s1->chunk = chunk;
        s1->stride = st32;
        s1->stride_is_pow2 = pow2;
    }
}

static inline void sph_tc_owned_page_remove(sph_slab_thread_cache* tc, const sph_slab_chunk* chunk) {
    if (!tc || !chunk) return;
    for (size_t i = 0; i < SPH_OWNED_PAGE_SLOTS; ++i) {
        if (tc->owned_pages[i].chunk == chunk) {
            memset(&tc->owned_pages[i], 0, sizeof(sph_owned_page_slot));
        }
    }
}

#define SPH_HAZARD_DIR_LOCKED ((sph_slab_thread_cache*)(uintptr_t)1)

// Lock-free slab pointer lookup & hazard pin; returns 1 and pins chunk into tc->hazard_chunk if valid boundary in live chunk.
static int sph_chunk_dir_pin_slab_ptr(const void* ptr, sph_slab_chunk** out_chunk, sph_slab_thread_cache** out_tc) {
    uintptr_t addr = (uintptr_t)ptr;
    uintptr_t pg = addr >> 16;
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (!tc) tc = sph_slab_get_or_init_cache();

    if (!tc) {
        // Fallback during thread exit teardown when TLS is unavailable: keep dir lock until unpin
        sph_chunk_dir_lock();
        sph_chunk_dir_table* tbl = __atomic_load_n(&g_chunk_dir_table, __ATOMIC_RELAXED);
        sph_slab_chunk* found = NULL;
        if (tbl && tbl->slots && tbl->cap > 0) {
            size_t idx = sph_alloc_ptr_hash(pg, tbl->mask);
            for (size_t step = 0; step < tbl->cap; ++step) {
                sph_chunk_dir_slot* s = &tbl->slots[idx];
                uint32_t st = __atomic_load_n(&s->state, __ATOMIC_RELAXED);
                if (st == 0U) break;
                if (st == 1U && s->page_tag == pg) {
                    uintptr_t min_p = s->mem_start + sizeof(sph_slab_block);
                    uint32_t st32 = s->stride;
                    uint32_t pow2 = ((st32 & (st32 - 1U)) == 0U) ? 1U : 0U;
                    if (addr >= min_p && addr < s->mem_end && sph_is_aligned_slab_offset(addr, min_p, st32, pow2)) {
                        found = s->chunk;
                        break;
                    }
                }
                idx = (idx + 1) & tbl->mask;
            }
        }
        if (found) {
            *out_chunk = found;
            *out_tc = SPH_HAZARD_DIR_LOCKED;
            return 1;
        }
        sph_chunk_dir_unlock();
        return 0;
    }

retry_table:;
    sph_chunk_dir_table* tbl = __atomic_load_n(&g_chunk_dir_table, __ATOMIC_ACQUIRE);
    if (!tbl) return 0;
    __atomic_store_n(&tc->hazard_table, tbl, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_chunk_dir_table, __ATOMIC_ACQUIRE) != tbl) {
        __atomic_store_n(&tc->hazard_table, NULL, __ATOMIC_RELEASE);
        goto retry_table;
    }

    sph_slab_chunk* found = NULL;
    size_t idx = sph_alloc_ptr_hash(pg, tbl->mask);
    for (size_t step = 0; step < tbl->cap; ++step) {
        sph_chunk_dir_slot* s = &tbl->slots[idx];
        uint32_t st = __atomic_load_n(&s->state, __ATOMIC_ACQUIRE);
        if (st == 0U) break;
        if (st == 1U && s->page_tag == pg) {
            uintptr_t min_p = s->mem_start + sizeof(sph_slab_block);
            uint32_t st32 = s->stride;
            uint32_t pow2 = ((st32 & (st32 - 1U)) == 0U) ? 1U : 0U;
            if (addr >= min_p && addr < s->mem_end && sph_is_aligned_slab_offset(addr, min_p, st32, pow2)) {
                sph_slab_chunk* cand = s->chunk;
                __atomic_store_n(&tc->hazard_chunk, cand, __ATOMIC_SEQ_CST);
                if (__atomic_load_n(&s->state, __ATOMIC_ACQUIRE) == 1U) {
                    found = cand;
                    break;
                }
                __atomic_store_n(&tc->hazard_chunk, NULL, __ATOMIC_RELEASE);
            }
        }
        idx = (idx + 1) & tbl->mask;
    }
    __atomic_store_n(&tc->hazard_table, NULL, __ATOMIC_RELEASE);
    if (found) {
        *out_chunk = found;
        *out_tc = tc;
        return 1;
    }
    return 0;
}

static inline void sph_chunk_dir_unpin(sph_slab_thread_cache* tc, sph_slab_chunk* chunk) {
    (void)chunk;
    if (tc == SPH_HAZARD_DIR_LOCKED) {
        sph_chunk_dir_unlock();
    } else if (tc) {
        __atomic_store_n(&tc->hazard_chunk, NULL, __ATOMIC_RELEASE);
    }
}

int32_t sph_mem_validate_ptr(void* ptr) {
    if (!ptr) return 0;
    if (((uintptr_t)ptr & 0x7) != 0 || (uintptr_t)ptr < 4096) return 0;

    sph_slab_chunk* slab_chunk = NULL;
    sph_slab_thread_cache* pin_tc = NULL;
    if (sph_chunk_dir_pin_slab_ptr(ptr, &slab_chunk, &pin_tc)) {
        sph_slab_block* blk = ((sph_slab_block*)ptr) - 1;
        uint32_t magic = __atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE);
        int ok = 0;
        if (magic == SPH_SLAB_MAGIC) {
            uint32_t cookie = __atomic_load_n(&blk->cookie, __ATOMIC_RELAXED);
            ok = (cookie == sph_compute_block_cookie(blk, SPH_SLAB_MAGIC) &&
                  __atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE) == SPH_SLAB_MAGIC) ? 1 : 0;
        }
        sph_chunk_dir_unpin(pin_tc, slab_chunk);
        return ok;
    }

    if (!sph_alloc_registry_contains(ptr)) return 0;
    sph_slab_block* blk = ((sph_slab_block*)ptr) - 1;
    uint32_t magic = __atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE);
    if (magic == SPH_SLAB_MAGIC) {
        uint32_t cookie = __atomic_load_n(&blk->cookie, __ATOMIC_RELAXED);
        return (cookie == sph_compute_block_cookie(blk, SPH_SLAB_MAGIC) &&
                __atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE) == SPH_SLAB_MAGIC) ? 1 : 0;
    }
    sph_large_block* lhdr = ((sph_large_block*)ptr) - 1;
    if (magic == SPH_LARGE_MAGIC) {
        uint32_t cookie = __atomic_load_n(&lhdr->cookie, __ATOMIC_RELAXED);
        return (cookie == sph_compute_block_cookie(lhdr, SPH_LARGE_MAGIC) &&
                __atomic_load_n(&lhdr->magic, __ATOMIC_ACQUIRE) == SPH_LARGE_MAGIC) ? 1 : 0;
    }
    return 0;
}

static sph_exception_state g_fallback_exc_state = {NULL, NULL};

sph_exception_state* sph_current_exception_state(void) {
    sph_slab_thread_cache* tc = sph_slab_get_or_init_cache();
    if (tc) {
        return &tc->exc_state;
    }
    return &g_fallback_exc_state;
}

void sph_swap_exception_state(sph_exception_state* target, sph_exception_state* saved) {
    sph_exception_state* cur = sph_current_exception_state();
    if (saved) {
        *saved = *cur;
    }
    if (target) {
        *cur = *target;
    }
}

static inline void remove_from_freed_history(sph_slab_thread_cache* tc, void* ptr) {
    if (!tc || !ptr) return;
    size_t idx = hash_freed_ptr(ptr);
    if (tc->freed_history[idx] == ptr) {
        tc->freed_history[idx] = NULL;
    }
}

static inline void record_alloc_stats_tc(sph_slab_thread_cache* tc, void* ptr, int64_t size, int tier) {
    sph_prof_note_alloc_frame(size);
    sph_global_add_live_bytes(size);
    if (tc) {
        remove_from_freed_history(tc, ptr);
        int64_t cur = __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED) + size;
        __atomic_store_n(&tc->local_alloc_count,
                         __atomic_load_n(&tc->local_alloc_count, __ATOMIC_RELAXED) + 1,
                         __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_current_bytes, cur, __ATOMIC_RELAXED);
        __atomic_store_n(&tc->local_total_alloc_bytes,
                         __atomic_load_n(&tc->local_total_alloc_bytes, __ATOMIC_RELAXED) + size,
                         __ATOMIC_RELAXED);
        int64_t lp = __atomic_load_n(&tc->local_peak_bytes, __ATOMIC_RELAXED);
        if (cur > lp) {
            __atomic_store_n(&tc->local_peak_bytes, cur, __ATOMIC_RELAXED);
        }
        if (tier >= 0 && tier < SPH_SLAB_NUM_TIERS) {
            __atomic_store_n(&tc->local_tier_hits[tier],
                             __atomic_load_n(&tc->local_tier_hits[tier], __ATOMIC_RELAXED) + 1,
                             __ATOMIC_RELAXED);
        } else {
            __atomic_store_n(&tc->local_large_hits,
                             __atomic_load_n(&tc->local_large_hits, __ATOMIC_RELAXED) + 1,
                             __ATOMIC_RELAXED);
        }
        return;
    }
    __atomic_fetch_add(&g_global_total_alloc_bytes, size, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_fallback_alloc_count, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_fallback_current_bytes, size, __ATOMIC_RELAXED);
}

static void sph_slab_reclaim_empty_chunk(sph_slab_tier_cache* tcache, sph_slab_chunk* target_chunk) {
    if (!tcache || !target_chunk || target_chunk == tcache->current_chunk || tcache->chunk_count <= 1) {
        return;
    }
    sph_chunk_lock(target_chunk);
    int64_t live = target_chunk->owner_allocs - target_chunk->owner_frees - target_chunk->remote_freed_locked;
    if (live != 0) {
        sph_chunk_unlock(target_chunk);
        return;
    }

    // Drain any remaining remote_free blocks cleanly before detaching
    __atomic_store_n(&target_chunk->remote_free, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&target_chunk->owner, NULL, __ATOMIC_RELEASE);
    sph_chunk_unlock(target_chunk);

    sph_tc_owned_page_remove(sph_slab_get_tls(), target_chunk);

    // Unlink all blocks belonging to target_chunk from tcache->free_pool
    sph_slab_block** pp = &tcache->free_pool;
    while (*pp) {
        sph_slab_block* cur = *pp;
        if (cur->chunk == target_chunk) {
            *pp = cur->next;
        } else {
            pp = &cur->next;
        }
    }

    // Unlink target_chunk from chunk_head list
    sph_slab_chunk** cp = &tcache->chunk_head;
    while (*cp) {
        if (*cp == target_chunk) {
            *cp = target_chunk->next;
            break;
        }
        cp = &(*cp)->next;
    }
    if (tcache->chunk_count > 0) {
        tcache->chunk_count--;
    }
    sph_chunk_dir_retire_and_free(target_chunk);
}

void sph_slab_trim_thread_cache(void) {
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (!tc) return;
    for (int t = 0; t < SPH_SLAB_NUM_TIERS; ++t) {
        sph_slab_tier_cache* tcache = &tc->tiers[t];
        sph_slab_chunk* c = tcache->chunk_head;
        while (c) {
            sph_slab_chunk* next = c->next;
            if (tcache->chunk_count > 1) {
                int64_t remote = __atomic_load_n(&c->remote_freed_count, __ATOMIC_ACQUIRE);
                if (c->owner_allocs - c->owner_frees - remote == 0) {
                    if (c == tcache->current_chunk) {
                        sph_slab_chunk* fallback = (tcache->chunk_head != c) ? tcache->chunk_head : c->next;
                        if (fallback) {
                            tcache->current_chunk = fallback;
                            tcache->bump = NULL;
                            tcache->limit = NULL;
                        }
                    }
                    sph_slab_reclaim_empty_chunk(tcache, c);
                }
            }
            c = next;
        }
    }
}

static void* sph_alloc_raw(int64_t size, int track_stats, int* out_needs_registry) {
    if (out_needs_registry) *out_needs_registry = 1;
    if (size < 0) {
        sph_panic("sph_alloc: negative allocation size");
    }
    if (size == 0) size = 1;
    uint64_t max_single_alloc = (uint64_t)(SIZE_MAX - sizeof(sph_large_block));
#if defined(UINTPTR_MAX) && defined(UINT64_MAX) && (UINTPTR_MAX == UINT64_MAX)
    if (max_single_alloc > (UINT64_C(1) << 38)) {
        max_single_alloc = (UINT64_C(1) << 38);
    }
#endif
    if ((uint64_t)size > max_single_alloc) {
        sph_panic("sph_alloc: allocation size overflow");
    }

    sph_slab_thread_cache* tc = sph_slab_get_or_init_cache();
    int64_t mem_lim = track_stats ? sph_effective_memory_limit() : 0;
    if (__builtin_expect(mem_lim > 0, 0)) {
        if (size > mem_lim) {
            sph_panic("Out of memory: runtime memory_limit exceeded");
        }
        int64_t glive = __atomic_load_n(&g_global_live_bytes, __ATOMIC_RELAXED);
        int64_t aux_live = __atomic_load_n(&g_sized_aux_live_bytes, __ATOMIC_RELAXED);
        int64_t used = (glive > 0 ? glive : 0) + (aux_live > 0 ? aux_live : 0);
        if (used > 0 && size > mem_lim - used) {
            sph_panic("Out of memory: runtime memory_limit exceeded");
        }
        if (tc) {
            int64_t lcur = __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED);
            if (lcur > 0 && size > mem_lim - lcur) {
                sph_panic("Out of memory: runtime memory_limit exceeded");
            }
        }
    }

    const uint32_t tier_flags = track_stats ? 0U : SPH_SLAB_UNTRACKED_FLAG;
    int tier = sph_slab_tier_for_size(size);
    if (tier >= 0) {
        uint32_t payload_cap = SPH_SLAB_TIER_SIZES[tier];
        size_t block_stride = sizeof(sph_slab_block) + payload_cap;

        if (tc) {
            sph_slab_tier_cache* tcache = &tc->tiers[tier];

            if (tcache->free_pool) {
                sph_slab_block* blk = tcache->free_pool;
                tcache->free_pool = blk->next;
                if (blk->chunk) {
                    blk->chunk->owner_allocs++;
                    if (out_needs_registry) *out_needs_registry = 0;
                }
                blk->magic = SPH_SLAB_MAGIC;
                blk->size = (uint32_t)size;
                blk->tier = (uint32_t)tier | tier_flags;
                blk->cookie = sph_compute_block_cookie(blk, SPH_SLAB_MAGIC);
                void* res = (void*)(blk + 1);
                if (track_stats) record_alloc_stats_tc(tc, res, size, tier);
                else remove_from_freed_history(tc, res);
                return res;
            }

            // Reclaim remotely freed blocks across this tier's chunks before allocating new memory
            sph_slab_chunk* rc = tcache->chunk_head;
            while (rc) {
                if (__atomic_load_n(&rc->remote_free, __ATOMIC_ACQUIRE) != NULL) {
                    sph_chunk_lock(rc);
                    sph_slab_block* batch = __atomic_load_n(&rc->remote_free, __ATOMIC_RELAXED);
                    __atomic_store_n(&rc->remote_free, NULL, __ATOMIC_RELEASE);
                    int64_t drained = rc->remote_freed_locked;
                    rc->remote_freed_locked = 0;
                    __atomic_store_n(&rc->remote_freed_count, 0, __ATOMIC_RELEASE);
                    sph_chunk_unlock(rc);
                    rc->owner_frees += drained;
                    if (batch) {
                        sph_slab_block* tail = batch;
                        while (tail->next) {
                            tail = tail->next;
                        }
                        tail->next = tcache->free_pool;
                        tcache->free_pool = batch->next;
                        rc->owner_allocs++;
                        batch->magic = SPH_SLAB_MAGIC;
                        batch->size = (uint32_t)size;
                        batch->tier = (uint32_t)tier | tier_flags;
                        batch->cookie = sph_compute_block_cookie(batch, SPH_SLAB_MAGIC);
                        if (out_needs_registry) *out_needs_registry = 0;
                        void* res = (void*)(batch + 1);
                        if (track_stats) record_alloc_stats_tc(tc, res, size, tier);
                        else remove_from_freed_history(tc, res);
                        return res;
                    }
                }
                rc = rc->next;
            }

            if (tcache->bump && (tcache->bump + block_stride <= tcache->limit)) {
                sph_slab_block* blk = (sph_slab_block*)tcache->bump;
                tcache->bump += block_stride;
                blk->chunk = tcache->current_chunk;
                if (blk->chunk) {
                    blk->chunk->owner_allocs++;
                    if (out_needs_registry) *out_needs_registry = 0;
                }
                blk->magic = SPH_SLAB_MAGIC;
                blk->size = (uint32_t)size;
                blk->tier = (uint32_t)tier | tier_flags;
                blk->cookie = sph_compute_block_cookie(blk, SPH_SLAB_MAGIC);
                void* res = (void*)(blk + 1);
                if (track_stats) record_alloc_stats_tc(tc, res, size, tier);
                else remove_from_freed_history(tc, res);
                return res;
            }

            int charge_chunk = (track_stats && tcache->chunk_count >= 1) ? 1 : 0;
            if (charge_chunk) {
                sph_committed_reserve((int64_t)sizeof(sph_slab_chunk));
            }
            sph_slab_chunk* new_chunk = (sph_slab_chunk*)malloc(sizeof(sph_slab_chunk));
            if (!new_chunk && charge_chunk) {
                sph_committed_release((int64_t)sizeof(sph_slab_chunk));
            }
            if (new_chunk) {
                new_chunk->next = tcache->chunk_head;
                new_chunk->remote_free = NULL;
                new_chunk->owner_allocs = 1;
                new_chunk->owner_frees = 0;
                new_chunk->remote_freed_count = 0;
                new_chunk->remote_freed_locked = 0;
                new_chunk->orphan_live = 0;
                new_chunk->remote_lock = 0;
                new_chunk->tier = (uint32_t)tier;
                new_chunk->committed_charged = (uint32_t)charge_chunk;
                new_chunk->_pad_align32 = 0;
                __atomic_store_n(&new_chunk->owner, tc, __ATOMIC_RELEASE);

                sph_chunk_dir_add(new_chunk, block_stride);
                sph_tc_owned_page_add(tc, new_chunk, block_stride);

                tcache->chunk_head = new_chunk;
                tcache->current_chunk = new_chunk;
                tcache->chunk_count++;
                tcache->bump = new_chunk->memory + block_stride;
                tcache->limit = new_chunk->memory + sizeof(new_chunk->memory);

                sph_slab_block* blk = (sph_slab_block*)new_chunk->memory;
                blk->chunk = new_chunk;
                blk->magic = SPH_SLAB_MAGIC;
                blk->size = (uint32_t)size;
                blk->tier = (uint32_t)tier | tier_flags;
                blk->cookie = sph_compute_block_cookie(blk, SPH_SLAB_MAGIC);
                if (out_needs_registry) *out_needs_registry = 0;
                void* res = (void*)(blk + 1);
                if (track_stats) record_alloc_stats_tc(tc, res, size, tier);
                else remove_from_freed_history(tc, res);
                return res;
            }
        }

        // Fallback single-block allocation
        sph_slab_block* blk = (sph_slab_block*)malloc(block_stride);
        if (!blk) sph_panic("sph_alloc: out of memory");
        blk->chunk = NULL;
        blk->next = NULL;
        blk->magic = SPH_SLAB_MAGIC;
        blk->size = (uint32_t)size;
        blk->tier = (uint32_t)tier | tier_flags;
        blk->cookie = sph_compute_block_cookie(blk, SPH_SLAB_MAGIC);
        void* res = (void*)(blk + 1);
        if (track_stats) record_alloc_stats_tc(tc, res, size, tier);
        else remove_from_freed_history(tc, res);
        return res;
    }

    size_t total = 0;
    if (!sph_checked_add_size(sizeof(sph_large_block), (size_t)size, &total)) {
        sph_panic("sph_alloc: large allocation size overflow");
    }
    if (track_stats) {
        sph_committed_reserve(size);
    }
    sph_large_block* lhdr = (sph_large_block*)malloc(total);
    if (!lhdr) {
        if (track_stats) sph_committed_release(size);
        sph_panic("sph_alloc: out of memory");
    }
    lhdr->magic = SPH_LARGE_MAGIC;
    lhdr->cookie = sph_compute_block_cookie(lhdr, SPH_LARGE_MAGIC);
    lhdr->size = (uint64_t)size;
    lhdr->flags = track_stats ? 0ULL : SPH_LARGE_UNTRACKED_FLAG;
    lhdr->_pad = 0;
    void* res = (void*)(lhdr + 1);
    if (track_stats) record_alloc_stats_tc(tc, res, size, -1);
    else remove_from_freed_history(tc, res);
    return res;
}

static void* sph_alloc_impl(int64_t size, int track_stats) {
    int needs_registry = 1;
    void* res = sph_alloc_raw(size, track_stats, &needs_registry);
    if (res && needs_registry) {
        sph_alloc_registry_add(res);
    }
    return res;
}

void* sph_alloc(int64_t size) {
    return sph_alloc_impl(size, 1);
}

void* sph_alloc_aligned(int64_t size, int64_t align) {
    if (size < 0) {
        sph_panic("sph_alloc_aligned: negative allocation size");
    }
    if (align <= 0 || (((uint64_t)align & ((uint64_t)align - 1)) != 0)) {
        sph_panic("sph_alloc_aligned: alignment must be a positive power of 2");
    }
    if (size == 0) size = 1;
    if (align <= 16) {
        return sph_alloc(size);
    }

    uint64_t max_single_alloc = (uint64_t)(SIZE_MAX - sizeof(sph_large_block));
#if defined(UINTPTR_MAX) && defined(UINT64_MAX) && (UINTPTR_MAX == UINT64_MAX)
    if (max_single_alloc > (UINT64_C(1) << 38)) {
        max_single_alloc = (UINT64_C(1) << 38);
    }
#endif
    if ((uint64_t)size > max_single_alloc || (uint64_t)align > max_single_alloc) {
        sph_panic("sph_alloc_aligned: allocation size overflow");
    }

    size_t hdr_plus_pad = 0;
    size_t total = 0;
    if (!sph_checked_add_size(sizeof(sph_large_block), (size_t)(align - 1), &hdr_plus_pad) ||
        !sph_checked_add_size(hdr_plus_pad, (size_t)size, &total)) {
        sph_panic("sph_alloc_aligned: size overflow");
    }
    sph_committed_reserve(size);
    void* raw_base = malloc(total);
    if (!raw_base) {
        sph_committed_release(size);
        sph_panic("sph_alloc_aligned: out of memory");
    }

    uintptr_t start_addr = (uintptr_t)raw_base + sizeof(sph_large_block);
    uintptr_t align_mask = (uintptr_t)align - 1;
    uintptr_t aligned_addr = (start_addr + align_mask) & ~align_mask;
    sph_large_block* lhdr = ((sph_large_block*)aligned_addr) - 1;
    lhdr->magic = SPH_LARGE_MAGIC;
    lhdr->cookie = sph_compute_block_cookie(lhdr, SPH_LARGE_MAGIC);
    lhdr->size = (uint64_t)size;
    lhdr->flags = 0ULL;
    lhdr->_pad = (uint64_t)((uintptr_t)lhdr - (uintptr_t)raw_base);

    void* res = (void*)aligned_addr;
    sph_alloc_registry_add(res);
    sph_slab_thread_cache* tc = sph_slab_get_or_init_cache();
    record_alloc_stats_tc(tc, res, size, -1);
    return res;
}

void* sph_slab_alloc_untracked(int64_t size) {
    return sph_alloc_impl(size, 0);
}

void* sph_alloc_profiled(int64_t size, const char* site) {
    void* ptr = sph_alloc(size);
    sph_mem_record_site(site, size > 0 ? size : 1);
    return ptr;
}

void sph_free(void* ptr) {
    if (!ptr) return;

    // Pointer provenance & alignment validation: managed blocks are at least 8-byte aligned
    if (((uintptr_t)ptr & 0x7) != 0 || (uintptr_t)ptr < 4096) {
        return;
    }

    sph_slab_chunk* dir_chunk = NULL;
    sph_slab_thread_cache* pin_tc = NULL;
    sph_slab_thread_cache* cur_tc = sph_slab_get_tls();
    int in_chunk_dir = 0;
    if (cur_tc) {
        uintptr_t addr = (uintptr_t)ptr;
        uintptr_t pg = addr >> 16;
        const sph_owned_page_slot* os = &cur_tc->owned_pages[pg & SPH_OWNED_PAGE_MASK];
        if (os->chunk && os->page_tag == pg && addr >= os->min_p && addr < os->mem_end &&
            sph_is_aligned_slab_offset(addr, os->min_p, os->stride, os->stride_is_pow2)) {
            dir_chunk = os->chunk;
            in_chunk_dir = 1;
        }
    }
    if (!in_chunk_dir) {
        in_chunk_dir = sph_chunk_dir_pin_slab_ptr(ptr, &dir_chunk, &pin_tc);
    }

    if (!in_chunk_dir) {
        // Fallback / large / aligned provenance check BEFORE consulting per-thread freed_history
        if (!sph_alloc_registry_contains(ptr)) {
            if (is_in_freed_history(ptr)) {
                return;
            }
            sph_panic("sph_free: corrupted allocation header or invalid pointer provenance");
        }
    }
    if (cur_tc) {
        remove_from_freed_history(cur_tc, ptr);
    }

    sph_slab_block* blk = ((sph_slab_block*)ptr) - 1;
    uint32_t magic = __atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE);
    if (magic == SPH_SLAB_MAGIC) {
        uint32_t cookie_snap = __atomic_load_n(&blk->cookie, __ATOMIC_RELAXED);
        if (cookie_snap != sph_compute_block_cookie(blk, SPH_SLAB_MAGIC)) {
            if (__atomic_load_n(&blk->magic, __ATOMIC_ACQUIRE) == SPH_SLAB_FREED_MAGIC) {
                sph_chunk_dir_unpin(pin_tc, dir_chunk);
                return;
            }
            sph_chunk_dir_unpin(pin_tc, dir_chunk);
            sph_panic("sph_free: corrupted slab block cookie");
        }
        uint32_t expected_magic = SPH_SLAB_MAGIC;
        if (!__atomic_compare_exchange_n(&blk->magic, &expected_magic, SPH_SLAB_FREED_MAGIC, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            sph_chunk_dir_unpin(pin_tc, dir_chunk);
            return;
        }
        __atomic_store_n(&blk->cookie, 0, __ATOMIC_RELEASE);

        int untracked = (blk->tier & SPH_SLAB_UNTRACKED_FLAG) != 0;
        uint32_t t = blk->tier & ~SPH_SLAB_UNTRACKED_FLAG;
        if (t >= SPH_SLAB_NUM_TIERS) t = 0;
        int64_t freed_sz = (int64_t)blk->size;

        sph_slab_thread_cache* tc = cur_tc;
        if (tc) {
            tc->freed_history[hash_freed_ptr(ptr)] = ptr;
        }
        if (!in_chunk_dir) {
            sph_alloc_registry_remove(ptr);
        }
        if (!untracked) {
            sph_global_sub_live_bytes(freed_sz);
            if (tc) {
                __atomic_store_n(&tc->local_free_count,
                                 __atomic_load_n(&tc->local_free_count, __ATOMIC_RELAXED) + 1,
                                 __ATOMIC_RELAXED);
                __atomic_store_n(&tc->local_current_bytes,
                                 __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED) - freed_sz,
                                 __ATOMIC_RELAXED);
                __atomic_store_n(&tc->local_total_freed_bytes,
                                 __atomic_load_n(&tc->local_total_freed_bytes, __ATOMIC_RELAXED) + freed_sz,
                                 __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&g_global_total_freed_bytes, freed_sz, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_fallback_free_count, 1, __ATOMIC_RELAXED);
                __atomic_fetch_sub(&g_fallback_current_bytes, freed_sz, __ATOMIC_RELAXED);
            }
        }

        sph_slab_chunk* chunk = blk->chunk;
        if (!chunk) {
            sph_chunk_dir_unpin(pin_tc, dir_chunk);
            free(blk);
            return;
        }

        if (tc && __atomic_load_n(&chunk->owner, __ATOMIC_ACQUIRE) == tc) {
            sph_slab_tier_cache* tcache = &tc->tiers[t];
            blk->next = tcache->free_pool;
            tcache->free_pool = blk;
            chunk->owner_frees++;
            int reclaim = 0;
            if (chunk != tcache->current_chunk && tcache->chunk_count > 1) {
                int64_t remote = __atomic_load_n(&chunk->remote_freed_count, __ATOMIC_ACQUIRE);
                if (chunk->owner_allocs - chunk->owner_frees - remote == 0) {
                    reclaim = 1;
                }
            }
            sph_chunk_dir_unpin(pin_tc, dir_chunk);
            if (reclaim) {
                sph_slab_reclaim_empty_chunk(tcache, chunk);
            }
            return;
        }

        // Cross-thread or post-owner-exit free protected by chunk remote_lock
        sph_chunk_lock(chunk);
        int free_orphan = 0;
        if (__atomic_load_n(&chunk->owner, __ATOMIC_ACQUIRE) != NULL) {
            blk->next = __atomic_load_n(&chunk->remote_free, __ATOMIC_RELAXED);
            __atomic_store_n(&chunk->remote_free, blk, __ATOMIC_RELEASE);
            chunk->remote_freed_locked++;
            __atomic_store_n(&chunk->remote_freed_count, chunk->remote_freed_locked, __ATOMIC_RELEASE);
        } else {
            chunk->orphan_live--;
            free_orphan = (chunk->orphan_live <= 0);
        }
        sph_chunk_unlock(chunk);
        sph_chunk_dir_unpin(pin_tc, dir_chunk);
        if (free_orphan) {
            sph_chunk_dir_retire_and_free(chunk);
        }
        return;
    }
    if (magic == SPH_SLAB_FREED_MAGIC) {
        sph_chunk_dir_unpin(pin_tc, dir_chunk);
        add_to_freed_history(ptr);
        return;
    }
    if (in_chunk_dir) {
        sph_chunk_dir_unpin(pin_tc, dir_chunk);
        if (is_in_freed_history(ptr)) {
            return;
        }
        sph_panic("sph_free: corrupted allocation header or invalid pointer provenance");
    }

    sph_large_block* lhdr = ((sph_large_block*)ptr) - 1;
    if (magic == SPH_LARGE_MAGIC) {
        uint32_t cookie_snap = __atomic_load_n(&lhdr->cookie, __ATOMIC_RELAXED);
        if (cookie_snap != sph_compute_block_cookie(lhdr, SPH_LARGE_MAGIC)) {
            if (__atomic_load_n(&lhdr->magic, __ATOMIC_ACQUIRE) == SPH_LARGE_FREED_MAGIC) {
                return;
            }
            sph_panic("sph_free: corrupted large block cookie");
        }
        uint32_t expected_magic = SPH_LARGE_MAGIC;
        if (!__atomic_compare_exchange_n(&lhdr->magic, &expected_magic, SPH_LARGE_FREED_MAGIC, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
        __atomic_store_n(&lhdr->cookie, 0, __ATOMIC_RELEASE);

        int untracked = (lhdr->flags & SPH_LARGE_UNTRACKED_FLAG) != 0;
        int64_t freed_sz = (int64_t)lhdr->size;
        add_to_freed_history(ptr);
        sph_alloc_registry_remove(ptr);
        sph_slab_thread_cache* tc = cur_tc;
        if (!untracked) {
            sph_committed_release(freed_sz);
            sph_global_sub_live_bytes(freed_sz);
            if (tc) {
                __atomic_store_n(&tc->local_free_count,
                                 __atomic_load_n(&tc->local_free_count, __ATOMIC_RELAXED) + 1,
                                 __ATOMIC_RELAXED);
                __atomic_store_n(&tc->local_current_bytes,
                                 __atomic_load_n(&tc->local_current_bytes, __ATOMIC_RELAXED) - freed_sz,
                                 __ATOMIC_RELAXED);
                __atomic_store_n(&tc->local_total_freed_bytes,
                                 __atomic_load_n(&tc->local_total_freed_bytes, __ATOMIC_RELAXED) + freed_sz,
                                 __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&g_global_total_freed_bytes, freed_sz, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g_fallback_free_count, 1, __ATOMIC_RELAXED);
                __atomic_fetch_sub(&g_fallback_current_bytes, freed_sz, __ATOMIC_RELAXED);
            }
        }
        void* raw_free_base = (void*)((uintptr_t)lhdr - (uintptr_t)lhdr->_pad);
        sph_quarantine_push(raw_free_base, untracked ? 0 : freed_sz);
        return;
    }
    if (magic == SPH_LARGE_FREED_MAGIC) {
        add_to_freed_history(ptr);
        return;
    }

    sph_panic("sph_free: corrupted allocation header or invalid pointer provenance");
}

static inline void sph_str_cache_invalidate_ptr(const void* ptr);

void sph_ffi_free(void* ptr) {
    if (ptr) {
        sph_str_cache_invalidate_ptr(ptr);
        sph_aux_account_free();
        free(ptr);
    }
}

void* sph_rc_alloc(int64_t size) {
    if (size < 0) sph_panic("sph_rc_alloc: negative size");
    if (size == 0) size = 1;
    size_t total_size = 0;
    if (!sph_checked_add_size(sizeof(sph_rc_header), (size_t)size, &total_size) ||
        total_size > (size_t)INT64_MAX) {
        sph_panic("sph_rc_alloc: size overflow");
    }
    sph_rc_header* header = (sph_rc_header*)sph_alloc((int64_t)total_size);
    if (!header) return NULL;
    header->ref_count = 1;
    header->weak_count = 0;
    return (void*)(header + 1);
}

void sph_rc_retain(void* ptr) {
    if (!ptr) return;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    if (header->ref_count <= 0) sph_panic("sph_rc_retain: use-after-free");
    if (header->ref_count == INT64_MAX) sph_panic("sph_rc_retain: ref_count overflow");
    header->ref_count++;
}

void sph_rc_release(void* ptr) {
    if (!ptr) return;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    if (header->ref_count <= 0) sph_panic("sph_rc_release: ref_count underflow");
    header->ref_count--;
    if (header->ref_count <= 0 && header->weak_count <= 0) {
        sph_free(header);
    }
}

int64_t sph_rc_count(void* ptr) {
    if (!ptr) return 0;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    return header->ref_count;
}

void* sph_rc_downgrade(void* ptr) {
    if (!ptr) return NULL;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    if (header->ref_count <= 0) return NULL;
    if (header->weak_count == INT64_MAX) sph_panic("sph_rc_downgrade: weak_count overflow");
    header->weak_count++;
    return ptr;
}

void* sph_rc_upgrade(void* ptr) {
    if (!ptr) return NULL;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    if (header->ref_count <= 0) return NULL;
    if (header->ref_count == INT64_MAX) sph_panic("sph_rc_upgrade: ref_count overflow");
    header->ref_count++;
    return ptr;
}

void sph_rc_weak_release(void* ptr) {
    if (!ptr) return;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    if (header->weak_count <= 0) sph_panic("sph_rc_weak_release: weak_count underflow");
    header->weak_count--;
    if (header->weak_count <= 0 && header->ref_count <= 0) {
        sph_free(header);
    }
}

int64_t sph_rc_weak_count(void* ptr) {
    if (!ptr) return 0;
    sph_rc_header* header = ((sph_rc_header*)ptr) - 1;
    return header->weak_count;
}

void* sph_arc_alloc(int64_t size) {
    if (size < 0) sph_panic("sph_arc_alloc: negative size");
    if (size == 0) size = 1;
    size_t total_size = 0;
    if (!sph_checked_add_size(sizeof(sph_arc_header), (size_t)size, &total_size) ||
        total_size > (size_t)INT64_MAX) {
        sph_panic("sph_arc_alloc: size overflow");
    }
    sph_arc_header* header = (sph_arc_header*)sph_alloc((int64_t)total_size);
    if (!header) return NULL;
    __atomic_store_n(&header->ref_count, 1, __ATOMIC_RELAXED);
    // Implicit weak count = 1 held collectively on behalf of all strong refs
    __atomic_store_n(&header->weak_count, 1, __ATOMIC_RELEASE);
    return (void*)(header + 1);
}

void sph_arc_retain(void* ptr) {
    if (!ptr) return;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    int64_t cur = __atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE);
    while (cur > 0) {
        if (cur == INT64_MAX) sph_panic("sph_arc_retain: ref_count overflow");
        if (__atomic_compare_exchange_n(&header->ref_count, &cur, cur + 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
    }
    sph_panic("sph_arc_retain: use-after-free");
}

void sph_arc_release(void* ptr) {
    if (!ptr) return;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    int64_t prev = __atomic_fetch_sub(&header->ref_count, 1, __ATOMIC_ACQ_REL);
    if (prev <= 0) sph_panic("sph_arc_release: ref_count underflow");
    if (prev == 1) {
        if (__atomic_fetch_sub(&header->weak_count, 1, __ATOMIC_ACQ_REL) == 1) {
            sph_free(header);
        }
    }
}

int64_t sph_arc_count(void* ptr) {
    if (!ptr) return 0;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    return __atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE);
}

void* sph_arc_downgrade(void* ptr) {
    if (!ptr) return NULL;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    if (__atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE) <= 0) return NULL;
    int64_t cur_w = __atomic_load_n(&header->weak_count, __ATOMIC_ACQUIRE);
    while (1) {
        if (cur_w <= 0) return NULL;
        if (cur_w == INT64_MAX) sph_panic("sph_arc_downgrade: weak_count overflow");
        if (__atomic_compare_exchange_n(&header->weak_count, &cur_w, cur_w + 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    if (__atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE) <= 0) {
        sph_arc_weak_release(ptr);
        return NULL;
    }
    return ptr;
}

void* sph_arc_upgrade(void* ptr) {
    if (!ptr) return NULL;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    int64_t cur = __atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE);
    while (cur > 0) {
        if (cur == INT64_MAX) sph_panic("sph_arc_upgrade: ref_count overflow");
        if (__atomic_compare_exchange_n(&header->ref_count, &cur, cur + 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return ptr;
        }
    }
    return NULL;
}

void sph_arc_weak_release(void* ptr) {
    if (!ptr) return;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    int64_t prev = __atomic_fetch_sub(&header->weak_count, 1, __ATOMIC_ACQ_REL);
    if (prev <= 0) sph_panic("sph_arc_weak_release: weak_count underflow");
    if (prev == 1) {
        sph_free(header);
    }
}

int64_t sph_arc_weak_count(void* ptr) {
    if (!ptr) return 0;
    sph_arc_header* header = ((sph_arc_header*)ptr) - 1;
    int64_t r = __atomic_load_n(&header->ref_count, __ATOMIC_ACQUIRE);
    int64_t w = __atomic_load_n(&header->weak_count, __ATOMIC_ACQUIRE);
    return (r > 0 && w > 0) ? (w - 1) : w;
}

void* sph_arena_create(int64_t default_chunk_size) {
    if (default_chunk_size <= 0) default_chunk_size = sph_get_arena_default_capacity();
    if (default_chunk_size <= 0) default_chunk_size = 65536;
    size_t chunk_bytes = 0;
    if (!sph_checked_add_size(sizeof(sph_arena_chunk), (size_t)default_chunk_size, &chunk_bytes)) {
        sph_panic("sph_arena_create: size overflow");
    }
    sph_committed_reserve((int64_t)chunk_bytes);
    sph_arena* arena = (sph_arena*)malloc(sizeof(sph_arena));
    if (!arena) {
        sph_committed_release((int64_t)chunk_bytes);
        return NULL;
    }
    sph_aux_account_alloc((int64_t)sizeof(sph_arena));

    sph_arena_chunk* chunk = (sph_arena_chunk*)malloc(chunk_bytes);
    if (!chunk) {
        sph_committed_release((int64_t)chunk_bytes);
        free(arena);
        sph_aux_account_free();
        return NULL;
    }
    sph_aux_account_alloc((int64_t)chunk_bytes);
    chunk->next = NULL;
    chunk->capacity = default_chunk_size;
    chunk->offset = 0;
    chunk->_pad_align = 0;

    arena->first = chunk;
    arena->current = chunk;
    arena->default_chunk_size = default_chunk_size;
    return (void*)arena;
}

void* sph_arena_alloc(void* arena_ptr, int64_t size, int64_t align) {
    if (!arena_ptr) return NULL;
    if (size < 0) sph_panic("sph_arena_alloc: negative size");
    if (size == 0) size = 1;
    if (align <= 0) align = 8;
    // Ensure power-of-2 alignment
    if (((uint64_t)align & ((uint64_t)align - 1)) != 0) {
        sph_panic("sph_arena_alloc: alignment must be a power of 2");
    }

    sph_arena* arena = (sph_arena*)arena_ptr;
    sph_arena_chunk* chunk = arena->current;

    unsigned char* data = (unsigned char*)(chunk + 1);
    uintptr_t current_addr = (uintptr_t)(data + chunk->offset);
    uintptr_t align_mask = (uintptr_t)align - 1;
    if (current_addr <= UINTPTR_MAX - align_mask) {
        uintptr_t aligned_addr = (current_addr + align_mask) & ~align_mask;
        int64_t padding = (int64_t)(aligned_addr - current_addr);
        if (padding <= chunk->capacity - chunk->offset &&
            size <= chunk->capacity - chunk->offset - padding) {
            chunk->offset += padding + size;
            return (void*)aligned_addr;
        }
    }

    if (size > INT64_MAX - align) {
        sph_panic("sph_arena_alloc: size overflow");
    }
    int64_t next_capacity = arena->default_chunk_size;
    if (size + align > next_capacity) {
        next_capacity = size + align;
    }

    if (chunk->next != NULL && chunk->next->capacity >= next_capacity) {
        chunk = chunk->next;
        chunk->offset = 0;
    } else {
        size_t chunk_bytes = 0;
        if (!sph_checked_add_size(sizeof(sph_arena_chunk), (size_t)next_capacity, &chunk_bytes)) {
            sph_panic("sph_arena_alloc: chunk size overflow");
        }
        sph_committed_reserve((int64_t)chunk_bytes);
        sph_arena_chunk* new_chunk = (sph_arena_chunk*)malloc(chunk_bytes);
        if (!new_chunk) {
            sph_committed_release((int64_t)chunk_bytes);
            return NULL;
        }
        sph_aux_account_alloc((int64_t)chunk_bytes);
        // Preserve any reusable downstream chunks after sph_arena_reset
        new_chunk->next = chunk->next;
        new_chunk->capacity = next_capacity;
        new_chunk->offset = 0;
        new_chunk->_pad_align = 0;
        chunk->next = new_chunk;
        chunk = new_chunk;
    }

    arena->current = chunk;
    data = (unsigned char*)(chunk + 1);
    current_addr = (uintptr_t)(data + chunk->offset);
    if (current_addr > UINTPTR_MAX - align_mask) {
        sph_panic("sph_arena_alloc: alignment overflow");
    }
    uintptr_t aligned_addr = (current_addr + align_mask) & ~align_mask;
    int64_t padding = (int64_t)(aligned_addr - current_addr);
    chunk->offset += padding + size;
    return (void*)aligned_addr;
}

void sph_arena_reset(void* arena_ptr) {
    if (!arena_ptr) return;
    sph_arena* arena = (sph_arena*)arena_ptr;
    sph_arena_chunk* c = arena->first;
    while (c != NULL) {
        c->offset = 0;
        c = c->next;
    }
    arena->current = arena->first;
}

void sph_arena_destroy(void* arena_ptr) {
    if (!arena_ptr) return;
    sph_arena* arena = (sph_arena*)arena_ptr;
    sph_arena_chunk* c = arena->first;
    while (c != NULL) {
        sph_arena_chunk* next = c->next;
        int64_t chunk_bytes = (int64_t)sizeof(sph_arena_chunk) + (c->capacity > 0 ? c->capacity : 0);
        sph_committed_release(chunk_bytes);
        free(c);
        sph_aux_account_free();
        c = next;
    }
    free(arena);
    sph_aux_account_free();
}

// Native String Operations & Optimized String Buffer Cache
static inline size_t sph_str_cache_hash(const void* ptr) {
    uintptr_t v = (uintptr_t)ptr;
    return ((v >> 4) ^ (v >> 9)) & SPH_STR_CACHE_MASK;
}

static inline void sph_str_cache_put_tc(sph_slab_thread_cache* tc, char* ptr, size_t len, size_t cap) {
    if (!tc || !ptr) return;
    if (tc->str_mru.ptr && tc->str_mru.ptr != ptr) {
        size_t old_idx = sph_str_cache_hash(tc->str_mru.ptr);
        tc->str_cache[old_idx] = tc->str_mru;
    }
    tc->str_mru.ptr = ptr;
    tc->str_mru.len = len;
    tc->str_mru.cap = cap;
    size_t idx = sph_str_cache_hash(ptr);
    tc->str_cache[idx] = tc->str_mru;
}

static inline sph_str_cache_entry* sph_str_cache_get_tc(sph_slab_thread_cache* tc, const char* ptr) {
    if (!tc || !ptr) return NULL;
    if (tc->str_mru.ptr == ptr) {
        return &tc->str_mru;
    }
    size_t idx = sph_str_cache_hash(ptr);
    if (tc->str_cache[idx].ptr == ptr) {
        if (tc->str_mru.ptr && tc->str_mru.ptr != ptr) {
            size_t old_idx = sph_str_cache_hash(tc->str_mru.ptr);
            tc->str_cache[old_idx] = tc->str_mru;
        }
        tc->str_mru = tc->str_cache[idx];
        return &tc->str_mru;
    }
    return NULL;
}

static inline void sph_str_cache_remove_hash_tc(sph_slab_thread_cache* tc, uintptr_t addr, size_t idx) {
    if (!tc || !addr) return;
    if ((uintptr_t)tc->str_mru.ptr == addr) {
        tc->str_mru.ptr = NULL;
        tc->str_mru.len = 0;
        tc->str_mru.cap = 0;
    }
    if ((uintptr_t)tc->str_cache[idx].ptr == addr) {
        tc->str_cache[idx].ptr = NULL;
        tc->str_cache[idx].len = 0;
        tc->str_cache[idx].cap = 0;
    }
}

static inline void sph_str_cache_invalidate_ptr(const void* ptr) {
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (!tc || !ptr) return;
    sph_str_cache_remove_hash_tc(tc, (uintptr_t)ptr, sph_str_cache_hash(ptr));
}

int64_t sph_string_len(const char* s) {
    if (!s) return 0;
    sph_slab_thread_cache* tc = sph_slab_get_tls();
    if (tc && tc->str_mru.ptr == s && s[tc->str_mru.len] == '\0') {
        return (int64_t)tc->str_mru.len;
    }
    return (int64_t)strlen(s);
}

char* sph_string_concat(const char* a, const char* b) {
    size_t len_a = a ? strlen(a) : 0;
    size_t len_b = b ? strlen(b) : 0;
    size_t total_len = 0;
    size_t alloc_sz = 0;
    if (!sph_checked_add_size(len_a, len_b, &total_len) ||
        !sph_checked_add_size(total_len, 1, &alloc_sz)) {
        sph_panic("sph_string_concat: length overflow");
    }
    char* res = (char*)malloc(alloc_sz);
    if (!res) return NULL;
    sph_aux_account_alloc((int64_t)alloc_sz);
    if (a && len_a > 0) memcpy(res, a, len_a);
    if (b && len_b > 0) memcpy(res + len_a, b, len_b);
    res[total_len] = '\0';
    return res;
}

char* sph_string_append(char* s, const char* suffix) {
    if (!suffix) {
        if (s) return s;
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (!s) return sph_string_concat("", suffix);

    if (suffix[0] == '\0') return s;
    size_t len_suffix = (suffix[1] == '\0') ? 1 : strlen(suffix);
    sph_slab_thread_cache* tc = sph_slab_get_or_init_cache();

    // Hot path: 1-entry MRU TLS cache hit for arbitrary suffix length (skips hash lookup)
    if (tc && tc->str_mru.ptr == s) {
        size_t len_s = tc->str_mru.len;
        size_t cap_s = tc->str_mru.cap;
        if (len_s <= cap_s && s[len_s] == '\0') {
            size_t sum_len = 0;
            size_t needed = 0;
            if (!sph_checked_add_size(len_s, len_suffix, &sum_len) ||
                !sph_checked_add_size(sum_len, 1, &needed)) {
                sph_panic("sph_string_append: length overflow");
            }
            if (needed <= cap_s) {
                if (len_suffix == 1) {
                    s[len_s] = suffix[0];
                    s[len_s + 1] = '\0';
                } else {
                    memmove(s + len_s, suffix, len_suffix);
                    s[sum_len] = '\0';
                }
                tc->str_mru.len = sum_len;
                return s;
            }
            uintptr_t old_addr = (uintptr_t)s;
            uintptr_t suf_addr = (uintptr_t)suffix;
            int alias_self = (suf_addr >= old_addr && suf_addr <= old_addr + cap_s);
            size_t alias_off = alias_self ? (size_t)(suf_addr - old_addr) : 0;
            size_t old_idx = sph_str_cache_hash(s);
            size_t new_cap = 0;
            if (!sph_checked_mul_size(cap_s, 2, &new_cap) || new_cap < needed) {
                if (needed < 64) new_cap = 64;
                else if (!sph_checked_mul_size(needed, 2, &new_cap)) new_cap = needed;
            }
            int64_t delta = (new_cap > cap_s && (new_cap - cap_s) <= (size_t)INT64_MAX) ? (int64_t)(new_cap - cap_s) : 0;
            sph_aux_check_limit(delta);
            char* new_ptr = (char*)realloc(s, new_cap);
            if (!new_ptr) return s;
            sph_aux_account_alloc(delta);
            const char* src = alias_self ? (new_ptr + alias_off) : suffix;
            if (len_suffix == 1) {
                new_ptr[len_s] = src[0];
                new_ptr[len_s + 1] = '\0';
            } else {
                memmove(new_ptr + len_s, src, len_suffix);
                new_ptr[sum_len] = '\0';
            }
            if ((uintptr_t)new_ptr != old_addr) {
                sph_str_cache_remove_hash_tc(tc, old_addr, old_idx);
            }
            sph_str_cache_put_tc(tc, new_ptr, sum_len, new_cap);
            return new_ptr;
        }
    }

    sph_str_cache_entry* entry_s = sph_str_cache_get_tc(tc, s);
    if (entry_s && entry_s->len <= entry_s->cap && s[entry_s->len] == '\0') {
        size_t len_s = entry_s->len;
        size_t cap_s = entry_s->cap;
        size_t sum_len = 0;
        size_t needed = 0;
        if (!sph_checked_add_size(len_s, len_suffix, &sum_len) ||
            !sph_checked_add_size(sum_len, 1, &needed)) {
            sph_panic("sph_string_append: length overflow");
        }

        if (needed <= cap_s) {
            if (len_suffix == 1) {
                s[len_s] = suffix[0];
                s[len_s + 1] = '\0';
            } else {
                memmove(s + len_s, suffix, len_suffix);
                s[len_s + len_suffix] = '\0';
            }
            entry_s->len = sum_len;
            return s;
        } else {
            uintptr_t old_addr = (uintptr_t)s;
            uintptr_t suf_addr = (uintptr_t)suffix;
            int alias_self = (suf_addr >= old_addr && suf_addr <= old_addr + cap_s);
            size_t alias_off = alias_self ? (size_t)(suf_addr - old_addr) : 0;
            size_t old_idx = sph_str_cache_hash(s);
            size_t new_cap = 0;
            if (!sph_checked_mul_size(cap_s, 2, &new_cap) || new_cap < needed) {
                if (needed < 64) new_cap = 64;
                else if (!sph_checked_mul_size(needed, 2, &new_cap)) new_cap = needed;
            }
            int64_t delta = (new_cap > cap_s && (new_cap - cap_s) <= (size_t)INT64_MAX) ? (int64_t)(new_cap - cap_s) : 0;
            sph_aux_check_limit(delta);
            char* new_ptr = (char*)realloc(s, new_cap);
            if (!new_ptr) return s;
            sph_aux_account_alloc(delta);
            const char* src = alias_self ? (new_ptr + alias_off) : suffix;
            memmove(new_ptr + len_s, src, len_suffix);
            new_ptr[sum_len] = '\0';

            if ((uintptr_t)new_ptr != old_addr) {
                sph_str_cache_remove_hash_tc(tc, old_addr, old_idx);
            }
            sph_str_cache_put_tc(tc, new_ptr, sum_len, new_cap);
            return new_ptr;
        }
    }

    size_t len_s = strlen(s);
    size_t sum_len = 0;
    size_t needed = 0;
    if (!sph_checked_add_size(len_s, len_suffix, &sum_len) ||
        !sph_checked_add_size(sum_len, 1, &needed)) {
        sph_panic("sph_string_append: length overflow");
    }
    size_t cap = 64;
    if (needed >= 64) {
        if (!sph_checked_mul_size(needed, 2, &cap)) cap = needed;
    }
    char* new_ptr = (char*)malloc(cap);
    if (!new_ptr) return s;
    sph_aux_account_alloc((int64_t)cap);
    if (len_s > 0) memcpy(new_ptr, s, len_s);
    if (len_suffix > 0) memcpy(new_ptr + len_s, suffix, len_suffix);
    new_ptr[sum_len] = '\0';

    sph_str_cache_put_tc(tc, new_ptr, sum_len, cap);
    return new_ptr;
}

int32_t sph_string_eq(const char* a, const char* b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    return strcmp(a, b) == 0 ? 1 : 0;
}

char* sph_string_slice(const char* s, int64_t start, int64_t len) {
    if (!s || start < 0 || len < 0) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    int64_t total_len = (int64_t)strlen(s);
    if (start >= total_len) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    int64_t avail = total_len - start;
    if (len > avail) {
        len = avail;
    }
    char* res = (char*)malloc((size_t)len + 1);
    if (!res) return NULL;
    sph_aux_account_alloc(len + 1);
    memcpy(res, s + start, (size_t)len);
    res[len] = '\0';
    return res;
}

int32_t sph_string_char_at(const char* s, int64_t index) {
    if (!s || index < 0) return 0;
    return (int32_t)(unsigned char)s[index];
}

int32_t sph_string_slice_eq(const char* a, int64_t alen, const char* b, int64_t blen) {
    if (alen != blen) return 0;
    if (alen <= 0) return 1;
    if (a == b) return 1;
    if (!a || !b) return 0;
    return memcmp(a, b, (size_t)alen) == 0 ? 1 : 0;
}

char* sph_string_slice_concat(const char* a, int64_t alen, const char* b, int64_t blen) {
    size_t la = (a && alen > 0) ? (size_t)alen : 0;
    size_t lb = (b && blen > 0) ? (size_t)blen : 0;
    size_t sum = 0;
    size_t alloc_sz = 0;
    if (!sph_checked_add_size(la, lb, &sum) ||
        !sph_checked_add_size(sum, 1, &alloc_sz)) {
        sph_panic("sph_string_slice_concat: length overflow");
    }
    char* res = (char*)malloc(alloc_sz);
    if (!res) return NULL;
    sph_aux_account_alloc((int64_t)alloc_sz);
    if (la > 0) memcpy(res, a, la);
    if (lb > 0) memcpy(res + la, b, lb);
    res[sum] = '\0';
    return res;
}

char* sph_string_concat_n(int32_t count, const char** parts, const int64_t* lens) {
    if (count <= 0 || !parts) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t total = 0;
    size_t stackLens[16];
    size_t* lenBuf = (count <= 16) ? stackLens : (size_t*)malloc((size_t)count * sizeof(size_t));
    if (!lenBuf) return NULL;
    for (int32_t i = 0; i < count; ++i) {
        size_t l = 0;
        if (parts[i]) {
            if (lens && lens[i] >= 0) {
                l = (size_t)lens[i];
            } else {
                l = (size_t)sph_string_len(parts[i]);
            }
        }
        lenBuf[i] = l;
        if (!sph_checked_add_size(total, l, &total)) {
            if (lenBuf != stackLens) free(lenBuf);
            sph_panic("sph_string_concat_n: string length overflow");
        }
    }
    size_t alloc_sz = 0;
    if (!sph_checked_add_size(total, 1, &alloc_sz)) {
        if (lenBuf != stackLens) free(lenBuf);
        sph_panic("sph_string_concat_n: string length overflow");
    }
    char* res = (char*)malloc(alloc_sz);
    if (res) {
        sph_aux_account_alloc((int64_t)alloc_sz);
        size_t pos = 0;
        for (int32_t i = 0; i < count; ++i) {
            if (parts[i] && lenBuf[i] > 0) {
                memcpy(res + pos, parts[i], lenBuf[i]);
                pos += lenBuf[i];
            }
        }
        res[pos] = '\0';
    }
    if (lenBuf != stackLens) free(lenBuf);
    return res;
}

char* sph_string_append_len(char* s, int64_t slen, const char* suffix, int64_t suffix_len) {
    size_t ls = (s && slen > 0) ? (size_t)slen : 0;
    size_t lsf = (suffix && suffix_len > 0) ? (size_t)suffix_len : 0;
    if (lsf == 0) {
        if (s) return s;
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (!s) return sph_string_slice_concat("", 0, suffix, suffix_len);

    size_t sum_len = 0;
    size_t needed = 0;
    if (!sph_checked_add_size(ls, lsf, &sum_len) ||
        !sph_checked_add_size(sum_len, 1, &needed)) {
        sph_panic("sph_string_append_len: length overflow");
    }

    sph_slab_thread_cache* tc = sph_slab_get_or_init_cache();
    if (tc && tc->str_mru.ptr == s) {
        size_t len_s = tc->str_mru.len;
        size_t cap_s = tc->str_mru.cap;
        if (len_s == ls && len_s <= cap_s && s[len_s] == '\0') {
            if (needed <= cap_s) {
                if (lsf == 1) {
                    s[len_s] = suffix[0];
                    s[len_s + 1] = '\0';
                } else {
                    memmove(s + len_s, suffix, lsf);
                    s[sum_len] = '\0';
                }
                tc->str_mru.len = sum_len;
                return s;
            }
            uintptr_t old_addr = (uintptr_t)s;
            uintptr_t suf_addr = (uintptr_t)suffix;
            int alias_self = (suf_addr >= old_addr && suf_addr <= old_addr + cap_s);
            size_t alias_off = alias_self ? (size_t)(suf_addr - old_addr) : 0;
            size_t old_idx = sph_str_cache_hash(s);
            size_t new_cap = 0;
            if (!sph_checked_mul_size(cap_s, 2, &new_cap) || new_cap < needed) {
                if (!sph_checked_mul_size(needed, 2, &new_cap)) new_cap = needed;
            }
            int64_t delta = (new_cap > cap_s && (new_cap - cap_s) <= (size_t)INT64_MAX) ? (int64_t)(new_cap - cap_s) : 0;
            sph_aux_check_limit(delta);
            char* new_ptr = (char*)realloc(s, new_cap);
            if (!new_ptr) return s;
            sph_aux_account_alloc(delta);
            const char* src = alias_self ? (new_ptr + alias_off) : suffix;
            memmove(new_ptr + len_s, src, lsf);
            new_ptr[sum_len] = '\0';
            if ((uintptr_t)new_ptr != old_addr) {
                sph_str_cache_remove_hash_tc(tc, old_addr, old_idx);
            }
            sph_str_cache_put_tc(tc, new_ptr, sum_len, new_cap);
            return new_ptr;
        }
    }

    sph_str_cache_entry* entry_s = sph_str_cache_get_tc(tc, s);
    if (entry_s && entry_s->len == ls && entry_s->len <= entry_s->cap && s[entry_s->len] == '\0') {
        size_t cap_s = entry_s->cap;
        if (needed <= cap_s) {
            if (lsf == 1) {
                s[ls] = suffix[0];
                s[ls + 1] = '\0';
            } else {
                memmove(s + ls, suffix, lsf);
                s[sum_len] = '\0';
            }
            entry_s->len = sum_len;
            return s;
        }
        uintptr_t old_addr = (uintptr_t)s;
        uintptr_t suf_addr = (uintptr_t)suffix;
        int alias_self = (suf_addr >= old_addr && suf_addr <= old_addr + cap_s);
        size_t alias_off = alias_self ? (size_t)(suf_addr - old_addr) : 0;
        size_t old_idx = sph_str_cache_hash(s);
        size_t new_cap = 0;
        if (!sph_checked_mul_size(cap_s, 2, &new_cap) || new_cap < needed) {
            if (needed < 64) new_cap = 64;
            else if (!sph_checked_mul_size(needed, 2, &new_cap)) new_cap = needed;
        }
        int64_t delta = (new_cap > cap_s && (new_cap - cap_s) <= (size_t)INT64_MAX) ? (int64_t)(new_cap - cap_s) : 0;
        sph_aux_check_limit(delta);
        char* new_ptr = (char*)realloc(s, new_cap);
        if (!new_ptr) return s;
        sph_aux_account_alloc(delta);
        const char* src = alias_self ? (new_ptr + alias_off) : suffix;
        memmove(new_ptr + ls, src, lsf);
        new_ptr[sum_len] = '\0';
        if ((uintptr_t)new_ptr != old_addr) {
            sph_str_cache_remove_hash_tc(tc, old_addr, old_idx);
        }
        sph_str_cache_put_tc(tc, new_ptr, sum_len, new_cap);
        return new_ptr;
    }

    size_t cap = 64;
    if (needed >= 64) {
        if (!sph_checked_mul_size(needed, 2, &cap)) cap = needed;
    }
    char* new_ptr = (char*)malloc(cap);
    if (!new_ptr) return s;
    sph_aux_account_alloc((int64_t)cap);
    if (ls > 0) memcpy(new_ptr, s, ls);
    memcpy(new_ptr + ls, suffix, lsf);
    new_ptr[sum_len] = '\0';
    sph_str_cache_put_tc(tc, new_ptr, sum_len, cap);
    return new_ptr;
}

static void sph_string_buf_reserve(sph_string_buf* buf, int64_t needed) {
    if (!buf || needed <= buf->cap) return;
    int64_t new_cap = buf->cap > 0 ? buf->cap : 32;
    while (new_cap < needed) {
        if (new_cap > INT64_MAX / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }
    if (buf->cap > 0 && new_cap < buf->cap) {
        sph_panic("sph_string_buf_reserve: capacity overflow");
    }
    char* new_ptr = (char*)sph_alloc(new_cap);
    if (!new_ptr) return;
    if (buf->ptr && buf->len > 0) {
        memcpy(new_ptr, buf->ptr, (size_t)buf->len);
    }
    new_ptr[buf->len] = '\0';
    if (buf->ptr) {
        sph_free(buf->ptr);
    }
    buf->ptr = new_ptr;
    buf->cap = new_cap;
}

void sph_string_buf_init(sph_string_buf* buf) {
    if (!buf) return;
    buf->ptr = NULL;
    buf->len = 0;
    buf->cap = 0;
}

void sph_string_buf_init_with_cap(sph_string_buf* buf, int64_t cap) {
    if (!buf) return;
    buf->ptr = NULL;
    buf->len = 0;
    buf->cap = 0;
    if (cap < 0) sph_panic("sph_string_buf_init_with_cap: negative capacity");
    if (cap > 0) {
        if (cap > INT64_MAX - 1) sph_panic("sph_string_buf_init_with_cap: capacity overflow");
        sph_string_buf_reserve(buf, cap + 1);
    }
}

void sph_string_buf_from_str(sph_string_buf* buf, const char* s, int64_t len) {
    if (!buf) return;
    buf->ptr = NULL;
    buf->len = 0;
    buf->cap = 0;
    if (s && len > 0) {
        if (len > INT64_MAX - 1) sph_panic("sph_string_buf_from_str: length overflow");
        sph_string_buf_reserve(buf, len + 1);
        if (buf->ptr) {
            memcpy(buf->ptr, s, (size_t)len);
            buf->ptr[len] = '\0';
            buf->len = len;
        }
    }
}

void sph_string_buf_push_str(sph_string_buf* buf, const char* s, int64_t len) {
    if (!buf || !s || len <= 0) return;
    if (len > INT64_MAX - 1 || buf->len > INT64_MAX - 1 - len) {
        sph_panic("sph_string_buf_push_str: length overflow");
    }
    int64_t needed = buf->len + len + 1;
    if (needed > buf->cap) {
        sph_string_buf_reserve(buf, needed);
        if (!buf->ptr || needed > buf->cap) return;
    }
    memmove(buf->ptr + buf->len, s, (size_t)len);
    buf->len += len;
    buf->ptr[buf->len] = '\0';
}

void sph_string_buf_push_byte(sph_string_buf* buf, uint8_t b) {
    if (!buf) return;
    if (buf->len > INT64_MAX - 2) {
        sph_panic("sph_string_buf_push_byte: length overflow");
    }
    sph_string_buf_reserve(buf, buf->len + 2);
    if (!buf->ptr) return;
    buf->ptr[buf->len++] = (char)b;
    buf->ptr[buf->len] = '\0';
}

void sph_string_buf_push_char(sph_string_buf* buf, int32_t c) {
    if (!buf) return;
    if (c < 0 || (c >= 0xD800 && c <= 0xDFFF) || c > 0x10FFFF) {
        c = 0xFFFD;
    }
    if (c < 0x80) {
        sph_string_buf_push_byte(buf, (uint8_t)c);
    } else if (c < 0x800) {
        uint8_t tmp[2] = {
            (uint8_t)(0xC0 | ((c >> 6) & 0x1F)),
            (uint8_t)(0x80 | (c & 0x3F))
        };
        sph_string_buf_push_str(buf, (const char*)tmp, 2);
    } else if (c < 0x10000) {
        uint8_t tmp[3] = {
            (uint8_t)(0xE0 | ((c >> 12) & 0x0F)),
            (uint8_t)(0x80 | ((c >> 6) & 0x3F)),
            (uint8_t)(0x80 | (c & 0x3F))
        };
        sph_string_buf_push_str(buf, (const char*)tmp, 3);
    } else {
        uint8_t tmp[4] = {
            (uint8_t)(0xF0 | ((c >> 18) & 0x07)),
            (uint8_t)(0x80 | ((c >> 12) & 0x3F)),
            (uint8_t)(0x80 | ((c >> 6) & 0x3F)),
            (uint8_t)(0x80 | (c & 0x3F))
        };
        sph_string_buf_push_str(buf, (const char*)tmp, 4);
    }
}

void sph_string_buf_push_i32(sph_string_buf* buf, int32_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%d", (int)v);
    if (n > 0) sph_string_buf_push_str(buf, tmp, (int64_t)n);
}

void sph_string_buf_push_i64(sph_string_buf* buf, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    if (n > 0) sph_string_buf_push_str(buf, tmp, (int64_t)n);
}

void sph_string_buf_push_f64(sph_string_buf* buf, double v) {
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.6g", v);
    if (n > 0) sph_string_buf_push_str(buf, tmp, (int64_t)n);
}

void sph_string_buf_push_bool(sph_string_buf* buf, int32_t v) {
    if (v) {
        sph_string_buf_push_str(buf, "true", 4);
    } else {
        sph_string_buf_push_str(buf, "false", 5);
    }
}

void sph_string_buf_clear(sph_string_buf* buf) {
    if (!buf) return;
    buf->len = 0;
    if (buf->ptr) buf->ptr[0] = '\0';
}

void sph_string_buf_clone(sph_string_buf* out, const sph_string_buf* src) {
    if (!out) return;
    if (!src) {
        sph_string_buf_init(out);
        return;
    }
    sph_string_buf_from_str(out, src->ptr, src->len);
}

void sph_string_buf_drop(sph_string_buf* buf) {
    if (!buf) return;
    if (buf->ptr) {
        sph_free(buf->ptr);
        buf->ptr = NULL;
    }
    buf->len = 0;
    buf->cap = 0;
}

const char* sph_string_buf_cstr(const sph_string_buf* buf) {
    if (!buf || !buf->ptr) return "";
    return buf->ptr;
}

int64_t sph_fmt_append_bytes(uint8_t* buf, int64_t cap, int64_t len, const char* src, int64_t src_len) {
    if (!buf || cap <= 0) return 0;
    if (len < 0) len = 0;
    if (len >= cap) len = cap - 1;
    if (src && src_len > 0) {
        int64_t avail = (cap - 1) - len;
        int64_t copy_n = src_len < avail ? src_len : avail;
        if (copy_n > 0) {
            memcpy(buf + len, src, (size_t)copy_n);
            len += copy_n;
        }
    }
    buf[len] = '\0';
    return len;
}

int64_t sph_fmt_append_cstr(uint8_t* buf, int64_t cap, int64_t len, const char* cstr) {
    if (!cstr) return sph_fmt_append_bytes(buf, cap, len, NULL, 0);
    return sph_fmt_append_bytes(buf, cap, len, cstr, (int64_t)strlen(cstr));
}

int64_t sph_fmt_append_byte(uint8_t* buf, int64_t cap, int64_t len, uint8_t b) {
    return sph_fmt_append_bytes(buf, cap, len, (const char*)&b, 1);
}

int64_t sph_fmt_append_i32(uint8_t* buf, int64_t cap, int64_t len, int32_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%d", (int)v);
    return sph_fmt_append_bytes(buf, cap, len, tmp, n > 0 ? (int64_t)n : 0);
}

int64_t sph_fmt_append_i64(uint8_t* buf, int64_t cap, int64_t len, int64_t v) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v);
    return sph_fmt_append_bytes(buf, cap, len, tmp, n > 0 ? (int64_t)n : 0);
}

int64_t sph_fmt_append_f64(uint8_t* buf, int64_t cap, int64_t len, double v) {
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%.6g", v);
    return sph_fmt_append_bytes(buf, cap, len, tmp, n > 0 ? (int64_t)n : 0);
}

int64_t sph_fmt_append_bool(uint8_t* buf, int64_t cap, int64_t len, int32_t v) {
    return v ? sph_fmt_append_bytes(buf, cap, len, "true", 4)
             : sph_fmt_append_bytes(buf, cap, len, "false", 5);
}

// Dynamic Vector Collection (Vec<T>)
void* sph_vec_create(int64_t elem_size, int64_t initial_cap) {
    if (elem_size < 0 || initial_cap < 0) {
        sph_panic("sph_vec_create: negative size or capacity");
    }
    if (elem_size == 0) elem_size = 8;
    if (initial_cap == 0) initial_cap = 4;
    size_t data_bytes = 0;
    if (!sph_checked_mul_size((size_t)elem_size, (size_t)initial_cap, &data_bytes) ||
        data_bytes > (size_t)INT64_MAX) {
        sph_panic("sph_vec_create: capacity overflow");
    }
    sph_aux_account_sized_reserve((int64_t)data_bytes);
    sph_vec* v = (sph_vec*)sph_alloc((int64_t)sizeof(sph_vec));
    if (!v) {
        sph_aux_account_sized_release((int64_t)data_bytes);
        return NULL;
    }
    v->elem_size = elem_size;
    v->len = 0;
    v->cap = initial_cap;
    v->data = malloc(data_bytes);
    if (!v->data) {
        sph_aux_account_sized_release((int64_t)data_bytes);
        sph_free(v);
        sph_panic("sph_vec_create: out of memory");
    }
    sph_aux_account_alloc((int64_t)data_bytes);
    return (void*)v;
}

void sph_vec_push(void* vec_ptr, const void* elem_ptr) {
    if (!vec_ptr || !elem_ptr) return;
    sph_vec* v = (sph_vec*)vec_ptr;
    if (v->len >= v->cap) {
        if (v->cap > INT64_MAX / 2) {
            sph_panic("sph_vec_push: capacity overflow");
        }
        int64_t new_cap = v->cap * 2;
        if (new_cap < 4) new_cap = 4;
        size_t old_bytes = (size_t)v->elem_size * (size_t)v->cap;
        size_t new_bytes = 0;
        if (!sph_checked_mul_size((size_t)v->elem_size, (size_t)new_cap, &new_bytes) ||
            new_bytes > (size_t)INT64_MAX) {
            sph_panic("sph_vec_push: allocation size overflow");
        }
        int64_t delta = (new_bytes > old_bytes) ? (int64_t)(new_bytes - old_bytes) : 0;
        sph_aux_account_sized_reserve(delta);
        void* new_data = realloc(v->data, new_bytes);
        if (!new_data) {
            sph_aux_account_sized_release(delta);
            sph_panic("sph_vec_push: out of memory");
        }
        sph_aux_account_alloc(delta);
        v->data = new_data;
        v->cap = new_cap;
    }
    size_t off = (size_t)v->len * (size_t)v->elem_size;
    memcpy((char*)v->data + off, elem_ptr, (size_t)v->elem_size);
    v->len++;
}

void sph_vec_pop(void* vec_ptr, void* out_elem) {
    if (!vec_ptr) return;
    sph_vec* v = (sph_vec*)vec_ptr;
    if (v->len <= 0) return;
    v->len--;
    if (out_elem) {
        size_t off = (size_t)v->len * (size_t)v->elem_size;
        memcpy(out_elem, (char*)v->data + off, (size_t)v->elem_size);
    }
}

void* sph_vec_get(void* vec_ptr, int64_t index) {
    if (!vec_ptr) return NULL;
    sph_vec* v = (sph_vec*)vec_ptr;
    if (index < 0 || index >= v->len) {
        fprintf(stderr, "sph runtime error: vector index out of bounds: %lld (len %lld)\n", (long long)index, (long long)v->len);
        abort();
    }
    return (char*)v->data + ((size_t)index * (size_t)v->elem_size);
}

void sph_vec_set(void* vec_ptr, int64_t index, const void* elem_ptr) {
    if (!vec_ptr || !elem_ptr) return;
    sph_vec* v = (sph_vec*)vec_ptr;
    if (index < 0 || index >= v->len) {
        fprintf(stderr, "sph runtime error: vector index out of bounds: %lld (len %lld)\n", (long long)index, (long long)v->len);
        abort();
    }
    memcpy((char*)v->data + ((size_t)index * (size_t)v->elem_size), elem_ptr, (size_t)v->elem_size);
}

int64_t sph_vec_len(void* vec_ptr) {
    if (!vec_ptr) return 0;
    return ((sph_vec*)vec_ptr)->len;
}

int64_t sph_vec_cap(void* vec_ptr) {
    if (!vec_ptr) return 0;
    return ((sph_vec*)vec_ptr)->cap;
}

void sph_vec_destroy(void* vec_ptr) {
    if (!vec_ptr) return;
    sph_vec* v = (sph_vec*)vec_ptr;
    if (v->data) {
        int64_t cap_bytes = (v->cap > 0 && v->elem_size > 0 && v->cap <= INT64_MAX / v->elem_size)
                                ? (v->cap * v->elem_size)
                                : 0;
        sph_aux_account_sized_release(cap_bytes);
        sph_aux_account_free();
        free(v->data);
    }
    sph_free(v);
}

static sph_file_read_http_fn g_http_get_hook = NULL;

void sph_register_http_get_hook(sph_file_read_http_fn hook) {
    g_http_get_hook = hook;
}

void sph_runtime_set_allow_url_fopen(int32_t enable) {
    __atomic_store_n(&g_allow_url_fopen, enable ? 1 : 0, __ATOMIC_RELEASE);
}

int32_t sph_runtime_get_allow_url_fopen(void) {
    sph_ensure_limit_env_init();
    return __atomic_load_n(&g_allow_url_fopen, __ATOMIC_ACQUIRE) ? 1 : 0;
}

#ifdef _WIN32
static int sph_win32_is_reserved_device_segment(const char* seg, size_t len) {
    if (!seg || len == 0) return 0;
    size_t base_len = 0;
    while (base_len < len && seg[base_len] != '.') {
        base_len++;
    }
    while (base_len > 0 && (seg[base_len - 1] == ' ' || seg[base_len - 1] == '.')) {
        base_len--;
    }
    if (base_len == 3) {
        char u[4];
        for (size_t i = 0; i < 3; ++i) u[i] = (char)toupper((unsigned char)seg[i]);
        u[3] = '\0';
        if (strcmp(u, "CON") == 0 || strcmp(u, "PRN") == 0 ||
            strcmp(u, "AUX") == 0 || strcmp(u, "NUL") == 0) {
            return 1;
        }
    } else if (base_len == 4) {
        char u[5];
        for (size_t i = 0; i < 4; ++i) u[i] = (char)toupper((unsigned char)seg[i]);
        u[4] = '\0';
        if ((strncmp(u, "COM", 3) == 0 || strncmp(u, "LPT", 3) == 0) &&
            u[3] >= '1' && u[3] <= '9') {
            return 1;
        }
    }
    return 0;
}
#endif

static int sph_path_is_safe_cstr(const char* path) {
    if (!path || !path[0]) return 0;
    size_t len = 0;
    for (const unsigned char* p = (const unsigned char*)path; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f) return 0;
        if (++len >= 4096) return 0;
    }
#ifdef _WIN32
    // Reject NTFS Alternate Data Streams after drive prefix (e.g. C:\foo\bar.txt:hidden)
    const char* colon = strchr(path, ':');
    const char* seg_scan = path;
    if (colon != NULL) {
        if (colon == path + 1 && isalpha((unsigned char)path[0])) {
            if (strchr(colon + 1, ':') != NULL) return 0;
            seg_scan = colon + 1;
        } else {
            return 0;
        }
    }
    while (*seg_scan) {
        while (*seg_scan == '/' || *seg_scan == '\\') seg_scan++;
        if (!*seg_scan) break;
        const char* seg_end = seg_scan;
        while (*seg_end && *seg_end != '/' && *seg_end != '\\') seg_end++;
        if (sph_win32_is_reserved_device_segment(seg_scan, (size_t)(seg_end - seg_scan))) {
            return 0;
        }
        seg_scan = seg_end;
    }
#endif
    return 1;
}

static int sph_normalize_path_parts(const char* path, char out_buf[4096], int* out_is_abs, char* out_drive) {
    if (!sph_path_is_safe_cstr(path)) return 0;
    size_t idx = 0;
    char drive = 0;
    int is_abs = 0;
    if (isalpha((unsigned char)path[0]) && path[1] == ':') {
        drive = (char)tolower((unsigned char)path[0]);
        idx = 2;
        if (path[idx] == '/' || path[idx] == '\\') {
            is_abs = 1;
            idx++;
        } else {
            // Drive-relative paths like C:foo are ambiguous; reject
            return 0;
        }
    } else if (path[0] == '/' || path[0] == '\\') {
        is_abs = 1;
        idx = 1;
        if (path[1] == '/' || path[1] == '\\') {
            // UNC paths rejected for containment check unless explicit
            return 0;
        }
    }

    const char* seg_starts[256];
    size_t seg_lens[256];
    int seg_count = 0;
    size_t len = strlen(path);
    while (idx < len) {
        while (idx < len && (path[idx] == '/' || path[idx] == '\\')) idx++;
        if (idx >= len) break;
        size_t s = idx;
        while (idx < len && path[idx] != '/' && path[idx] != '\\') idx++;
        size_t slen = idx - s;
        if (slen == 1 && path[s] == '.') {
            continue;
        }
        if (slen == 2 && path[s] == '.' && path[s + 1] == '.') {
            if (seg_count == 0) {
                return 0; // Escapes root/origin
            }
            seg_count--;
            continue;
        }
        if (seg_count >= 256) return 0;
        seg_starts[seg_count] = path + s;
        seg_lens[seg_count] = slen;
        seg_count++;
    }

    size_t pos = 0;
    if (drive) {
        out_buf[pos++] = drive;
        out_buf[pos++] = ':';
    }
    if (is_abs) {
        out_buf[pos++] = '/';
    }
    for (int i = 0; i < seg_count; ++i) {
        if (i > 0 && out_buf[pos - 1] != '/') {
            if (pos + 1 >= 4096) return 0;
            out_buf[pos++] = '/';
        }
        if (pos + seg_lens[i] >= 4096) return 0;
        for (size_t k = 0; k < seg_lens[i]; ++k) {
            char ch = seg_starts[i][k];
#ifdef _WIN32
            ch = (char)tolower((unsigned char)ch);
#endif
            out_buf[pos++] = ch;
        }
    }
    out_buf[pos] = '\0';
    *out_is_abs = is_abs;
    *out_drive = drive;
    return 1;
}

int32_t sph_path_is_within_root(const char* root, const char* target) {
    char norm_root[4096];
    int root_abs = 0;
    char root_drive = 0;
    if (!sph_normalize_path_parts(root, norm_root, &root_abs, &root_drive)) return 0;

    if (!sph_path_is_safe_cstr(target)) return 0;
    int target_has_root_prefix = (target[0] == '/' || target[0] == '\\' ||
                                  (isalpha((unsigned char)target[0]) && target[1] == ':'));
    char combined[4096];
    if (!target_has_root_prefix) {
        int n = snprintf(combined, sizeof(combined), "%s/%s", norm_root, target);
        if (n <= 0 || n >= (int)sizeof(combined)) return 0;
    } else {
        int n = snprintf(combined, sizeof(combined), "%s", target);
        if (n <= 0 || n >= (int)sizeof(combined)) return 0;
    }

    char norm_target[4096];
    int target_abs = 0;
    char target_drive = 0;
    if (!sph_normalize_path_parts(combined, norm_target, &target_abs, &target_drive)) return 0;
    if (root_abs != target_abs || root_drive != target_drive) return 0;

    size_t rlen = strlen(norm_root);
    if (rlen == 0 || strncmp(norm_target, norm_root, rlen) != 0) return 0;
    return (norm_target[rlen] == '\0' || norm_root[rlen - 1] == '/' || norm_target[rlen] == '/') ? 1 : 0;
}

static int sph_os_resolve_existing_path(const char* path, char* out_buf, size_t out_cap) {
    if (!path || !path[0] || !out_buf || out_cap == 0) return 0;
#if defined(_WIN32)
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    char raw[4096];
    DWORD len = GetFinalPathNameByHandleA(h, raw, (DWORD)sizeof(raw), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (len == 0 || len >= sizeof(raw)) return 0;
    const char* clean = raw;
    char unc_buf[4096];
    if (strncmp(raw, "\\\\?\\UNC\\", 8) == 0) {
        if (snprintf(unc_buf, sizeof(unc_buf), "\\\\%s", raw + 8) >= (int)sizeof(unc_buf)) return 0;
        clean = unc_buf;
    } else if (strncmp(raw, "\\\\?\\", 4) == 0) {
        clean = raw + 4;
    }
    if (strlen(clean) >= out_cap) return 0;
    snprintf(out_buf, out_cap, "%s", clean);
    return 1;
#else
    char* rp = realpath(path, NULL);
    if (!rp) return 0;
    int ok = (strlen(rp) < out_cap);
    if (ok) {
        snprintf(out_buf, out_cap, "%s", rp);
    }
    free(rp);
    return ok;
#endif
}

static int sph_resolve_longest_prefix(const char* norm_path, char* out_resolved, size_t out_cap) {
    char probe[4096];
    int n = snprintf(probe, sizeof(probe), "%s", norm_path);
    if (n <= 0 || n >= (int)sizeof(probe)) return 0;

    char existing[4096];
    if (sph_os_resolve_existing_path(probe, existing, sizeof(existing))) {
        int abs_flag = 0;
        char drv = 0;
        char norm_ex[4096];
        if (!sph_normalize_path_parts(existing, norm_ex, &abs_flag, &drv)) return 0;
        if (strlen(norm_ex) >= out_cap) return 0;
        snprintf(out_resolved, out_cap, "%s", norm_ex);
        return 1;
    }

    size_t len = strlen(probe);
    while (len > 0) {
        size_t cut = len;
        while (cut > 0 && probe[cut - 1] != '/') --cut;
        if (cut == 0) break;
        size_t prefix_len = (cut > 1 && probe[cut - 2] != ':') ? (cut - 1) : cut;
        char saved = probe[prefix_len];
        probe[prefix_len] = '\0';
        int resolved = sph_os_resolve_existing_path(probe, existing, sizeof(existing));
        probe[prefix_len] = saved;
        if (resolved) {
            int abs_flag = 0;
            char drv = 0;
            char norm_ex[4096];
            if (!sph_normalize_path_parts(existing, norm_ex, &abs_flag, &drv)) return 0;
            const char* suffix = norm_path + cut;
            int w = suffix[0] ? snprintf(out_resolved, out_cap, "%s/%s", norm_ex, suffix)
                              : snprintf(out_resolved, out_cap, "%s", norm_ex);
            return (w > 0 && w < (int)out_cap) ? 1 : 0;
        }
        len = (cut > 0) ? (cut - 1) : 0;
    }

    int w = snprintf(out_resolved, out_cap, "%s", norm_path);
    return (w > 0 && w < (int)out_cap) ? 1 : 0;
}

int32_t sph_path_resolve_within_root(const char* root, const char* target) {
    if (!sph_path_is_within_root(root, target)) return 0;

    char norm_root[4096];
    int root_abs = 0;
    char root_drive = 0;
    if (!sph_normalize_path_parts(root, norm_root, &root_abs, &root_drive)) return 0;

    int target_has_root_prefix = (target[0] == '/' || target[0] == '\\' ||
                                  (isalpha((unsigned char)target[0]) && target[1] == ':'));
    char combined[4096];
    if (!target_has_root_prefix) {
        int n = snprintf(combined, sizeof(combined), "%s/%s", norm_root, target);
        if (n <= 0 || n >= (int)sizeof(combined)) return 0;
    } else {
        int n = snprintf(combined, sizeof(combined), "%s", target);
        if (n <= 0 || n >= (int)sizeof(combined)) return 0;
    }

    char norm_target[4096];
    int target_abs = 0;
    char target_drive = 0;
    if (!sph_normalize_path_parts(combined, norm_target, &target_abs, &target_drive)) return 0;

    char real_root[4096];
    char real_target[4096];
    if (!sph_resolve_longest_prefix(norm_root, real_root, sizeof(real_root))) return 0;
    if (!sph_resolve_longest_prefix(norm_target, real_target, sizeof(real_target))) return 0;

    size_t rlen = strlen(real_root);
    if (rlen == 0 || strncmp(real_target, real_root, rlen) != 0) return 0;
    return (real_target[rlen] == '\0' || real_root[rlen - 1] == '/' || real_target[rlen] == '/') ? 1 : 0;
}

char* sph_file_read(const char* path) {
    if (!path || !path[0]) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    for (const unsigned char* p = (const unsigned char*)path; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f) {
            char* empty = (char*)malloc(1);
            if (empty) empty[0] = '\0';
            return empty;
        }
    }
    if (strncmp(path, "http://mock/", 12) == 0 ||
        strncmp(path, "https://mock/", 13) == 0 ||
        strncmp(path, "mock://", 7) == 0) {
        if (g_http_get_hook) {
            return g_http_get_hook(path);
        }
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (strncmp(path, "http://", 7) == 0 || strncmp(path, "https://", 8) == 0) {
        if (sph_runtime_get_allow_url_fopen() && g_http_get_hook) {
            return g_http_get_hook(path);
        }
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (!sph_path_is_safe_cstr(path)) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    uint64_t known_size = 0;
    int have_reg_size = 0;
#ifdef _WIN32
    struct __stat64 st;
    if (_fstat64(_fileno(f), &st) == 0 && (st.st_mode & _S_IFREG) != 0 && st.st_size >= 0) {
        known_size = (uint64_t)st.st_size;
        have_reg_size = 1;
    }
#else
    struct stat st;
    if (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        known_size = (uint64_t)st.st_size;
        have_reg_size = 1;
    }
#endif
    if (have_reg_size) {
        if (known_size > (uint64_t)(SIZE_MAX - 1)) {
            fclose(f);
            char* empty = (char*)malloc(1);
            if (empty) empty[0] = '\0';
            return empty;
        }
        size_t alloc_sz = (size_t)known_size + 1;
        char* buf = (char*)malloc(alloc_sz);
        if (!buf) {
            fclose(f);
            char* empty = (char*)malloc(1);
            if (empty) empty[0] = '\0';
            return empty;
        }
        size_t read_bytes = 0;
        if (known_size > 0) {
            read_bytes = fread(buf, 1, (size_t)known_size, f);
        }
        buf[read_bytes] = '\0';
        fclose(f);
        return buf;
    }
    size_t cap = 4096;
    size_t total = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) {
        fclose(f);
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    for (;;) {
        if (total + 1 >= cap) {
            if (cap > SIZE_MAX / 2) break;
            size_t next_cap = cap * 2;
            char* next_buf = (char*)realloc(buf, next_cap);
            if (!next_buf) break;
            buf = next_buf;
            cap = next_cap;
        }
        size_t n = fread(buf + total, 1, cap - total - 1, f);
        total += n;
        if (n == 0) break;
    }
    buf[total] = '\0';
    fclose(f);
    return buf;
}

int32_t sph_file_write(const char* path, const char* content) {
    if (!sph_path_is_safe_cstr(path)) return 0;
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    if (content) {
        size_t len = strlen(content);
        if (len > 0) {
            size_t written = fwrite(content, 1, len, f);
            if (written != len) {
                fclose(f);
                return 0;
            }
        }
    }
    fclose(f);
    return 1;
}

int32_t sph_file_append(const char* path, const char* content) {
    if (!sph_path_is_safe_cstr(path)) return 0;
    FILE* f = fopen(path, "ab");
    if (!f) return 0;
    if (content) {
        size_t len = strlen(content);
        if (len > 0) {
            size_t written = fwrite(content, 1, len, f);
            if (written != len) {
                fclose(f);
                return 0;
            }
        }
    }
    fclose(f);
    return 1;
}

int32_t sph_file_exists(const char* path) {
    if (!sph_path_is_safe_cstr(path)) return 0;
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

int32_t sph_file_delete(const char* path) {
    if (!sph_path_is_safe_cstr(path)) return 0;
    return remove(path) == 0 ? 1 : 0;
}

void sph_process_exit(int32_t code) {
    exit((int)code);
}

char* sph_env_get(const char* name) {
    if (!name) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    const char* val = getenv(name);
    if (!val) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t len = strlen(val);
    char* copy = (char*)malloc(len + 1);
    if (!copy) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    memcpy(copy, val, len + 1);
    return copy;
}

int32_t sph_env_set(const char* name, const char* value) {
    if (!name || !name[0]) return 0;
    for (const unsigned char* p = (const unsigned char*)name; *p; ++p) {
        if (*p == '=' || *p < 0x20 || *p == 0x7f) return 0;
    }
    if (!value) value = "";
#ifdef _WIN32
    return _putenv_s(name, value) == 0 ? 1 : 0;
#else
    return setenv(name, value, 1) == 0 ? 1 : 0;
#endif
}

int64_t sph_time_millis(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli;
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    return (int64_t)((uli.QuadPart - 116444736000000000ULL) / 10000ULL);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + (int64_t)(tv.tv_usec / 1000);
#endif
}

int64_t sph_time_micros(void) {
#ifdef _WIN32
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (int64_t)((count.QuadPart * 1000000LL) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)(ts.tv_nsec / 1000LL);
#endif
}

int32_t sph_process_pid(void) {
#ifdef _WIN32
    return (int32_t)GetCurrentProcessId();
#else
    return (int32_t)getpid();
#endif
}

static int sph_fill_csprng_bytes(void* out, size_t len) {
    if (!out && len > 0) return 0;
    if (len == 0) return 1;
#if defined(_WIN32)
    typedef long (WINAPI *sph_bcrypt_gen_random_fn)(void*, unsigned char*, unsigned long, unsigned long);
    static sph_bcrypt_gen_random_fn p_bcrypt = NULL;
    static int bcrypt_checked = 0;
    if (!__atomic_load_n(&bcrypt_checked, __ATOMIC_ACQUIRE)) {
        HMODULE hBcrypt = LoadLibraryA("bcrypt.dll");
        if (hBcrypt) {
            sph_bcrypt_gen_random_fn fn = (sph_bcrypt_gen_random_fn)(void*)GetProcAddress(hBcrypt, "BCryptGenRandom");
            __atomic_store_n(&p_bcrypt, fn, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&bcrypt_checked, 1, __ATOMIC_RELEASE);
    }
    sph_bcrypt_gen_random_fn fn = __atomic_load_n(&p_bcrypt, __ATOMIC_ACQUIRE);
    if (fn && len <= 0x7FFFFFFFUL &&
        fn(NULL, (unsigned char*)out, (unsigned long)len, 0x00000002UL /* BCRYPT_USE_SYSTEM_PREFERRED_RNG */) == 0) {
        return 1;
    }
    typedef unsigned char (WINAPI *sph_rtl_gen_random_fn)(void*, unsigned long);
    static sph_rtl_gen_random_fn p_rtl = NULL;
    static int rtl_checked = 0;
    if (!__atomic_load_n(&rtl_checked, __ATOMIC_ACQUIRE)) {
        HMODULE hAdv = LoadLibraryA("advapi32.dll");
        if (hAdv) {
            sph_rtl_gen_random_fn fn_rtl = (sph_rtl_gen_random_fn)(void*)GetProcAddress(hAdv, "SystemFunction036");
            __atomic_store_n(&p_rtl, fn_rtl, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&rtl_checked, 1, __ATOMIC_RELEASE);
    }
    sph_rtl_gen_random_fn rtl_fn = __atomic_load_n(&p_rtl, __ATOMIC_ACQUIRE);
    if (rtl_fn && len <= 0x7FFFFFFFUL && rtl_fn(out, (unsigned long)len)) {
        return 1;
    }
    return 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, len);
    return 1;
#else
    uint8_t* dst = (uint8_t*)out;
    size_t filled = 0;
#if defined(__linux__)
    while (filled < len) {
        ssize_t n = getrandom(dst + filled, len - filled, 0);
        if (n > 0) {
            filled += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (filled == len) return 1;
#endif
#ifdef O_CLOEXEC
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
#else
    int fd = open("/dev/urandom", O_RDONLY);
#endif
    if (fd >= 0) {
        while (filled < len) {
            ssize_t r = read(fd, dst + filled, len - filled);
            if (r > 0) {
                filled += (size_t)r;
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(fd);
        if (filled == len) return 1;
    }
    return 0;
#endif
}

uint32_t sph_random_u32(void) {
    uint32_t val = 0;
    if (!sph_fill_csprng_bytes(&val, sizeof(val))) {
        sph_panic("sph_random_u32: OS CSPRNG unavailable");
        return 0;
    }
    return val;
}

int32_t sph_crypto_random_bytes(void* out, int64_t len) {
    if (!out || len < 0) {
        sph_panic("sph_crypto_random_bytes: invalid buffer or negative length");
        return 0;
    }
    if (len == 0) return 1;
    if (!sph_fill_csprng_bytes(out, (size_t)len)) {
        sph_panic("sph_crypto_random_bytes: OS CSPRNG unavailable");
        return 0;
    }
    return 1;
}

void sph_crypto_zero(void* ptr, int64_t len) {
    if (!ptr || len <= 0) return;
#if defined(_WIN32)
    SecureZeroMemory(ptr, (size_t)len);
#else
    sph_sha256_secure_zero(ptr, (size_t)len);
#endif
}

char* sph_crypto_sha256_bytes(const void* data, int64_t len) {
    if (len < 0) sph_panic("sph_crypto_sha256_bytes: negative length");
    char* out = (char*)malloc(65);
    if (!out) return NULL;
    sph_aux_account_alloc(65);
    sph_sha256_hex((const uint8_t*)data, (size_t)(data ? len : 0), out);
    return out;
}

char* sph_crypto_sha256(const char* input) {
    char* out = (char*)malloc(65);
    if (!out) return NULL;
    size_t len = input ? strlen(input) : 0;
    sph_sha256_hex((const uint8_t*)input, len, out);
    return out;
}

char* sph_crypto_hmac_sha256_bytes(const void* key, int64_t key_len, const void* message, int64_t message_len) {
    if (key_len < 0 || message_len < 0) sph_panic("sph_crypto_hmac_sha256_bytes: negative length");
    char* out = (char*)malloc(65);
    if (!out) return NULL;
    sph_aux_account_alloc(65);
    sph_hmac_sha256_hex((const uint8_t*)key, (size_t)(key ? key_len : 0),
                        (const uint8_t*)message, (size_t)(message ? message_len : 0), out);
    return out;
}

char* sph_crypto_hmac_sha256(const char* key, const char* message) {
    char* out = (char*)malloc(65);
    if (!out) return NULL;
    sph_aux_account_alloc(65);
    size_t klen = key ? strlen(key) : 0;
    size_t mlen = message ? strlen(message) : 0;
    sph_hmac_sha256_hex((const uint8_t*)key, klen, (const uint8_t*)message, mlen, out);
    return out;
}

int32_t sph_crypto_hmac_sha256_verify(const char* key, const char* message, const char* expected_hex) {
    if (!expected_hex) return 0;
    size_t elen = strlen(expected_hex);
    if (elen != 64U) return 0;
    char norm_expected[65];
    for (size_t i = 0; i < 64U; ++i) {
        unsigned char ch = (unsigned char)expected_hex[i];
        if (!isxdigit(ch)) return 0;
        norm_expected[i] = (char)tolower(ch);
    }
    norm_expected[64] = '\0';
    char computed[65];
    size_t klen = key ? strlen(key) : 0;
    size_t mlen = message ? strlen(message) : 0;
    sph_hmac_sha256_hex((const uint8_t*)key, klen, (const uint8_t*)message, mlen, computed);
    int32_t match = sph_crypto_timingsafe_memeq(computed, 64, norm_expected, 64);
    sph_crypto_zero(computed, (int64_t)sizeof(computed));
    sph_crypto_zero(norm_expected, (int64_t)sizeof(norm_expected));
    return match;
}

int32_t sph_crypto_timingsafe_memeq(const void* a, int64_t a_len, const void* b, int64_t b_len) {
    if (!a || !b || a_len < 0 || b_len < 0) return 0;
    size_t la = (size_t)a_len;
    size_t lb = (size_t)b_len;
    size_t common = (la < lb) ? la : lb;
    volatile uint8_t diff = (la != lb) ? 1 : 0;
    const volatile uint8_t* pa = (const volatile uint8_t*)a;
    const volatile uint8_t* pb = (const volatile uint8_t*)b;
    for (size_t i = 0; i < common; ++i) {
        diff = (uint8_t)(diff | (pa[i] ^ pb[i]));
    }
    return (diff == 0) ? 1 : 0;
}

int32_t sph_crypto_timingsafe_eq(const char* a, const char* b) {
    if (!a || !b) return 0;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    return sph_crypto_timingsafe_memeq(a, (int64_t)la, b, (int64_t)lb);
}

// ============================================================================
// Panic, Native Stack Traces, Bounds/Null Traps, & Recoverable Test Harness
// ============================================================================

#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
static unsigned char g_test_recover_jmp[256] __attribute__((aligned(16)));
__attribute__((returns_twice)) static int sph_test_setjmp_impl(void* env);
__attribute__((naked)) static int sph_test_setjmp_impl(__attribute__((unused)) void* env) {
    __asm__(
        "movq %rbx, 0(%rcx)\n\t"
        "movq %rbp, 8(%rcx)\n\t"
        "leaq 8(%rsp), %rax\n\t"
        "movq %rax, 16(%rcx)\n\t"
        "movq %r12, 24(%rcx)\n\t"
        "movq %r13, 32(%rcx)\n\t"
        "movq %r14, 40(%rcx)\n\t"
        "movq %r15, 48(%rcx)\n\t"
        "movq (%rsp), %rax\n\t"
        "movq %rax, 56(%rcx)\n\t"
        "movdqu %xmm6, 64(%rcx)\n\t"
        "movdqu %xmm7, 80(%rcx)\n\t"
        "movdqu %xmm8, 96(%rcx)\n\t"
        "movdqu %xmm9, 112(%rcx)\n\t"
        "movdqu %xmm10, 128(%rcx)\n\t"
        "movdqu %xmm11, 144(%rcx)\n\t"
        "movdqu %xmm12, 160(%rcx)\n\t"
        "movdqu %xmm13, 176(%rcx)\n\t"
        "movdqu %xmm14, 192(%rcx)\n\t"
        "movdqu %xmm15, 208(%rcx)\n\t"
        "movq %rdi, 224(%rcx)\n\t"
        "movq %rsi, 232(%rcx)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t"
    );
}
__attribute__((naked, noreturn)) static void sph_test_longjmp_impl(__attribute__((unused)) void* env, __attribute__((unused)) int val) {
    __asm__(
        "movl %edx, %eax\n\t"
        "testl %eax, %eax\n\t"
        "jnz 1f\n\t"
        "incl %eax\n\t"
        "1:\n\t"
        "movq 0(%rcx), %rbx\n\t"
        "movq 8(%rcx), %rbp\n\t"
        "movq 16(%rcx), %rsp\n\t"
        "movq 24(%rcx), %r12\n\t"
        "movq 32(%rcx), %r13\n\t"
        "movq 40(%rcx), %r14\n\t"
        "movq 48(%rcx), %r15\n\t"
        "movq 56(%rcx), %r8\n\t"
        "movdqu 64(%rcx), %xmm6\n\t"
        "movdqu 80(%rcx), %xmm7\n\t"
        "movdqu 96(%rcx), %xmm8\n\t"
        "movdqu 112(%rcx), %xmm9\n\t"
        "movdqu 128(%rcx), %xmm10\n\t"
        "movdqu 144(%rcx), %xmm11\n\t"
        "movdqu 160(%rcx), %xmm12\n\t"
        "movdqu 176(%rcx), %xmm13\n\t"
        "movdqu 192(%rcx), %xmm14\n\t"
        "movdqu 208(%rcx), %xmm15\n\t"
        "movq 224(%rcx), %rdi\n\t"
        "movq 232(%rcx), %rsi\n\t"
        "jmp *%r8\n\t"
    );
}
#define SPH_TEST_SETJMP(buf) sph_test_setjmp_impl(buf)
#define SPH_TEST_LONGJMP(buf) sph_test_longjmp_impl((buf), 1)
#else
static jmp_buf g_test_recover_jmp;
#define SPH_TEST_SETJMP(buf) setjmp(buf)
#define SPH_TEST_LONGJMP(buf) longjmp(buf, 1)
#endif
static volatile int g_test_recover_active = 0;
static volatile int g_test_expect_panic = 0;
static char g_test_last_panic_msg[512] = {0};

void sph_print_backtrace(void) {
#if defined(_WIN32)
    HANDLE proc = GetCurrentProcess();
    void* frames[32];
    WORD count = CaptureStackBackTrace(1, 32, frames, NULL);
    fprintf(stderr, "Stack backtrace (%u frames):\n", (unsigned)count);

    typedef DWORD (WINAPI *pfn_SymSetOptions)(DWORD);
    typedef BOOL (WINAPI *pfn_SymInitialize)(HANDLE, PCSTR, BOOL);
    typedef BOOL (WINAPI *pfn_SymFromAddr)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
    typedef BOOL (WINAPI *pfn_SymGetLineFromAddr64)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);

    HMODULE hDbg = LoadLibraryA("dbghelp.dll");
    pfn_SymSetOptions fnSetOpts = hDbg ? (pfn_SymSetOptions)(void*)GetProcAddress(hDbg, "SymSetOptions") : NULL;
    pfn_SymInitialize fnInit = hDbg ? (pfn_SymInitialize)(void*)GetProcAddress(hDbg, "SymInitialize") : NULL;
    pfn_SymFromAddr fnFromAddr = hDbg ? (pfn_SymFromAddr)(void*)GetProcAddress(hDbg, "SymFromAddr") : NULL;
    pfn_SymGetLineFromAddr64 fnGetLine = hDbg ? (pfn_SymGetLineFromAddr64)(void*)GetProcAddress(hDbg, "SymGetLineFromAddr64") : NULL;

    int symReady = (fnInit && fnFromAddr);
    if (symReady) {
        if (fnSetOpts) fnSetOpts(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME);
        if (!fnInit(proc, NULL, TRUE)) symReady = 0;
    }

    char symBuf[sizeof(SYMBOL_INFO) + 256];
    PSYMBOL_INFO sym = (PSYMBOL_INFO)symBuf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;

    IMAGEHLP_LINE64 lineInfo;
    DWORD displacement = 0;
    lineInfo.SizeOfStruct = sizeof(IMAGEHLP_LINE64);

    for (WORD i = 0; i < count; ++i) {
        DWORD64 addr = (DWORD64)(uintptr_t)frames[i];
        DWORD64 symDisp = 0;
        if (symReady && fnFromAddr(proc, addr, &symDisp, sym)) {
            if (fnGetLine && fnGetLine(proc, addr, &displacement, &lineInfo)) {
                fprintf(stderr, "  #%2u: 0x%llx in %s (%s:%lu)\n",
                        (unsigned)i, (unsigned long long)addr, sym->Name,
                        lineInfo.FileName ? lineInfo.FileName : "?", (unsigned long)lineInfo.LineNumber);
            } else {
                fprintf(stderr, "  #%2u: 0x%llx in %s + 0x%llx\n",
                        (unsigned)i, (unsigned long long)addr, sym->Name, (unsigned long long)symDisp);
            }
        } else {
            fprintf(stderr, "  #%2u: 0x%llx\n", (unsigned)i, (unsigned long long)addr);
        }
    }
    if (hDbg) {
        FreeLibrary(hDbg);
    }
#elif !defined(__EMSCRIPTEN__)
    void* frames[32];
    int count = backtrace(frames, 32);
    char** syms = backtrace_symbols(frames, count);
    fprintf(stderr, "Stack backtrace (%d frames):\n", count);
    for (int i = 1; i < count; ++i) {
        fprintf(stderr, "  #%2d: %s\n", i - 1, syms && syms[i] ? syms[i] : "?");
    }
    if (syms) free(syms);
#endif
    fflush(stderr);
}

#if defined(_WIN32)
static LONG WINAPI sph_unhandled_exception_filter(EXCEPTION_POINTERS* ex) {
    DWORD code = (ex && ex->ExceptionRecord) ? ex->ExceptionRecord->ExceptionCode : 0;
    fprintf(stderr, "\nfatal crash: unhandled SEH exception 0x%08lX\n", (unsigned long)code);
    sph_print_backtrace();
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#elif !defined(__EMSCRIPTEN__)
static void sph_posix_crash_handler(int sig) {
    fprintf(stderr, "\nfatal crash: signal %d\n", sig);
    sph_print_backtrace();
    fflush(stderr);
    _exit(128 + sig);
}
#endif

void sph_install_crash_handler(void) {
#if defined(_WIN32)
    SetUnhandledExceptionFilter(sph_unhandled_exception_filter);
#elif !defined(__EMSCRIPTEN__)
    signal(SIGSEGV, sph_posix_crash_handler);
    signal(SIGABRT, sph_posix_crash_handler);
#endif
}

void sph_panic(const char* msg) {
    const char* text = msg ? msg : "unknown error";
    if (g_test_recover_active) {
        snprintf(g_test_last_panic_msg, sizeof(g_test_last_panic_msg), "%s", text);
        if (!g_test_expect_panic) {
            fprintf(stderr, "panic: %s\n", text);
            fflush(stderr);
        }
        SPH_TEST_LONGJMP(g_test_recover_jmp);
    }
    fprintf(stderr, "panic: %s\n", text);
    sph_print_backtrace();
    fflush(stderr);
    abort();
}

void sph_trap_bounds(const char* file, int32_t line, int64_t index, int64_t len) {
    char msg[512];
    snprintf(msg, sizeof(msg), "index out of bounds: index %lld out of range for length %lld at %s:%d",
             (long long)index, (long long)len, file ? file : "<unknown>", (int)line);
    sph_panic(msg);
}

void sph_trap_null(const char* file, int32_t line) {
    char msg[512];
    snprintf(msg, sizeof(msg), "null pointer dereference at %s:%d",
             file ? file : "<unknown>", (int)line);
    sph_panic(msg);
}

const char* sph_test_last_panic(void) {
    return g_test_last_panic_msg;
}

int32_t sph_test_exec(const char* name, void (*fn)(void), int32_t should_panic) {
    g_test_last_panic_msg[0] = '\0';
    g_test_expect_panic = should_panic ? 1 : 0;
    g_test_recover_active = 1;
    int64_t t0 = sph_time_millis();
    int jumped = SPH_TEST_SETJMP(g_test_recover_jmp);
    if (jumped == 0) {
        if (fn) fn();
    }
    int64_t elapsed = sph_time_millis() - t0;
    g_test_recover_active = 0;
    g_test_expect_panic = 0;

    int passed = should_panic ? (jumped != 0) : (jumped == 0);
    if (passed) {
        printf("[PASS] %s (%lld ms)\n", name ? name : "<test>", (long long)elapsed);
    } else if (should_panic && jumped == 0) {
        printf("[FAIL] %s (%lld ms) - expected panic, but completed normally\n",
               name ? name : "<test>", (long long)elapsed);
    } else {
        printf("[FAIL] %s (%lld ms) - panicked: %s\n",
               name ? name : "<test>", (long long)elapsed, g_test_last_panic_msg);
    }
    fflush(stdout);
    return passed ? 1 : 0;
}

void sph_test_summary(int32_t total, int32_t passed, int32_t failed, int32_t ignored) {
    printf("test result: %s. %d passed; %d failed; %d ignored (total %d)\n",
           failed == 0 ? "ok" : "FAILED", passed, failed, ignored, total);
    fflush(stdout);
}

void* sph_result_create_ok(int64_t size, const void* val_ptr) {
    if (size < 0) sph_panic("sph_result_create_ok: negative size");
    if (size == 0) size = 8;
    size_t total = 0;
    if (!sph_checked_add_size(sizeof(sph_result), (size_t)size, &total)) {
        sph_panic("sph_result_create_ok: size overflow");
    }
    sph_result* res = (sph_result*)malloc(total);
    if (!res) {
        sph_panic("out of memory creating Result::Ok");
    }
    res->is_err = 0;
    res->_reserved = 0;
    if (val_ptr) {
        memcpy(res->payload, val_ptr, (size_t)size);
    } else {
        memset(res->payload, 0, (size_t)size);
    }
    return (void*)res;
}

void* sph_result_create_err(int64_t size, const void* err_ptr) {
    if (size < 0) sph_panic("sph_result_create_err: negative size");
    if (size == 0) size = 8;
    size_t total = 0;
    if (!sph_checked_add_size(sizeof(sph_result), (size_t)size, &total)) {
        sph_panic("sph_result_create_err: size overflow");
    }
    sph_result* res = (sph_result*)malloc(total);
    if (!res) {
        sph_panic("out of memory creating Result::Err");
    }
    res->is_err = 1;
    res->_reserved = 0;
    if (err_ptr) {
        memcpy(res->payload, err_ptr, (size_t)size);
    } else {
        memset(res->payload, 0, (size_t)size);
    }
    return (void*)res;
}

int32_t sph_result_is_ok(void* res_ptr) {
    if (!res_ptr) return 0;
    return ((sph_result*)res_ptr)->is_err == 0 ? 1 : 0;
}

int32_t sph_result_is_err(void* res_ptr) {
    if (!res_ptr) return 0;
    return ((sph_result*)res_ptr)->is_err != 0 ? 1 : 0;
}

void* sph_result_unwrap(void* res_ptr) {
    if (!res_ptr) {
        sph_panic("called Result::unwrap() on null pointer");
    }
    sph_result* res = (sph_result*)res_ptr;
    if (res->is_err != 0) {
        sph_panic("called Result::unwrap() on an Err value");
    }
    return (void*)res->payload;
}

void sph_result_destroy(void* res_ptr) {
    if (res_ptr) {
        free(res_ptr);
    }
}


// =========================================================================
// SIMD & Hardware Vector Acceleration
// =========================================================================

// =========================================================================
// Milestone 11C: SIMD (Single Instruction, Multiple Data) & CPU Feature Detection
// =========================================================================

static void sph_get_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* eax, uint32_t* ebx, uint32_t* ecx, uint32_t* edx) {
#if defined(_MSC_VER)
    int info[4];
    __cpuidex(info, (int)leaf, (int)subleaf);
    *eax = (uint32_t)info[0]; *ebx = (uint32_t)info[1]; *ecx = (uint32_t)info[2]; *edx = (uint32_t)info[3];
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    __cpuid_count(leaf, subleaf, *eax, *ebx, *ecx, *edx);
#else
    (void)leaf;
    (void)subleaf;
    *eax = *ebx = *ecx = *edx = 0;
#endif
}

int32_t sph_simd_has_sse(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return 1;
#else
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return (edx & (1u << 25)) != 0 ? 1 : 0;
#endif
}

int32_t sph_simd_has_sse2(void) {
#if defined(__x86_64__) || defined(_M_X64)
    return 1;
#else
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return (edx & (1u << 26)) != 0 ? 1 : 0;
#endif
}

int32_t sph_simd_has_sse3(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return (ecx & (1u << 0)) != 0 ? 1 : 0;
}

int32_t sph_simd_has_sse41(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return (ecx & (1u << 19)) != 0 ? 1 : 0;
}

int32_t sph_simd_has_avx(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(1, 0, &eax, &ebx, &ecx, &edx);
    return (ecx & (1u << 28)) != 0 ? 1 : 0;
}

int32_t sph_simd_has_avx2(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    sph_get_cpuid(7, 0, &eax, &ebx, &ecx, &edx);
    return (ebx & (1u << 5)) != 0 ? 1 : 0;
}

int32_t sph_simd_has_neon(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return 1;
#else
    return 0;
#endif
}

// -------------------------------------------------------------------------
// f32x4 Vector Operations
// -------------------------------------------------------------------------

void sph_simd_f32x4_construct(sph_f32x4* out, float x, float y, float z, float w) {
    if (!out) return;
    out->f[0] = x; out->f[1] = y; out->f[2] = z; out->f[3] = w;
}

void sph_simd_f32x4_splat(sph_f32x4* out, float val) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_set1_ps(val));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = val;
#endif
}

void sph_simd_f32x4_zero(sph_f32x4* out) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_setzero_ps());
#else
    for (int i = 0; i < 4; ++i) out->f[i] = 0.0f;
#endif
}

void sph_simd_f32x4_load(sph_f32x4* out, const float* ptr) {
    if (!out || !ptr) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_loadu_ps(ptr));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = ptr[i];
#endif
}

void sph_simd_f32x4_store(float* ptr, const sph_f32x4* vec) {
    if (!ptr || !vec) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(ptr, _mm_loadu_ps(vec->f));
#else
    for (int i = 0; i < 4; ++i) ptr[i] = vec->f[i];
#endif
}

float sph_simd_f32x4_get(const sph_f32x4* vec, int32_t index) {
    if (!vec || index < 0 || index >= 4) return 0.0f;
    return vec->f[index];
}

void sph_simd_f32x4_set(sph_f32x4* vec, int32_t index, float val) {
    if (!vec || index < 0 || index >= 4) return;
    vec->f[index] = val;
}

void sph_simd_f32x4_add(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_add_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = a->f[i] + b->f[i];
#endif
}

void sph_simd_f32x4_sub(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_sub_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = a->f[i] - b->f[i];
#endif
}

void sph_simd_f32x4_mul(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_mul_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = a->f[i] * b->f[i];
#endif
}

void sph_simd_f32x4_div(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_div_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = b->f[i] != 0.0f ? a->f[i] / b->f[i] : 0.0f;
#endif
}

void sph_simd_f32x4_sqrt(sph_f32x4* out, const sph_f32x4* vec) {
    if (!out || !vec) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_sqrt_ps(_mm_loadu_ps(vec->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = sqrtf(vec->f[i]);
#endif
}

void sph_simd_f32x4_abs(sph_f32x4* out, const sph_f32x4* vec) {
    if (!out || !vec) return;
    for (int i = 0; i < 4; ++i) out->f[i] = fabsf(vec->f[i]);
}

void sph_simd_f32x4_min(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_min_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = a->f[i] < b->f[i] ? a->f[i] : b->f[i];
#endif
}

void sph_simd_f32x4_max(sph_f32x4* out, const sph_f32x4* a, const sph_f32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    _mm_storeu_ps(out->f, _mm_max_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
#else
    for (int i = 0; i < 4; ++i) out->f[i] = a->f[i] > b->f[i] ? a->f[i] : b->f[i];
#endif
}

float sph_simd_f32x4_sum(const sph_f32x4* vec) {
    if (!vec) return 0.0f;
    return vec->f[0] + vec->f[1] + vec->f[2] + vec->f[3];
}

float sph_simd_f32x4_dot(const sph_f32x4* a, const sph_f32x4* b) {
    if (!a || !b) return 0.0f;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE__))
    sph_f32x4 m;
    _mm_storeu_ps(m.f, _mm_mul_ps(_mm_loadu_ps(a->f), _mm_loadu_ps(b->f)));
    return m.f[0] + m.f[1] + m.f[2] + m.f[3];
#else
    return a->f[0]*b->f[0] + a->f[1]*b->f[1] + a->f[2]*b->f[2] + a->f[3]*b->f[3];
#endif
}

char* sph_simd_f32x4_to_string(const sph_f32x4* vec) {
    char buf[128];
    if (!vec) return strdup("f32x4(0, 0, 0, 0)");
    snprintf(buf, sizeof(buf), "f32x4(%g, %g, %g, %g)", (double)vec->f[0], (double)vec->f[1], (double)vec->f[2], (double)vec->f[3]);
    return strdup(buf);
}

void sph_println_f32x4(const sph_f32x4* vec) {
    if (!vec) { printf("f32x4(0, 0, 0, 0)\n"); return; }
    printf("f32x4(%g, %g, %g, %g)\n", (double)vec->f[0], (double)vec->f[1], (double)vec->f[2], (double)vec->f[3]);
}

// -------------------------------------------------------------------------
// i32x4 Vector Operations
// -------------------------------------------------------------------------

void sph_simd_i32x4_construct(sph_i32x4* out, int32_t x, int32_t y, int32_t z, int32_t w) {
    if (!out) return;
    out->i[0] = x; out->i[1] = y; out->i[2] = z; out->i[3] = w;
}

void sph_simd_i32x4_splat(sph_i32x4* out, int32_t val) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->i, _mm_set1_epi32(val));
#else
    for (int i = 0; i < 4; ++i) out->i[i] = val;
#endif
}

void sph_simd_i32x4_zero(sph_i32x4* out) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->i, _mm_setzero_si128());
#else
    for (int i = 0; i < 4; ++i) out->i[i] = 0;
#endif
}

void sph_simd_i32x4_load(sph_i32x4* out, const int32_t* ptr) {
    if (!out || !ptr) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->i, _mm_loadu_si128((const __m128i*)ptr));
#else
    for (int i = 0; i < 4; ++i) out->i[i] = ptr[i];
#endif
}

void sph_simd_i32x4_store(int32_t* ptr, const sph_i32x4* vec) {
    if (!ptr || !vec) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)ptr, _mm_loadu_si128((const __m128i*)vec->i));
#else
    for (int i = 0; i < 4; ++i) ptr[i] = vec->i[i];
#endif
}

int32_t sph_simd_i32x4_get(const sph_i32x4* vec, int32_t index) {
    if (!vec || index < 0 || index >= 4) return 0;
    return vec->i[index];
}

void sph_simd_i32x4_set(sph_i32x4* vec, int32_t index, int32_t val) {
    if (!vec || index < 0 || index >= 4) return;
    vec->i[index] = val;
}

void sph_simd_i32x4_add(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->i, _mm_add_epi32(_mm_loadu_si128((const __m128i*)a->i), _mm_loadu_si128((const __m128i*)b->i)));
#else
    for (int i = 0; i < 4; ++i) out->i[i] = a->i[i] + b->i[i];
#endif
}

void sph_simd_i32x4_sub(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->i, _mm_sub_epi32(_mm_loadu_si128((const __m128i*)a->i), _mm_loadu_si128((const __m128i*)b->i)));
#else
    for (int i = 0; i < 4; ++i) out->i[i] = a->i[i] - b->i[i];
#endif
}

void sph_simd_i32x4_mul(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
    for (int i = 0; i < 4; ++i) out->i[i] = a->i[i] * b->i[i];
}

void sph_simd_i32x4_div(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
    for (int i = 0; i < 4; ++i) out->i[i] = b->i[i] != 0 ? a->i[i] / b->i[i] : 0;
}

void sph_simd_i32x4_abs(sph_i32x4* out, const sph_i32x4* vec) {
    if (!out || !vec) return;
    for (int i = 0; i < 4; ++i) out->i[i] = vec->i[i] < 0 ? -vec->i[i] : vec->i[i];
}

void sph_simd_i32x4_min(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
    for (int i = 0; i < 4; ++i) out->i[i] = a->i[i] < b->i[i] ? a->i[i] : b->i[i];
}

void sph_simd_i32x4_max(sph_i32x4* out, const sph_i32x4* a, const sph_i32x4* b) {
    if (!out || !a || !b) return;
    for (int i = 0; i < 4; ++i) out->i[i] = a->i[i] > b->i[i] ? a->i[i] : b->i[i];
}

int32_t sph_simd_i32x4_sum(const sph_i32x4* vec) {
    if (!vec) return 0;
    return vec->i[0] + vec->i[1] + vec->i[2] + vec->i[3];
}

int32_t sph_simd_i32x4_dot(const sph_i32x4* a, const sph_i32x4* b) {
    if (!a || !b) return 0;
    return a->i[0]*b->i[0] + a->i[1]*b->i[1] + a->i[2]*b->i[2] + a->i[3]*b->i[3];
}

char* sph_simd_i32x4_to_string(const sph_i32x4* vec) {
    char buf[128];
    if (!vec) return strdup("i32x4(0, 0, 0, 0)");
    snprintf(buf, sizeof(buf), "i32x4(%d, %d, %d, %d)", vec->i[0], vec->i[1], vec->i[2], vec->i[3]);
    return strdup(buf);
}

void sph_println_i32x4(const sph_i32x4* vec) {
    if (!vec) { printf("i32x4(0, 0, 0, 0)\n"); return; }
    printf("i32x4(%d, %d, %d, %d)\n", vec->i[0], vec->i[1], vec->i[2], vec->i[3]);
}

// -------------------------------------------------------------------------
// f64x2 Vector Operations
// -------------------------------------------------------------------------

void sph_simd_f64x2_construct(sph_f64x2* out, double x, double y) {
    if (!out) return;
    out->d[0] = x; out->d[1] = y;
}

void sph_simd_f64x2_splat(sph_f64x2* out, double val) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_set1_pd(val));
#else
    out->d[0] = val; out->d[1] = val;
#endif
}

void sph_simd_f64x2_zero(sph_f64x2* out) {
    if (!out) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_setzero_pd());
#else
    out->d[0] = 0.0; out->d[1] = 0.0;
#endif
}

void sph_simd_f64x2_load(sph_f64x2* out, const double* ptr) {
    if (!out || !ptr) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_loadu_pd(ptr));
#else
    out->d[0] = ptr[0]; out->d[1] = ptr[1];
#endif
}

void sph_simd_f64x2_store(double* ptr, const sph_f64x2* vec) {
    if (!ptr || !vec) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(ptr, _mm_loadu_pd(vec->d));
#else
    ptr[0] = vec->d[0]; ptr[1] = vec->d[1];
#endif
}

double sph_simd_f64x2_get(const sph_f64x2* vec, int32_t index) {
    if (!vec || index < 0 || index >= 2) return 0.0;
    return vec->d[index];
}

void sph_simd_f64x2_set(sph_f64x2* vec, int32_t index, double val) {
    if (!vec || index < 0 || index >= 2) return;
    vec->d[index] = val;
}

void sph_simd_f64x2_add(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_add_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = a->d[0] + b->d[0]; out->d[1] = a->d[1] + b->d[1];
#endif
}

void sph_simd_f64x2_sub(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_sub_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = a->d[0] - b->d[0]; out->d[1] = a->d[1] - b->d[1];
#endif
}

void sph_simd_f64x2_mul(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_mul_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = a->d[0] * b->d[0]; out->d[1] = a->d[1] * b->d[1];
#endif
}

void sph_simd_f64x2_div(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_div_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = b->d[0] != 0.0 ? a->d[0] / b->d[0] : 0.0;
    out->d[1] = b->d[1] != 0.0 ? a->d[1] / b->d[1] : 0.0;
#endif
}

void sph_simd_f64x2_sqrt(sph_f64x2* out, const sph_f64x2* vec) {
    if (!out || !vec) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_sqrt_pd(_mm_loadu_pd(vec->d)));
#else
    out->d[0] = sqrt(vec->d[0]); out->d[1] = sqrt(vec->d[1]);
#endif
}

void sph_simd_f64x2_abs(sph_f64x2* out, const sph_f64x2* vec) {
    if (!out || !vec) return;
    out->d[0] = fabs(vec->d[0]); out->d[1] = fabs(vec->d[1]);
}

void sph_simd_f64x2_min(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_min_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = a->d[0] < b->d[0] ? a->d[0] : b->d[0];
    out->d[1] = a->d[1] < b->d[1] ? a->d[1] : b->d[1];
#endif
}

void sph_simd_f64x2_max(sph_f64x2* out, const sph_f64x2* a, const sph_f64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_pd(out->d, _mm_max_pd(_mm_loadu_pd(a->d), _mm_loadu_pd(b->d)));
#else
    out->d[0] = a->d[0] > b->d[0] ? a->d[0] : b->d[0];
    out->d[1] = a->d[1] > b->d[1] ? a->d[1] : b->d[1];
#endif
}

double sph_simd_f64x2_sum(const sph_f64x2* vec) {
    if (!vec) return 0.0;
    return vec->d[0] + vec->d[1];
}

double sph_simd_f64x2_dot(const sph_f64x2* a, const sph_f64x2* b) {
    if (!a || !b) return 0.0;
    return a->d[0]*b->d[0] + a->d[1]*b->d[1];
}

char* sph_simd_f64x2_to_string(const sph_f64x2* vec) {
    char buf[128];
    if (!vec) return strdup("f64x2(0, 0)");
    snprintf(buf, sizeof(buf), "f64x2(%g, %g)", vec->d[0], vec->d[1]);
    return strdup(buf);
}

void sph_println_f64x2(const sph_f64x2* vec) {
    if (!vec) { printf("f64x2(0, 0)\n"); return; }
    printf("f64x2(%g, %g)\n", vec->d[0], vec->d[1]);
}

// -------------------------------------------------------------------------
// i64x2 Vector Operations
// -------------------------------------------------------------------------

void sph_simd_i64x2_construct(sph_i64x2* out, int64_t x, int64_t y) {
    if (!out) return;
    out->l[0] = x; out->l[1] = y;
}

void sph_simd_i64x2_splat(sph_i64x2* out, int64_t val) {
    if (!out) return;
    out->l[0] = val; out->l[1] = val;
}

void sph_simd_i64x2_zero(sph_i64x2* out) {
    if (!out) return;
    out->l[0] = 0; out->l[1] = 0;
}

void sph_simd_i64x2_load(sph_i64x2* out, const int64_t* ptr) {
    if (!out || !ptr) return;
    out->l[0] = ptr[0]; out->l[1] = ptr[1];
}

void sph_simd_i64x2_store(int64_t* ptr, const sph_i64x2* vec) {
    if (!ptr || !vec) return;
    ptr[0] = vec->l[0]; ptr[1] = vec->l[1];
}

int64_t sph_simd_i64x2_get(const sph_i64x2* vec, int32_t index) {
    if (!vec || index < 0 || index >= 2) return 0;
    return vec->l[index];
}

void sph_simd_i64x2_set(sph_i64x2* vec, int32_t index, int64_t val) {
    if (!vec || index < 0 || index >= 2) return;
    vec->l[index] = val;
}

void sph_simd_i64x2_add(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->l, _mm_add_epi64(_mm_loadu_si128((const __m128i*)a->l), _mm_loadu_si128((const __m128i*)b->l)));
#else
    out->l[0] = a->l[0] + b->l[0]; out->l[1] = a->l[1] + b->l[1];
#endif
}

void sph_simd_i64x2_sub(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
#if (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
    _mm_storeu_si128((__m128i*)out->l, _mm_sub_epi64(_mm_loadu_si128((const __m128i*)a->l), _mm_loadu_si128((const __m128i*)b->l)));
#else
    out->l[0] = a->l[0] - b->l[0]; out->l[1] = a->l[1] - b->l[1];
#endif
}

void sph_simd_i64x2_mul(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
    out->l[0] = a->l[0] * b->l[0]; out->l[1] = a->l[1] * b->l[1];
}

void sph_simd_i64x2_div(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
    out->l[0] = b->l[0] != 0 ? a->l[0] / b->l[0] : 0;
    out->l[1] = b->l[1] != 0 ? a->l[1] / b->l[1] : 0;
}

void sph_simd_i64x2_abs(sph_i64x2* out, const sph_i64x2* vec) {
    if (!out || !vec) return;
    out->l[0] = vec->l[0] < 0 ? -vec->l[0] : vec->l[0];
    out->l[1] = vec->l[1] < 0 ? -vec->l[1] : vec->l[1];
}

void sph_simd_i64x2_min(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
    out->l[0] = a->l[0] < b->l[0] ? a->l[0] : b->l[0];
    out->l[1] = a->l[1] < b->l[1] ? a->l[1] : b->l[1];
}

void sph_simd_i64x2_max(sph_i64x2* out, const sph_i64x2* a, const sph_i64x2* b) {
    if (!out || !a || !b) return;
    out->l[0] = a->l[0] > b->l[0] ? a->l[0] : b->l[0];
    out->l[1] = a->l[1] > b->l[1] ? a->l[1] : b->l[1];
}

int64_t sph_simd_i64x2_sum(const sph_i64x2* vec) {
    if (!vec) return 0;
    return vec->l[0] + vec->l[1];
}

int64_t sph_simd_i64x2_dot(const sph_i64x2* a, const sph_i64x2* b) {
    if (!a || !b) return 0;
    return a->l[0]*b->l[0] + a->l[1]*b->l[1];
}

char* sph_simd_i64x2_to_string(const sph_i64x2* vec) {
    char buf[128];
    if (!vec) return strdup("i64x2(0, 0)");
    snprintf(buf, sizeof(buf), "i64x2(%lld, %lld)", (long long)vec->l[0], (long long)vec->l[1]);
    return strdup(buf);
}

void sph_println_i64x2(const sph_i64x2* vec) {
    if (!vec) { printf("i64x2(0, 0)\n"); return; }
    printf("i64x2(%lld, %lld)\n", (long long)vec->l[0], (long long)vec->l[1]);
}

// ============================================================================
// Binary Buffer (ByteBuffer) Implementation
// ============================================================================

sph_byte_buffer* sph_buffer_alloc(int64_t capacity) {
    if (capacity < 0) capacity = 0;
    int64_t cap = capacity > 16 ? capacity : 16;
    if ((uint64_t)cap > (uint64_t)SIZE_MAX) {
        sph_panic("sph_buffer_alloc: capacity overflow");
    }
    sph_aux_account_sized_reserve(cap);
    sph_byte_buffer* buf = (sph_byte_buffer*)malloc(sizeof(sph_byte_buffer));
    if (!buf) {
        sph_aux_account_sized_release(cap);
        return NULL;
    }
    buf->data = (uint8_t*)calloc((size_t)cap, 1);
    if (!buf->data) {
        sph_aux_account_sized_release(cap);
        free(buf);
        return NULL;
    }
    buf->len = capacity;
    buf->cap = cap;
    sph_aux_account_alloc(cap);
    return buf;
}

sph_byte_buffer* sph_buffer_from_raw(const uint8_t* ptr, int64_t len) {
    if (len < 0) len = 0;
    int64_t cap = len > 16 ? len : 16;
    if ((uint64_t)cap > (uint64_t)SIZE_MAX) {
        sph_panic("sph_buffer_from_raw: capacity overflow");
    }
    sph_aux_account_sized_reserve(cap);
    sph_byte_buffer* buf = (sph_byte_buffer*)malloc(sizeof(sph_byte_buffer));
    if (!buf) {
        sph_aux_account_sized_release(cap);
        return NULL;
    }
    buf->data = (uint8_t*)calloc((size_t)cap, 1);
    if (!buf->data) {
        sph_aux_account_sized_release(cap);
        free(buf);
        return NULL;
    }
    buf->len = len;
    buf->cap = cap;
    sph_aux_account_alloc(cap);
    if (ptr && len > 0) {
        memcpy(buf->data, ptr, (size_t)len);
    }
    return buf;
}

int64_t sph_buffer_len(const sph_byte_buffer* buf) {
    return buf ? buf->len : 0;
}

int64_t sph_buffer_cap(const sph_byte_buffer* buf) {
    return buf ? buf->cap : 0;
}

uint8_t* sph_buffer_ptr(sph_byte_buffer* buf) {
    return buf ? buf->data : NULL;
}

uint8_t sph_buffer_get_u8(const sph_byte_buffer* buf, int64_t offset) {
    if (!buf || !buf->data || offset < 0 || offset >= buf->len) return 0;
    return buf->data[offset];
}

void sph_buffer_set_u8(sph_byte_buffer* buf, int64_t offset, uint8_t val) {
    if (!buf || !buf->data || offset < 0 || offset >= buf->len) return;
    buf->data[offset] = val;
}

uint16_t sph_buffer_get_u16_le(const sph_byte_buffer* buf, int64_t offset) {
    if (!buf || !buf->data || offset < 0 || offset > buf->len - 2) return 0;
    return (uint16_t)(buf->data[offset] | ((uint16_t)buf->data[offset + 1] << 8));
}

void sph_buffer_set_u16_le(sph_byte_buffer* buf, int64_t offset, uint16_t val) {
    if (!buf || !buf->data || offset < 0 || offset > buf->len - 2) return;
    buf->data[offset] = (uint8_t)(val & 0xFF);
    buf->data[offset + 1] = (uint8_t)((val >> 8) & 0xFF);
}

uint32_t sph_buffer_get_u32_le(const sph_byte_buffer* buf, int64_t offset) {
    if (!buf || !buf->data || offset < 0 || offset > buf->len - 4) return 0;
    return (uint32_t)buf->data[offset] |
           ((uint32_t)buf->data[offset + 1] << 8) |
           ((uint32_t)buf->data[offset + 2] << 16) |
           ((uint32_t)buf->data[offset + 3] << 24);
}

void sph_buffer_set_u32_le(sph_byte_buffer* buf, int64_t offset, uint32_t val) {
    if (!buf || !buf->data || offset < 0 || offset > buf->len - 4) return;
    buf->data[offset] = (uint8_t)(val & 0xFF);
    buf->data[offset + 1] = (uint8_t)((val >> 8) & 0xFF);
    buf->data[offset + 2] = (uint8_t)((val >> 16) & 0xFF);
    buf->data[offset + 3] = (uint8_t)((val >> 24) & 0xFF);
}

void sph_buffer_append(sph_byte_buffer* buf, const uint8_t* src, int64_t len) {
    if (!buf || !src || len <= 0) return;
    if (len > INT64_MAX - buf->len) sph_panic("sph_buffer_append: length overflow");
    int64_t needed = buf->len + len;
    if (needed > buf->cap) {
        int64_t new_cap = (buf->cap <= INT64_MAX / 2) ? (buf->cap * 2) : needed;
        if (new_cap < needed) new_cap = needed;
        if ((uint64_t)new_cap > (uint64_t)SIZE_MAX) sph_panic("sph_buffer_append: capacity overflow");
        int64_t delta = (new_cap > buf->cap) ? (new_cap - buf->cap) : 0;
        sph_aux_account_sized_reserve(delta);
        uint8_t* new_data = (uint8_t*)realloc(buf->data, (size_t)new_cap);
        if (!new_data) {
            sph_aux_account_sized_release(delta);
            sph_panic("sph_buffer_append: out of memory");
        }
        sph_aux_account_alloc(delta);
        buf->data = new_data;
        buf->cap = new_cap;
    }
    memcpy(buf->data + buf->len, src, (size_t)len);
    buf->len += len;
}

void sph_buffer_write(sph_byte_buffer* buf, int64_t offset, const void* src, int64_t count) {
    if (!buf || !src || count <= 0 || offset < 0) return;
    if (count > INT64_MAX - offset) sph_panic("sph_buffer_write: length overflow");
    int64_t needed = offset + count;
    if (needed > buf->cap) {
        int64_t new_cap = (buf->cap <= INT64_MAX / 2) ? (buf->cap * 2) : needed;
        if (new_cap < needed) new_cap = needed;
        if ((uint64_t)new_cap > (uint64_t)SIZE_MAX) sph_panic("sph_buffer_write: capacity overflow");
        int64_t delta = (new_cap > buf->cap) ? (new_cap - buf->cap) : 0;
        sph_aux_account_sized_reserve(delta);
        uint8_t* new_data = (uint8_t*)realloc(buf->data, (size_t)new_cap);
        if (!new_data) {
            sph_aux_account_sized_release(delta);
            sph_panic("sph_buffer_write: out of memory");
        }
        sph_aux_account_alloc(delta);
        buf->data = new_data;
        buf->cap = new_cap;
    }
    memcpy(buf->data + offset, src, (size_t)count);
    if (needed > buf->len) {
        buf->len = needed;
    }
}

void sph_buffer_read(const sph_byte_buffer* buf, int64_t offset, void* dst, int64_t count) {
    if (!buf || !buf->data || !dst || count <= 0 || offset < 0 || offset >= buf->len) return;
    int64_t avail = buf->len - offset;
    int64_t to_read = count < avail ? count : avail;
    memcpy(dst, buf->data + offset, (size_t)to_read);
}

sph_byte_buffer* sph_buffer_slice(const sph_byte_buffer* buf, int64_t start, int64_t len) {
    if (!buf || !buf->data || start < 0 || len <= 0 || start >= buf->len) {
        return sph_buffer_alloc(0);
    }
    int64_t avail = buf->len - start;
    if (len > avail) {
        len = avail;
    }
    return sph_buffer_from_raw(buf->data + start, len);
}

void sph_buffer_free(sph_byte_buffer* buf) {
    if (!buf) return;
    if (buf->data) {
        sph_aux_account_sized_release(buf->cap);
        sph_aux_account_free();
        free(buf->data);
        buf->data = NULL;
    }
    free(buf);
}



