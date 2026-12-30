#include "compat.h"
#include "../core/core.h"
#include "../core/siphash.h"
#include "../pal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <ctype.h>

_Static_assert(sizeof(((sph_exception_frame*)0)->env) >= sizeof(jmp_buf),
               "sph_exception_frame.env must fit platform jmp_buf");

// PHP Compatibility Subsystem: Dynamic Values (sph_value)

/* Lock-free 64-bit high-bit pointer tagging for dynamic int61 and bool scalars
   (safe against any user-space .rodata / heap / stack pointer since user-space bit 63 == 0),
   combined with a 16-shard lock-stripped pointer registry for heap sph_value* objects. */
#if defined(UINTPTR_MAX) && defined(UINT64_MAX) && (UINTPTR_MAX == UINT64_MAX)
#define SPH_HAS_TAGGED_VALUES 1
#define SPH_TAG_TOP_MASK UINT64_C(0xE000000000000000)
#define SPH_TAG_INT      UINT64_C(0x8000000000000000)
#define SPH_TAG_BOOL     UINT64_C(0xC000000000000000)
#define SPH_TAG_NULL     UINT64_C(0xE000000000000000)
#define SPH_I61_MIN      (-(INT64_C(1) << 60))
#define SPH_I61_MAX      ((INT64_C(1) << 60) - 1)
#else
#define SPH_HAS_TAGGED_VALUES 0
#endif

#define SPH_VAL_STR_INLINE 1

#define SPH_VAL_EMPTY     ((uintptr_t)0)
#define SPH_VAL_TOMBSTONE ((uintptr_t)1)
#define SPH_VAL_SHARDS    16

typedef struct {
    uintptr_t* slots;
    size_t cap;
    size_t count;
    size_t used;
    volatile int lock;
} sph_val_shard;

static sph_val_shard g_sph_val_shards[SPH_VAL_SHARDS];

static inline size_t sph_val_shard_index(uintptr_t key) {
    return (size_t)(((key >> 5) ^ (key >> 13)) & (SPH_VAL_SHARDS - 1));
}

static inline void sph_val_shard_lock(sph_val_shard* sh) {
    while (__atomic_exchange_n(&sh->lock, 1, __ATOMIC_ACQUIRE) != 0) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
}

static inline void sph_val_shard_unlock(sph_val_shard* sh) {
    __atomic_store_n(&sh->lock, 0, __ATOMIC_RELEASE);
}

static inline size_t sph_val_hash(uintptr_t k, size_t mask) {
    uint64_t x = (uint64_t)k;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x ^= (x >> 31);
    return (size_t)x & mask;
}

static void sph_val_shard_rehash(sph_val_shard* sh, size_t new_cap) {
    uintptr_t* next = (uintptr_t*)calloc(new_cap, sizeof(uintptr_t));
    if (!next) sph_panic("out of memory growing dynamic value registry");
    size_t mask = new_cap - 1;
    if (sh->slots) {
        for (size_t i = 0; i < sh->cap; ++i) {
            uintptr_t cur = sh->slots[i];
            if (cur > SPH_VAL_TOMBSTONE) {
                size_t idx = sph_val_hash(cur, mask);
                while (next[idx] != SPH_VAL_EMPTY) {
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

static void sph_val_registry_add(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key <= SPH_VAL_TOMBSTONE) return;
    sph_val_shard* sh = &g_sph_val_shards[sph_val_shard_index(key)];
    sph_val_shard_lock(sh);
    if (!sh->slots) {
        sph_val_shard_rehash(sh, 128);
    } else if ((sh->used + 1) * 2 >= sh->cap) {
        size_t next_cap = (sh->count * 4 >= sh->cap) ? (sh->cap * 2) : sh->cap;
        sph_val_shard_rehash(sh, next_cap);
    }
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_val_hash(key, mask);
        size_t first_tomb = (size_t)-1;
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == key) {
                sph_val_shard_unlock(sh);
                return;
            }
            if (cur == SPH_VAL_TOMBSTONE && first_tomb == (size_t)-1) {
                first_tomb = idx;
            } else if (cur == SPH_VAL_EMPTY) {
                size_t dst = (first_tomb != (size_t)-1) ? first_tomb : idx;
                if (sh->slots[dst] == SPH_VAL_EMPTY) {
                    sh->used++;
                }
                sh->slots[dst] = key;
                sh->count++;
                sph_val_shard_unlock(sh);
                return;
            }
            idx = (idx + 1) & mask;
        }
        if (first_tomb != (size_t)-1) {
            sh->slots[first_tomb] = key;
            sh->count++;
        }
    }
    sph_val_shard_unlock(sh);
}

static int sph_val_registry_remove(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key < 4096u || (key & 3u) != 0u) return 0;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)key & UINT64_C(0x8000000000000000)) != 0) return 0;
#endif
    sph_val_shard* sh = &g_sph_val_shards[sph_val_shard_index(key)];
    sph_val_shard_lock(sh);
    int removed = 0;
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_val_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == key) {
                sh->slots[idx] = SPH_VAL_TOMBSTONE;
                if (sh->count > 0) sh->count--;
                removed = 1;
                break;
            }
            if (cur == SPH_VAL_EMPTY) break;
            idx = (idx + 1) & mask;
        }
    }
    sph_val_shard_unlock(sh);
    return removed;
}

static inline int sph_try_decode_tagged(const void* ptr, sph_value* out_tmp) {
#if SPH_HAS_TAGGED_VALUES
    uint64_t raw = (uint64_t)(uintptr_t)ptr;
    if ((raw & UINT64_C(0x8000000000000000)) == 0) return 0;
    uint64_t tag = raw & SPH_TAG_TOP_MASK;
    if (tag == SPH_TAG_INT) {
        uint64_t payload = raw & UINT64_C(0x1FFFFFFFFFFFFFFF);
        out_tmp->type = SPH_TYPE_INT;
        out_tmp->_reserved = 0;
        out_tmp->data.i = (payload < (UINT64_C(1) << 60))
            ? (int64_t)payload
            : -(int64_t)(UINT64_C(0x2000000000000000) - payload);
        return 1;
    }
    if (tag == SPH_TAG_BOOL) {
        out_tmp->type = SPH_TYPE_BOOL;
        out_tmp->_reserved = 0;
        out_tmp->data.b = (raw & 1ULL) ? 1 : 0;
        return 1;
    }
    if (tag == SPH_TAG_NULL) {
        out_tmp->type = SPH_TYPE_NULL;
        out_tmp->_reserved = 0;
        out_tmp->data.i = 0;
        return 1;
    }
#else
    (void)ptr; (void)out_tmp;
#endif
    return 0;
}

static inline const char* sph_val_str_ptr(const sph_value* v) {
    if (!v || v->type != SPH_TYPE_STRING) return "";
    if (v->_reserved == SPH_VAL_STR_INLINE) return v->data.sso;
    return v->data.s ? v->data.s : "";
}

static inline int64_t sph_safe_float_to_i64(double d) {
    if (isnan(d) || isinf(d)) return 0;
    if (d >= 9223372036854775808.0) return INT64_MAX;
    if (d < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)d;
}

typedef enum {
    SPH_HND_NONE = 0,
    SPH_HND_ARRAY = 1,
    SPH_HND_OBJECT = 2,
    SPH_HND_PDO = 3,
    SPH_HND_STMT = 4,
    SPH_HND_CURL = 5
} sph_handle_kind;

typedef struct {
    uintptr_t key;
    uint32_t kind;
} sph_handle_slot;

typedef struct {
    sph_handle_slot* slots;
    size_t cap;
    size_t count;
    size_t used;
    volatile int lock;
} sph_handle_shard;

static sph_handle_shard g_sph_handle_shards[SPH_VAL_SHARDS];

static void sph_handle_shard_lock(sph_handle_shard* sh) {
    while (__atomic_exchange_n(&sh->lock, 1, __ATOMIC_ACQUIRE) != 0) {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
}

static void sph_handle_shard_unlock(sph_handle_shard* sh) {
    __atomic_store_n(&sh->lock, 0, __ATOMIC_RELEASE);
}

static void sph_handle_shard_rehash(sph_handle_shard* sh, size_t new_cap) {
    sph_handle_slot* next = (sph_handle_slot*)calloc(new_cap, sizeof(sph_handle_slot));
    if (!next) sph_panic("out of memory growing compat handle registry");
    size_t mask = new_cap - 1;
    if (sh->slots) {
        for (size_t i = 0; i < sh->cap; ++i) {
            uintptr_t cur = sh->slots[i].key;
            if (cur > SPH_VAL_TOMBSTONE) {
                size_t idx = sph_val_hash(cur, mask);
                while (next[idx].key != SPH_VAL_EMPTY) idx = (idx + 1) & mask;
                next[idx] = sh->slots[i];
            }
        }
        free(sh->slots);
    }
    sh->slots = next;
    sh->cap = new_cap;
    sh->used = sh->count;
}

static void sph_handle_registry_add(const void* ptr, sph_handle_kind kind) {
    uintptr_t key = (uintptr_t)ptr;
    if (key <= SPH_VAL_TOMBSTONE) return;
    sph_handle_shard* sh = &g_sph_handle_shards[sph_val_shard_index(key)];
    sph_handle_shard_lock(sh);
    if (!sh->slots) sph_handle_shard_rehash(sh, 64);
    else if ((sh->used + 1) * 2 >= sh->cap) {
        size_t next_cap = (sh->count * 4 >= sh->cap) ? (sh->cap * 2) : sh->cap;
        sph_handle_shard_rehash(sh, next_cap);
    }
    size_t mask = sh->cap - 1;
    size_t idx = sph_val_hash(key, mask);
    size_t first_tomb = (size_t)-1;
    for (size_t step = 0; step < sh->cap; ++step) {
        uintptr_t cur = sh->slots[idx].key;
        if (cur == key) {
            sh->slots[idx].kind = (uint32_t)kind;
            sph_handle_shard_unlock(sh);
            return;
        }
        if (cur == SPH_VAL_TOMBSTONE && first_tomb == (size_t)-1) first_tomb = idx;
        else if (cur == SPH_VAL_EMPTY) {
            size_t dst = (first_tomb != (size_t)-1) ? first_tomb : idx;
            if (sh->slots[dst].key == SPH_VAL_EMPTY) sh->used++;
            sh->slots[dst].key = key;
            sh->slots[dst].kind = (uint32_t)kind;
            sh->count++;
            sph_handle_shard_unlock(sh);
            return;
        }
        idx = (idx + 1) & mask;
    }
    sph_handle_shard_unlock(sh);
}

static int sph_handle_registry_has(const void* ptr, sph_handle_kind kind) {
    uintptr_t key = (uintptr_t)ptr;
    if (key < 4096u || (key & 3u) != 0u) return 0;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)key & UINT64_C(0x8000000000000000)) != 0) return 0;
#endif
    sph_handle_shard* sh = &g_sph_handle_shards[sph_val_shard_index(key)];
    sph_handle_shard_lock(sh);
    int found = 0;
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_val_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx].key;
            if (cur == key) {
                found = (sh->slots[idx].kind == (uint32_t)kind);
                break;
            }
            if (cur == SPH_VAL_EMPTY) break;
            idx = (idx + 1) & mask;
        }
    }
    sph_handle_shard_unlock(sh);
    return found;
}

static int sph_handle_registry_remove(const void* ptr, sph_handle_kind kind) {
    uintptr_t key = (uintptr_t)ptr;
    if (key < 4096u || (key & 3u) != 0u) return 0;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)key & UINT64_C(0x8000000000000000)) != 0) return 0;
#endif
    sph_handle_shard* sh = &g_sph_handle_shards[sph_val_shard_index(key)];
    sph_handle_shard_lock(sh);
    int removed = 0;
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_val_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx].key;
            if (cur == key && sh->slots[idx].kind == (uint32_t)kind) {
                sh->slots[idx].key = SPH_VAL_TOMBSTONE;
                sh->slots[idx].kind = SPH_HND_NONE;
                if (sh->count > 0) sh->count--;
                removed = 1;
                break;
            }
            if (cur == SPH_VAL_EMPTY) break;
            idx = (idx + 1) & mask;
        }
    }
    sph_handle_shard_unlock(sh);
    return removed;
}

static inline sph_value* sph_as_heap_value(const void* ptr) {
    uintptr_t key = (uintptr_t)ptr;
    if (key < 4096u || (key & 3u) != 0u) return NULL;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)key & UINT64_C(0x8000000000000000)) != 0) return NULL;
#endif
    sph_val_shard* sh = &g_sph_val_shards[sph_val_shard_index(key)];
    sph_val_shard_lock(sh);
    int found = 0;
    if (sh->slots && sh->cap > 0) {
        size_t mask = sh->cap - 1;
        size_t idx = sph_val_hash(key, mask);
        for (size_t step = 0; step < sh->cap; ++step) {
            uintptr_t cur = sh->slots[idx];
            if (cur == key) {
                found = 1;
                break;
            }
            if (cur == SPH_VAL_EMPTY) break;
            idx = (idx + 1) & mask;
        }
    }
    sph_val_shard_unlock(sh);
    return found ? (sph_value*)ptr : NULL;
}

static inline sph_value* sph_decode_value(const void* ptr, sph_value* stack_tmp) {
    if (!ptr) return NULL;
    if (sph_try_decode_tagged(ptr, stack_tmp)) return stack_tmp;
    return sph_as_heap_value(ptr);
}

#define sph_as_value(ptr) sph_as_heap_value(ptr)

static sph_value* sph_value_alloc(int32_t type) {
    sph_value* v = (sph_value*)sph_slab_alloc_untracked((int64_t)sizeof(sph_value));
    if (!v) sph_panic("out of memory creating dynamic value");
    memset(v, 0, sizeof(sph_value));
    v->type = type;
    sph_val_registry_add(v);
    return v;
}

void* sph_value_create_null(void) {
#if SPH_HAS_TAGGED_VALUES
    return (void*)(uintptr_t)SPH_TAG_NULL;
#else
    return (void*)sph_value_alloc(SPH_TYPE_NULL);
#endif
}

void* sph_value_create_bool(int32_t val) {
#if SPH_HAS_TAGGED_VALUES
    return (void*)(uintptr_t)(SPH_TAG_BOOL | (val != 0 ? 1ULL : 0ULL));
#else
    sph_value* v = sph_value_alloc(SPH_TYPE_BOOL);
    v->data.b = val != 0 ? 1 : 0;
    return (void*)v;
#endif
}

void* sph_value_create_int(int64_t val) {
#if SPH_HAS_TAGGED_VALUES
    if (val >= SPH_I61_MIN && val <= SPH_I61_MAX) {
        return (void*)(uintptr_t)(SPH_TAG_INT | ((uint64_t)val & UINT64_C(0x1FFFFFFFFFFFFFFF)));
    }
#endif
    sph_value* v = sph_value_alloc(SPH_TYPE_INT);
    v->data.i = val;
    return (void*)v;
}

void* sph_value_create_float(double val) {
    sph_value* v = sph_value_alloc(SPH_TYPE_FLOAT);
    v->data.f = val;
    return (void*)v;
}

void* sph_value_create_string(const char* val) {
    sph_value* v = sph_value_alloc(SPH_TYPE_STRING);
    if (val) {
        size_t len = strlen(val);
        if (len < sizeof(v->data.sso)) {
            v->_reserved = SPH_VAL_STR_INLINE;
            memcpy(v->data.sso, val, len + 1);
        } else {
            v->_reserved = 0;
            v->data.s = (char*)malloc(len + 1);
            if (v->data.s) memcpy(v->data.s, val, len + 1);
        }
    } else {
        v->_reserved = SPH_VAL_STR_INLINE;
        v->data.sso[0] = '\0';
    }
    return (void*)v;
}

void* sph_value_create_string_len(const char* val, int64_t len) {
    sph_value* v = sph_value_alloc(SPH_TYPE_STRING);
    if (val && len > 0) {
        size_t ulen = (size_t)len;
        if (ulen < sizeof(v->data.sso)) {
            v->_reserved = SPH_VAL_STR_INLINE;
            memcpy(v->data.sso, val, ulen);
            v->data.sso[ulen] = '\0';
        } else {
            v->_reserved = 0;
            v->data.s = (char*)malloc(ulen + 1);
            if (v->data.s) {
                memcpy(v->data.s, val, ulen);
                v->data.s[ulen] = '\0';
            }
        }
    } else {
        v->_reserved = SPH_VAL_STR_INLINE;
        v->data.sso[0] = '\0';
    }
    return (void*)v;
}

// PHP-Style Associative Array (sph_array)
typedef struct sph_array_entry {
    int32_t is_string_key;               // 0 = integer key, 1 = string key
    int64_t int_key;
    char*   str_key;
    sph_value* val;                      // dynamic value stored
    struct sph_array_entry* prev;        // doubly-linked list for insertion order
    struct sph_array_entry* next;
    struct sph_array_entry* bucket_next; // collision chain in hash bucket
} sph_array_entry;

typedef struct sph_array {
    sph_array_entry** buckets;
    size_t capacity;                     // number of buckets
    int64_t count;                       // number of elements
    int64_t next_int_key;                // next auto-increment integer key
    sph_array_entry* head;               // head of insertion-order list
    sph_array_entry* tail;               // tail of insertion-order list
} sph_array;

typedef struct sph_object {
    char* class_name;
    void* native_instance;
    sph_array* properties;
} sph_object;

static uint8_t g_sph_array_hash_key[16];
static volatile int g_sph_array_hash_init = 0;

static void sph_ensure_hash_key(void) {
    if (__atomic_load_n(&g_sph_array_hash_init, __ATOMIC_ACQUIRE) == 2) {
        return;
    }
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_sph_array_hash_init, &expected, 1, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (int i = 0; i < 4; ++i) {
            uint32_t r = sph_random_u32();
            memcpy(g_sph_array_hash_key + i * 4, &r, 4);
        }
        __atomic_store_n(&g_sph_array_hash_init, 2, __ATOMIC_RELEASE);
    } else {
        while (__atomic_load_n(&g_sph_array_hash_init, __ATOMIC_ACQUIRE) != 2) {}
    }
}

static uint64_t sph_hash_string(const char* str) {
    sph_ensure_hash_key();
    if (!str) return sph_siphash24("", 0, g_sph_array_hash_key);
    return sph_siphash24(str, strlen(str), g_sph_array_hash_key);
}

static uint64_t sph_hash_int(int64_t key) {
    uint64_t x = (uint64_t)key;
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    x = x ^ (x >> 31);
    return x;
}

static int sph_is_numeric_int_key(const char* str, int64_t* out_val) {
    if (!str || !*str) return 0;
    const char* p = str;
    if (*p == '-') {
        p++;
        if (*p == '0') return 0; // "-0" is not a numeric canonical PHP integer key
    }
    if (!*p) return 0;
    if (*p == '0' && *(p + 1) != '\0') return 0;
    while (*p) {
        if (*p < '0' || *p > '9') return 0;
        p++;
    }
    char* end = NULL;
    errno = 0;
    long long val = strtoll(str, &end, 10);
    if (errno != 0 || !end || *end != '\0') return 0;
    *out_val = (int64_t)val;
    return 1;
}

void* sph_array_create(void) {
    sph_array* arr = (sph_array*)malloc(sizeof(sph_array));
    if (!arr) sph_panic("out of memory creating array");
    arr->capacity = 8;
    arr->count = 0;
    arr->next_int_key = 0;
    arr->head = NULL;
    arr->tail = NULL;
    arr->buckets = (sph_array_entry**)calloc(arr->capacity, sizeof(sph_array_entry*));
    if (!arr->buckets) sph_panic("out of memory creating array buckets");
    sph_handle_registry_add(arr, SPH_HND_ARRAY);
    return (void*)arr;
}

void* sph_value_create_array(void* arr) {
    sph_value* v = sph_value_alloc(SPH_TYPE_ARRAY);
    v->data.a = arr;
    return (void*)v;
}

void* sph_value_create_array_empty(void) {
    void* arr = sph_array_create();
    return sph_value_create_array(arr);
}

static sph_array* sph_get_or_vivify_array(void* arr_or_val, int vivify) {
    if (!arr_or_val) return NULL;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)(uintptr_t)arr_or_val & UINT64_C(0x8000000000000000)) != 0) return NULL;
#endif
    sph_value* v = sph_as_value(arr_or_val);
    if (v) {
        if (v->type == SPH_TYPE_ARRAY) {
            if (!v->data.a && vivify) {
                v->data.a = sph_array_create();
            }
            return sph_handle_registry_has(v->data.a, SPH_HND_ARRAY) ? (sph_array*)v->data.a : NULL;
        }
        if (v->type == SPH_TYPE_NULL && vivify) {
            v->type = SPH_TYPE_ARRAY;
            v->data.a = sph_array_create();
            return (sph_array*)v->data.a;
        }
        return NULL;
    }
    return sph_handle_registry_has(arr_or_val, SPH_HND_ARRAY) ? (sph_array*)arr_or_val : NULL;
}

static void sph_extract_key(void* key_val_ptr, int* out_is_str, int64_t* out_int, const char** out_str) {
    *out_is_str = 0;
    *out_int = 0;
    *out_str = "";
    if (!key_val_ptr) {
        *out_is_str = 1;
        *out_str = "";
        return;
    }
    sph_value tmp;
    sph_value* v = sph_decode_value(key_val_ptr, &tmp);
    if (v) {
        switch (v->type) {
            case SPH_TYPE_NULL:
                *out_is_str = 1;
                *out_str = "";
                return;
            case SPH_TYPE_BOOL:
                *out_is_str = 0;
                *out_int = v->data.b ? 1 : 0;
                return;
            case SPH_TYPE_INT:
                *out_is_str = 0;
                *out_int = v->data.i;
                return;
            case SPH_TYPE_FLOAT:
                *out_is_str = 0;
                *out_int = sph_safe_float_to_i64(v->data.f);
                return;
            case SPH_TYPE_STRING: {
                int64_t num = 0;
                const char* vs = sph_val_str_ptr(v);
                if (sph_is_numeric_int_key(vs, &num)) {
                    *out_is_str = 0;
                    *out_int = num;
                } else {
                    *out_is_str = 1;
                    *out_str = vs;
                }
                return;
            }
            default:
                *out_is_str = 1;
                *out_str = "Array";
                return;
        }
    }
    *out_is_str = 1;
    *out_str = (const char*)key_val_ptr;
}

static sph_array_entry* sph_array_find(sph_array* arr, int is_str, int64_t int_k, const char* str_k) {
    if (!arr || !arr->buckets || arr->capacity == 0) return NULL;
    uint64_t h = is_str ? sph_hash_string(str_k) : sph_hash_int(int_k);
    size_t b = h & (arr->capacity - 1);
    sph_array_entry* cur = arr->buckets[b];
    while (cur) {
        if (cur->is_string_key == is_str) {
            if (is_str) {
                if (cur->str_key && str_k && strcmp(cur->str_key, str_k) == 0) return cur;
            } else {
                if (cur->int_key == int_k) return cur;
            }
        }
        cur = cur->bucket_next;
    }
    return NULL;
}

static void sph_array_resize(sph_array* arr) {
    if (!arr || arr->capacity > SIZE_MAX / (2 * sizeof(sph_array_entry*))) return;
    size_t new_cap = arr->capacity * 2;
    sph_array_entry** new_buckets = (sph_array_entry**)calloc(new_cap, sizeof(sph_array_entry*));
    if (!new_buckets) return;
    sph_array_entry* cur = arr->head;
    while (cur) {
        uint64_t h = cur->is_string_key ? sph_hash_string(cur->str_key) : sph_hash_int(cur->int_key);
        size_t b = h & (new_cap - 1);
        cur->bucket_next = new_buckets[b];
        new_buckets[b] = cur;
        cur = cur->next;
    }
    free(arr->buckets);
    arr->buckets = new_buckets;
    arr->capacity = new_cap;
}

static void sph_array_set_kv(sph_array* arr, int is_str, int64_t int_k, const char* str_k, void* elem_val) {
    if (!arr) return;
    const char* safe_str_k = str_k ? str_k : "";
    sph_value* val = (sph_value*)elem_val;

    sph_array_entry* existing = sph_array_find(arr, is_str, int_k, safe_str_k);
    if (existing) {
        if (existing->val && existing->val != val) {
            sph_value_destroy(existing->val);
        }
        existing->val = val;
        return;
    }

    if (arr->count >= (int64_t)arr->capacity) {
        sph_array_resize(arr);
    }

    sph_array_entry* entry = (sph_array_entry*)malloc(sizeof(sph_array_entry));
    if (!entry) sph_panic("out of memory allocating array entry");
    entry->is_string_key = is_str;
    if (is_str) {
        size_t slen = strlen(safe_str_k);
        entry->str_key = (char*)malloc(slen + 1);
        if (entry->str_key) memcpy(entry->str_key, safe_str_k, slen + 1);
        entry->int_key = 0;
    } else {
        entry->str_key = NULL;
        entry->int_key = int_k;
        if (int_k >= arr->next_int_key) {
            arr->next_int_key = (int_k < INT64_MAX) ? (int_k + 1) : INT64_MAX;
        }
    }
    entry->val = val;
    entry->prev = arr->tail;
    entry->next = NULL;

    if (arr->tail) {
        arr->tail->next = entry;
    } else {
        arr->head = entry;
    }
    arr->tail = entry;

    uint64_t h = is_str ? sph_hash_string(safe_str_k) : sph_hash_int(int_k);
    size_t b = h & (arr->capacity - 1);
    entry->bucket_next = arr->buckets[b];
    arr->buckets[b] = entry;

    arr->count++;
}

void sph_array_set(void* arr_or_val, void* key_val, void* elem_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 1);
    if (!arr) return;

    int is_str = 0;
    int64_t int_k = 0;
    const char* str_k = NULL;
    sph_extract_key(key_val, &is_str, &int_k, &str_k);
    sph_array_set_kv(arr, is_str, int_k, str_k, elem_val);
}

void sph_array_append(void* arr_or_val, void* elem_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 1);
    if (!arr) return;

    void* key = sph_value_create_int(arr->next_int_key);
    sph_array_set(arr, key, elem_val);
    sph_value_destroy(key);
}

void* sph_array_get(void* arr_or_val, void* key_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 0);
    if (!arr) return sph_value_create_null();

    int is_str = 0;
    int64_t int_k = 0;
    const char* str_k = NULL;
    sph_extract_key(key_val, &is_str, &int_k, &str_k);

    sph_array_entry* entry = sph_array_find(arr, is_str, int_k, str_k);
    if (entry && entry->val) {
        return (void*)entry->val;
    }
    return sph_value_create_null();
}

int64_t sph_array_count(void* arr_or_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 0);
    return arr ? arr->count : 0;
}

void sph_array_destroy(void* arr_ptr) {
    if (!arr_ptr) return;
    if (!sph_handle_registry_remove(arr_ptr, SPH_HND_ARRAY)) return;
    sph_array* arr = (sph_array*)arr_ptr;
    sph_array_entry* cur = arr->head;
    while (cur) {
        sph_array_entry* next = cur->next;
        if (cur->is_string_key && cur->str_key) {
            free(cur->str_key);
        }
        if (cur->val) {
            sph_value_destroy(cur->val);
        }
        free(cur);
        cur = next;
    }
    if (arr->buckets) {
        free(arr->buckets);
    }
    free(arr);
}

void* sph_value_create_object(const char* class_name, void* native_instance) {
    sph_value* v = sph_value_alloc(SPH_TYPE_OBJECT);
    v->data.a = sph_object_create(class_name, native_instance);
    return (void*)v;
}

void* sph_object_create(const char* class_name, void* native_instance) {
    sph_object* obj = (sph_object*)malloc(sizeof(sph_object));
    if (!obj) sph_panic("out of memory creating object");
    obj->class_name = class_name ? strdup(class_name) : strdup("stdClass");
    obj->native_instance = native_instance;
    obj->properties = (sph_array*)sph_array_create();
    sph_handle_registry_add(obj, SPH_HND_OBJECT);
    return (void*)obj;
}

static sph_object* sph_unwrap_object(void* obj_or_val) {
    if (!obj_or_val) return NULL;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)(uintptr_t)obj_or_val & UINT64_C(0x8000000000000000)) != 0) return NULL;
#endif
    sph_value* v = sph_as_value(obj_or_val);
    if (v) {
        if (v->type != SPH_TYPE_OBJECT) return NULL;
        return sph_handle_registry_has(v->data.a, SPH_HND_OBJECT) ? (sph_object*)v->data.a : NULL;
    }
    return sph_handle_registry_has(obj_or_val, SPH_HND_OBJECT) ? (sph_object*)obj_or_val : NULL;
}

void* sph_object_get_property(void* obj_or_val, const char* name) {
    if (!obj_or_val || !name) return sph_value_create_null();
    sph_object* obj = sph_unwrap_object(obj_or_val);
    if (!obj || !obj->properties) return sph_value_create_null();
    sph_array_entry* e = sph_array_find(obj->properties, 1, 0, name);
    if (e && e->val) return (void*)e->val;
    return sph_value_create_null();
}

void sph_object_set_property(void* obj_or_val, const char* name, void* val_ptr) {
    if (!obj_or_val || !name) return;
    sph_object* obj = sph_unwrap_object(obj_or_val);
    if (!obj) return;
    if (!obj->properties) obj->properties = (sph_array*)sph_array_create();
    sph_array_set_kv(obj->properties, 1, 0, name, val_ptr);
}

const char* sph_object_get_class(void* obj_or_val) {
    if (!obj_or_val) return "";
    sph_object* obj = sph_unwrap_object(obj_or_val);
    return (obj && obj->class_name) ? obj->class_name : "stdClass";
}

void* sph_object_get_native(void* obj_or_val) {
    if (!obj_or_val) return NULL;
    sph_object* obj = sph_unwrap_object(obj_or_val);
    return obj ? obj->native_instance : NULL;
}

int32_t sph_is_object(void* val) {
    sph_value* v = sph_as_value(val);
    return (v && v->type == SPH_TYPE_OBJECT) ? 1 : 0;
}

int32_t sph_property_exists(void* obj_or_val, const char* name) {
    if (!obj_or_val || !name) return 0;
    sph_object* obj = sph_unwrap_object(obj_or_val);
    if (!obj || !obj->properties) return 0;
    sph_array_entry* e = sph_array_find(obj->properties, 1, 0, name);
    return (e != NULL) ? 1 : 0;
}

void* sph_array_iter_create(void* arr_or_val) {
    if (!arr_or_val) return NULL;
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 0);
    return arr ? (void*)arr->head : NULL;
}

int32_t sph_array_iter_valid(void* iter) {
    return iter != NULL ? 1 : 0;
}

void* sph_array_iter_get_key(void* iter) {
    if (!iter) return sph_value_create_null();
    sph_array_entry* e = (sph_array_entry*)iter;
    if (e->is_string_key) {
        return sph_value_create_string(e->str_key ? e->str_key : "");
    } else {
        return sph_value_create_int(e->int_key);
    }
}

void* sph_array_iter_get_val(void* iter) {
    if (!iter) return sph_value_create_null();
    sph_array_entry* e = (sph_array_entry*)iter;
    return e->val ? (void*)e->val : sph_value_create_null();
}

void* sph_array_iter_next(void* iter) {
    if (!iter) return NULL;
    sph_array_entry* e = (sph_array_entry*)iter;
    return (void*)e->next;
}

int32_t sph_is_array(void* val) {
    sph_value* v = sph_as_value(val);
    return (v && v->type == SPH_TYPE_ARRAY) ? 1 : 0;
}

int32_t sph_is_string(void* val) {
    sph_value* v = sph_as_value(val);
    return (v && v->type == SPH_TYPE_STRING) ? 1 : 0;
}

int32_t sph_is_int(void* val) {
    sph_value tmp;
    sph_value* v = sph_decode_value(val, &tmp);
    return (v && v->type == SPH_TYPE_INT) ? 1 : 0;
}

int32_t sph_is_float(void* val) {
    sph_value* v = sph_as_value(val);
    return (v && v->type == SPH_TYPE_FLOAT) ? 1 : 0;
}

int32_t sph_is_bool(void* val) {
    sph_value tmp;
    sph_value* v = sph_decode_value(val, &tmp);
    return (v && v->type == SPH_TYPE_BOOL) ? 1 : 0;
}

int32_t sph_is_null(void* val) {
    if (!val) return 1;
    sph_value tmp;
    sph_value* v = sph_decode_value(val, &tmp);
    return (v && v->type == SPH_TYPE_NULL) ? 1 : 0;
}

int64_t sph_array_push(void* arr_or_val, void* elem_val) {
    sph_array_append(arr_or_val, elem_val);
    return sph_array_count(arr_or_val);
}

void* sph_array_pop(void* arr_or_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 0);
    if (!arr || !arr->tail) return sph_value_create_null();
    sph_array_entry* entry = arr->tail;
    if (entry->prev) {
        entry->prev->next = NULL;
    } else {
        arr->head = NULL;
    }
    arr->tail = entry->prev;

    uint64_t h = entry->is_string_key ? sph_hash_string(entry->str_key) : sph_hash_int(entry->int_key);
    size_t b = h & (arr->capacity - 1);
    sph_array_entry** p = &arr->buckets[b];
    while (*p) {
        if (*p == entry) {
            *p = entry->bucket_next;
            break;
        }
        p = &(*p)->bucket_next;
    }

    arr->count--;
    sph_value* ret = entry->val ? entry->val : (sph_value*)sph_value_create_null();
    if (entry->is_string_key && entry->str_key) free(entry->str_key);
    free(entry);
    return (void*)ret;
}

void* sph_array_shift(void* arr_or_val) {
    sph_array* arr = sph_get_or_vivify_array(arr_or_val, 0);
    if (!arr || !arr->head) return sph_value_create_null();
    sph_array_entry* entry = arr->head;
    if (entry->next) {
        entry->next->prev = NULL;
    } else {
        arr->tail = NULL;
    }
    arr->head = entry->next;

    uint64_t h = entry->is_string_key ? sph_hash_string(entry->str_key) : sph_hash_int(entry->int_key);
    size_t b = h & (arr->capacity - 1);
    sph_array_entry** p = &arr->buckets[b];
    while (*p) {
        if (*p == entry) {
            *p = entry->bucket_next;
            break;
        }
        p = &(*p)->bucket_next;
    }

    arr->count--;
    sph_value* ret = entry->val ? entry->val : (sph_value*)sph_value_create_null();
    if (entry->is_string_key && entry->str_key) free(entry->str_key);
    free(entry);

    // Re-index integer keys like PHP array_shift
    int64_t next_k = 0;
    memset(arr->buckets, 0, arr->capacity * sizeof(sph_array_entry*));
    sph_array_entry* cur = arr->head;
    while (cur) {
        if (!cur->is_string_key) {
            cur->int_key = next_k++;
        }
        uint64_t cur_h = cur->is_string_key ? sph_hash_string(cur->str_key) : sph_hash_int(cur->int_key);
        size_t cur_b = cur_h & (arr->capacity - 1);
        cur->bucket_next = arr->buckets[cur_b];
        arr->buckets[cur_b] = cur;
        cur = cur->next;
    }
    arr->next_int_key = next_k;

    return (void*)ret;
}

void* sph_array_keys(void* arr_or_val) {
    void* result = sph_value_create_array_empty();
    sph_array* src = sph_get_or_vivify_array(arr_or_val, 0);
    if (!src) return result;
    sph_array_entry* cur = src->head;
    while (cur) {
        void* k_val = cur->is_string_key ? sph_value_create_string(cur->str_key) : sph_value_create_int(cur->int_key);
        sph_array_append(result, k_val);
        cur = cur->next;
    }
    return result;
}

static void* sph_value_clone_for_copy(void* val_ptr, int depth) {
    if (!val_ptr || depth > 64) return sph_value_create_null();
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        return sph_value_create_string((const char*)val_ptr);
    }
    switch (v->type) {
        case SPH_TYPE_NULL: return sph_value_create_null();
        case SPH_TYPE_BOOL: return sph_value_create_bool(v->data.b);
        case SPH_TYPE_INT: return sph_value_create_int(v->data.i);
        case SPH_TYPE_FLOAT: return sph_value_create_float(v->data.f);
        case SPH_TYPE_STRING: return sph_value_create_string(sph_val_str_ptr(v));
        case SPH_TYPE_ARRAY: {
            void* copy_arr = sph_value_create_array_empty();
            sph_array* src_arr = sph_get_or_vivify_array(v->data.a, 0);
            if (src_arr) {
                for (sph_array_entry* c = src_arr->head; c != NULL; c = c->next) {
                    void* cloned_elem = sph_value_clone_for_copy(c->val, depth + 1);
                    if (c->is_string_key) {
                        void* k = sph_value_create_string(c->str_key);
                        sph_array_set(copy_arr, k, cloned_elem);
                        sph_value_destroy(k);
                    } else {
                        void* k = sph_value_create_int(c->int_key);
                        sph_array_set(copy_arr, k, cloned_elem);
                        sph_value_destroy(k);
                    }
                }
            }
            return copy_arr;
        }
        case SPH_TYPE_OBJECT: {
            sph_object* obj = sph_handle_registry_has(v->data.a, SPH_HND_OBJECT)
                                  ? (sph_object*)v->data.a
                                  : NULL;
            if (!obj) return sph_value_create_null();
            void* cloned_obj = sph_value_create_object(obj->class_name ? obj->class_name : "stdClass", NULL);
            sph_object* dst_obj = sph_unwrap_object(cloned_obj);
            if (dst_obj && obj->properties) {
                for (sph_array_entry* c = obj->properties->head; c != NULL; c = c->next) {
                    void* cloned_prop = sph_value_clone_for_copy(c->val, depth + 1);
                    if (c->is_string_key) {
                        sph_array_set_kv(dst_obj->properties, 1, 0, c->str_key, cloned_prop);
                    } else {
                        sph_array_set_kv(dst_obj->properties, 0, c->int_key, "", cloned_prop);
                    }
                }
            }
            return cloned_obj;
        }
        default:
            return sph_value_create_null();
    }
}

void* sph_array_values(void* arr_or_val) {
    void* result = sph_value_create_array_empty();
    sph_array* src = sph_get_or_vivify_array(arr_or_val, 0);
    if (!src) return result;
    sph_array_entry* cur = src->head;
    while (cur) {
        sph_array_append(result, sph_value_clone_for_copy(cur->val, 0));
        cur = cur->next;
    }
    return result;
}

int32_t sph_in_array(void* needle_val, void* arr_or_val) {
    sph_array* src = sph_get_or_vivify_array(arr_or_val, 0);
    if (!src || !needle_val) return 0;
    sph_array_entry* cur = src->head;
    while (cur) {
        if (cur->val && sph_dynamic_eq(needle_val, cur->val)) {
            return 1;
        }
        cur = cur->next;
    }
    return 0;
}

int32_t sph_array_key_exists(void* key_val, void* arr_or_val) {
    sph_array* src = sph_get_or_vivify_array(arr_or_val, 0);
    if (!src || !key_val) return 0;
    int is_str = 0;
    int64_t int_k = 0;
    const char* str_k = NULL;
    sph_extract_key(key_val, &is_str, &int_k, &str_k);
    return sph_array_find(src, is_str, int_k, str_k) != NULL ? 1 : 0;
}

int64_t sph_php_strlen(void* val_or_str) {
    if (!val_or_str) return 0;
    char* str = sph_value_to_string(val_or_str);
    int64_t len = str ? (int64_t)strlen(str) : 0;
    if (str) free(str);
    return len;
}

char* sph_php_substr(void* val_or_str, int64_t start, int64_t length) {
    char* str = sph_value_to_string(val_or_str);
    if (!str) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    int64_t str_len = (int64_t)strlen(str);
    if (start < 0) start = str_len + start;
    if (start < 0) start = 0;
    if (start > str_len) {
        free(str);
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (length < 0) {
        int64_t end = str_len + length;
        length = (end > start) ? (end - start) : 0;
    }
    int64_t avail = str_len - start;
    if (length > avail) {
        length = avail;
    }
    if (length <= 0) {
        length = 0;
    }

    char* res = (char*)malloc((size_t)length + 1);
    if (res) {
        if (length > 0) memcpy(res, str + start, (size_t)length);
        res[length] = '\0';
    }
    free(str);
    if (!res) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    return res;
}

int64_t sph_php_strpos(void* haystack_val, void* needle_val) {
    char* h_str = sph_value_to_string(haystack_val);
    char* n_str = sph_value_to_string(needle_val);
    int64_t pos = -1;
    if (h_str && n_str) {
        char* match = strstr(h_str, n_str);
        if (match) {
            pos = (int64_t)(match - h_str);
        }
    }
    if (h_str) free(h_str);
    if (n_str) free(n_str);
    return pos;
}

void* sph_php_explode(void* delim_val, void* str_val) {
    void* result = sph_value_create_array_empty();
    char* d_str = sph_value_to_string(delim_val);
    char* s_str = sph_value_to_string(str_val);

    if (!d_str || !s_str || strlen(d_str) == 0) {
        if (s_str) {
            void* piece = sph_value_create_string(s_str);
            sph_array_append(result, piece);
        }
        if (d_str) free(d_str);
        if (s_str) free(s_str);
        return result;
    }

    size_t dlen = strlen(d_str);
    const char* cur = s_str;
    const char* match = strstr(cur, d_str);
    while (match) {
        size_t plen = (size_t)(match - cur);
        char* buf = (char*)malloc(plen + 1);
        if (buf) {
            memcpy(buf, cur, plen);
            buf[plen] = '\0';
            void* piece = sph_value_create_string(buf);
            sph_array_append(result, piece);
            free(buf);
        }
        cur = match + dlen;
        match = strstr(cur, d_str);
    }
    void* piece = sph_value_create_string(cur);
    sph_array_append(result, piece);

    if (d_str) free(d_str);
    if (s_str) free(s_str);
    return result;
}

char* sph_php_implode(void* glue_val, void* arr_val) {
    char* glue = sph_value_to_string(glue_val);
    if (!glue) glue = (char*)calloc(1, 1);

    sph_array* arr = sph_get_or_vivify_array(arr_val, 0);
    if (!arr || !arr->head) {
        free(glue);
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }

    size_t total_len = 0;
    size_t glue_len = strlen(glue);
    sph_array_entry* cur = arr->head;
    while (cur) {
        char* s = sph_value_to_string(cur->val);
        if (s) {
            size_t slen = strlen(s);
            free(s);
            if (slen > SIZE_MAX - 1 - total_len) {
                free(glue);
                sph_panic("sph_php_implode: length overflow");
            }
            total_len += slen;
        }
        if (cur->next) {
            if (glue_len > SIZE_MAX - 1 - total_len) {
                free(glue);
                sph_panic("sph_php_implode: length overflow");
            }
            total_len += glue_len;
        }
        cur = cur->next;
    }

    char* res = (char*)malloc(total_len + 1);
    if (!res) {
        free(glue);
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    size_t pos = 0;
    cur = arr->head;
    while (cur) {
        char* s = sph_value_to_string(cur->val);
        if (s) {
            size_t slen = strlen(s);
            if (slen > 0 && pos + slen <= total_len) {
                memcpy(res + pos, s, slen);
                pos += slen;
            }
            free(s);
        }
        if (cur->next && glue_len > 0 && pos + glue_len <= total_len) {
            memcpy(res + pos, glue, glue_len);
            pos += glue_len;
        }
        cur = cur->next;
    }
    res[pos] = '\0';

    free(glue);
    return res;
}

void sph_value_destroy(void* val_ptr) {
    if (!val_ptr) return;
#if SPH_HAS_TAGGED_VALUES
    if (((uint64_t)(uintptr_t)val_ptr & UINT64_C(0x8000000000000000)) != 0) return;
#endif
    if (!sph_val_registry_remove(val_ptr)) return;
    sph_value* v = (sph_value*)val_ptr;
    if (v->type == SPH_TYPE_STRING && v->_reserved != SPH_VAL_STR_INLINE && v->data.s) {
        free(v->data.s);
    } else if (v->type == SPH_TYPE_ARRAY && v->data.a) {
        sph_array_destroy(v->data.a);
    } else if (v->type == SPH_TYPE_OBJECT && v->data.a) {
        sph_object_destroy(v->data.a);
    }
    sph_free(v);
}

int32_t sph_value_get_type(void* val_ptr) {
    if (!val_ptr) return SPH_TYPE_NULL;
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    return v ? v->type : SPH_TYPE_STRING;
}

int32_t sph_value_to_bool(void* val_ptr) {
    if (!val_ptr) return 0;
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        const char* s = (const char*)val_ptr;
        return (s[0] != '\0' && strcmp(s, "0") != 0) ? 1 : 0;
    }
    switch (v->type) {
        case SPH_TYPE_NULL: return 0;
        case SPH_TYPE_BOOL: return v->data.b != 0 ? 1 : 0;
        case SPH_TYPE_INT: return v->data.i != 0 ? 1 : 0;
        case SPH_TYPE_FLOAT: return v->data.f != 0.0 ? 1 : 0;
        case SPH_TYPE_STRING: {
            const char* vs = sph_val_str_ptr(v);
            if (vs[0] == '\0' || strcmp(vs, "0") == 0) return 0;
            return 1;
        }
        case SPH_TYPE_ARRAY: {
            sph_array* arr = sph_get_or_vivify_array(v->data.a, 0);
            return (arr && arr->count > 0) ? 1 : 0;
        }
        case SPH_TYPE_OBJECT: return 1;
        default: return 0;
    }
}

int64_t sph_value_to_int(void* val_ptr) {
    if (!val_ptr) return 0;
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        return (int64_t)strtoll((const char*)val_ptr, NULL, 10);
    }
    switch (v->type) {
        case SPH_TYPE_NULL: return 0;
        case SPH_TYPE_BOOL: return v->data.b ? 1 : 0;
        case SPH_TYPE_INT: return v->data.i;
        case SPH_TYPE_FLOAT: return sph_safe_float_to_i64(v->data.f);
        case SPH_TYPE_STRING: {
            const char* vs = sph_val_str_ptr(v);
            if (!vs[0]) return 0;
            return (int64_t)strtoll(vs, NULL, 10);
        }
        case SPH_TYPE_ARRAY: return v->data.a != NULL ? 1 : 0;
        default: return 0;
    }
}

double sph_value_to_float(void* val_ptr) {
    if (!val_ptr) return 0.0;
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        return strtod((const char*)val_ptr, NULL);
    }
    switch (v->type) {
        case SPH_TYPE_NULL: return 0.0;
        case SPH_TYPE_BOOL: return v->data.b ? 1.0 : 0.0;
        case SPH_TYPE_INT: return (double)v->data.i;
        case SPH_TYPE_FLOAT: return v->data.f;
        case SPH_TYPE_STRING: {
            const char* vs = sph_val_str_ptr(v);
            if (!vs[0]) return 0.0;
            return strtod(vs, NULL);
        }
        case SPH_TYPE_ARRAY: return v->data.a != NULL ? 1.0 : 0.0;
        default: return 0.0;
    }
}

char* sph_value_to_string(void* val_ptr) {
    if (!val_ptr) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        const char* raw = (const char*)val_ptr;
        size_t len = strlen(raw);
        char* copy = (char*)malloc(len + 1);
        if (copy) memcpy(copy, raw, len + 1);
        return copy;
    }
    char buf[64];
    switch (v->type) {
        case SPH_TYPE_NULL:
            buf[0] = '\0';
            break;
        case SPH_TYPE_BOOL:
            if (v->data.b) {
                buf[0] = '1'; buf[1] = '\0';
            } else {
                buf[0] = '\0';
            }
            break;
        case SPH_TYPE_INT:
            snprintf(buf, sizeof(buf), "%lld", (long long)v->data.i);
            break;
        case SPH_TYPE_FLOAT:
            snprintf(buf, sizeof(buf), "%g", v->data.f);
            break;
        case SPH_TYPE_STRING: {
            const char* vs = sph_val_str_ptr(v);
            size_t len = strlen(vs);
            char* copy = (char*)malloc(len + 1);
            if (copy) memcpy(copy, vs, len + 1);
            return copy;
        }
        case SPH_TYPE_ARRAY: {
            char* arrStr = (char*)malloc(6);
            if (arrStr) memcpy(arrStr, "Array", 6);
            return arrStr;
        }
        case SPH_TYPE_OBJECT: {
            sph_object* obj = (sph_object*)v->data.a;
            const char* cname = obj && obj->class_name ? obj->class_name : "stdClass";
            size_t len = strlen(cname) + 16;
            char* buf = (char*)malloc(len);
            if (buf) snprintf(buf, len, "[object %s]", cname);
            return buf;
        }
        default:
            buf[0] = '\0';
            break;
    }
    size_t len = strlen(buf);
    char* copy = (char*)malloc(len + 1);
    if (copy) memcpy(copy, buf, len + 1);
    return copy;
}

static char* sph_dup_raw_string(const void* str_or_val) {
    if (!str_or_val) {
        char* empty = (char*)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    sph_value tmp;
    sph_value* v = sph_decode_value(str_or_val, &tmp);
    if (v) {
        if (v->type == SPH_TYPE_STRING) {
            const char* vs = sph_val_str_ptr(v);
            size_t len = strlen(vs);
            char* copy = (char*)malloc(len + 1);
            if (copy) memcpy(copy, vs, len + 1);
            return copy;
        }
        return sph_value_to_string((void*)str_or_val);
    }
    const char* raw = (const char*)str_or_val;
    size_t len = strlen(raw);
    char* copy = (char*)malloc(len + 1);
    if (copy) memcpy(copy, raw, len + 1);
    return copy;
}


static int sph_is_val_float(sph_value* v) {
    if (!v) return 0;
    if (v->type == SPH_TYPE_FLOAT) return 1;
    if (v->type == SPH_TYPE_STRING) {
        const char* vs = sph_val_str_ptr(v);
        if (strchr(vs, '.') != NULL || strchr(vs, 'e') != NULL || strchr(vs, 'E') != NULL) {
            return 1;
        }
    }
    return 0;
}

void* sph_dynamic_add(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        double res = sph_value_to_float(a_ptr) + sph_value_to_float(b_ptr);
        return sph_value_create_float(res);
    }
    uint64_t ua = (uint64_t)sph_value_to_int(a_ptr);
    uint64_t ub = (uint64_t)sph_value_to_int(b_ptr);
    return sph_value_create_int((int64_t)(ua + ub));
}

void* sph_dynamic_sub(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        double res = sph_value_to_float(a_ptr) - sph_value_to_float(b_ptr);
        return sph_value_create_float(res);
    }
    uint64_t ua = (uint64_t)sph_value_to_int(a_ptr);
    uint64_t ub = (uint64_t)sph_value_to_int(b_ptr);
    return sph_value_create_int((int64_t)(ua - ub));
}

void* sph_dynamic_mul(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        double res = sph_value_to_float(a_ptr) * sph_value_to_float(b_ptr);
        return sph_value_create_float(res);
    }
    uint64_t ua = (uint64_t)sph_value_to_int(a_ptr);
    uint64_t ub = (uint64_t)sph_value_to_int(b_ptr);
    return sph_value_create_int((int64_t)(ua * ub));
}

void* sph_dynamic_div(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    (void)a; (void)b;
    double divisor = sph_value_to_float(b_ptr);
    if (divisor == 0.0) {
        sph_panic("Division by zero in dynamic division");
    }
    double res = sph_value_to_float(a_ptr) / divisor;
    return sph_value_create_float(res);
}

void* sph_dynamic_mod(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    (void)a; (void)b;
    int64_t dividend = sph_value_to_int(a_ptr);
    int64_t divisor = sph_value_to_int(b_ptr);
    if (divisor == 0) {
        sph_panic("Modulo by zero in dynamic modulo");
    }
    if (dividend == INT64_MIN && divisor == -1) {
        return sph_value_create_int(0);
    }
    return sph_value_create_int(dividend % divisor);
}

void* sph_dynamic_concat(void* a_ptr, void* b_ptr) {
    char* sa = sph_value_to_string(a_ptr);
    char* sb = sph_value_to_string(b_ptr);
    char* comb = sph_string_concat(sa, sb);
    free(sa);
    free(sb);
    void* res = sph_value_create_string(comb);
    free(comb);
    return res;
}

int32_t sph_dynamic_eq(void* a_ptr, void* b_ptr) {
    sph_value tmpA, tmpB;
    sph_value* a = sph_decode_value(a_ptr, &tmpA);
    sph_value* b = sph_decode_value(b_ptr, &tmpB);
    if (!a_ptr && !b_ptr) return 1;
    if (!a_ptr || !b_ptr) return 0;
    if (!a && !b) {
        return strcmp((const char*)a_ptr, (const char*)b_ptr) == 0 ? 1 : 0;
    }
    if (!a || !b) {
        const char* s1 = a ? (a->type == SPH_TYPE_STRING ? sph_val_str_ptr(a) : "") : (const char*)a_ptr;
        const char* s2 = b ? (b->type == SPH_TYPE_STRING ? sph_val_str_ptr(b) : "") : (const char*)b_ptr;
        if ((a && a->type == SPH_TYPE_STRING) || (b && b->type == SPH_TYPE_STRING)) {
            return strcmp(s1, s2) == 0 ? 1 : 0;
        }
        return sph_value_to_int(a_ptr) == sph_value_to_int(b_ptr) ? 1 : 0;
    }
    if (a->type == SPH_TYPE_STRING && b->type == SPH_TYPE_STRING) {
        return strcmp(sph_val_str_ptr(a), sph_val_str_ptr(b)) == 0 ? 1 : 0;
    }
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        return sph_value_to_float(a_ptr) == sph_value_to_float(b_ptr) ? 1 : 0;
    }
    if (a->type == SPH_TYPE_INT || b->type == SPH_TYPE_INT) {
        return sph_value_to_int(a_ptr) == sph_value_to_int(b_ptr) ? 1 : 0;
    }
    return sph_value_to_bool(a_ptr) == sph_value_to_bool(b_ptr) ? 1 : 0;
}

int32_t sph_dynamic_ne(void* a_ptr, void* b_ptr) {
    return sph_dynamic_eq(a_ptr, b_ptr) == 0 ? 1 : 0;
}

int32_t sph_dynamic_lt(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        return sph_value_to_float(a_ptr) < sph_value_to_float(b_ptr) ? 1 : 0;
    }
    return sph_value_to_int(a_ptr) < sph_value_to_int(b_ptr) ? 1 : 0;
}

int32_t sph_dynamic_le(void* a_ptr, void* b_ptr) {
    sph_value* a = sph_as_value(a_ptr);
    sph_value* b = sph_as_value(b_ptr);
    if (sph_is_val_float(a) || sph_is_val_float(b)) {
        return sph_value_to_float(a_ptr) <= sph_value_to_float(b_ptr) ? 1 : 0;
    }
    return sph_value_to_int(a_ptr) <= sph_value_to_int(b_ptr) ? 1 : 0;
}

int32_t sph_dynamic_gt(void* a_ptr, void* b_ptr) {
    return sph_dynamic_le(a_ptr, b_ptr) == 0 ? 1 : 0;
}

int32_t sph_dynamic_ge(void* a_ptr, void* b_ptr) {
    return sph_dynamic_lt(a_ptr, b_ptr) == 0 ? 1 : 0;
}

void sph_echo_value(void* val_ptr) {
    if (!val_ptr) return;
    char* str = sph_value_to_string(val_ptr);
    if (str) {
        printf("%s", str);
        free(str);
    }
    fflush(stdout);
}

void sph_echo_string(const char* str) {
    if (str) {
        printf("%s", str);
        fflush(stdout);
    }
}

void sph_echo_str_slice(const char* ptr, int64_t len) {
    if (ptr && len > 0) {
        fwrite(ptr, 1, (size_t)len, stdout);
        fflush(stdout);
    }
}

void sph_echo_i32(int32_t val) {
    printf("%d", (int)val);
    fflush(stdout);
}

void sph_echo_i64(int64_t val) {
    printf("%lld", (long long)val);
    fflush(stdout);
}

void sph_echo_f64(double val) {
    printf("%g", val);
    fflush(stdout);
}

void sph_echo_bool(int32_t val) {
    if (val != 0) {
        printf("1");
        fflush(stdout);
    }
}

static void sph_var_dump_depth(void* val_ptr, int depth) {
    if (!val_ptr) {
        printf("NULL\n");
        return;
    }
    if (depth > 32) {
        printf("*RECURSION / MAX DEPTH*\n");
        return;
    }
    sph_value tmp;
    sph_value* v = sph_decode_value(val_ptr, &tmp);
    if (!v) {
        const char* raw = (const char*)val_ptr;
        printf("string(%zu) \"%s\"\n", strlen(raw), raw);
        return;
    }
    switch (v->type) {
        case SPH_TYPE_NULL:
            printf("NULL\n");
            break;
        case SPH_TYPE_BOOL:
            printf("bool(%s)\n", v->data.b ? "true" : "false");
            break;
        case SPH_TYPE_INT:
            printf("int(%lld)\n", (long long)v->data.i);
            break;
        case SPH_TYPE_FLOAT:
            printf("float(%g)\n", v->data.f);
            break;
        case SPH_TYPE_STRING: {
            const char* vs = sph_val_str_ptr(v);
            printf("string(%zu) \"%s\"\n", strlen(vs), vs);
            break;
        }
        case SPH_TYPE_ARRAY: {
            sph_array* arr = sph_get_or_vivify_array(v->data.a, 0);
            if (!arr) {
                printf("array(0) {\n}\n");
            } else {
                printf("array(%lld) {\n", (long long)arr->count);
                sph_array_entry* cur = arr->head;
                while (cur) {
                    if (cur->is_string_key) {
                        printf("  [\"%s\"]=>\n  ", cur->str_key ? cur->str_key : "");
                    } else {
                        printf("  [%lld]=>\n  ", (long long)cur->int_key);
                    }
                    sph_var_dump_depth(cur->val, depth + 1);
                    cur = cur->next;
                }
                printf("}\n");
            }
            break;
        }
        case SPH_TYPE_OBJECT: {
            sph_object* obj = sph_handle_registry_has(v->data.a, SPH_HND_OBJECT) ? (sph_object*)v->data.a : NULL;
            if (!obj) {
                printf("object(unknown)#0 (0) {}\n");
            } else {
                sph_array* arr = obj->properties;
                int64_t cnt = arr ? arr->count : 0;
                printf("object(%s)#1 (%lld) {\n", obj->class_name ? obj->class_name : "stdClass", (long long)cnt);
                if (arr) {
                    sph_array_entry* cur = arr->head;
                    while (cur) {
                        if (cur->is_string_key) {
                            printf("  [\"%s\"]=>\n  ", cur->str_key ? cur->str_key : "");
                        } else {
                            printf("  [%lld]=>\n  ", (long long)cur->int_key);
                        }
                        sph_var_dump_depth(cur->val, depth + 1);
                        cur = cur->next;
                    }
                }
                printf("}\n");
            }
            break;
        }
        default:
            printf("unknown\n");
            break;
    }
}

void sph_var_dump(void* val_ptr) {
    sph_var_dump_depth(val_ptr, 0);
    fflush(stdout);
}

void sph_exception_push_frame(sph_exception_frame* frame) {
    if (!frame) return;
    sph_exception_state* st = sph_current_exception_state();
    frame->prev = (sph_exception_frame*)st->top_frame;
    frame->caught_exception = NULL;
    st->top_frame = (void*)frame;
}

void sph_exception_pop_frame(void) {
    sph_exception_state* st = sph_current_exception_state();
    sph_exception_frame* top = (sph_exception_frame*)st->top_frame;
    if (top) {
        st->top_frame = (void*)top->prev;
    }
}

void* sph_exception_get_current(void) {
    return sph_current_exception_state()->current_exception;
}

int64_t sph_exception_frame_size(void) {
    return (int64_t)sizeof(sph_exception_frame);
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#if defined(_WIN32)
__attribute__((naked)) int sph_setjmp(__attribute__((unused)) void* env) {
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

__attribute__((naked)) void sph_longjmp(__attribute__((unused)) void* env, __attribute__((unused)) int val) {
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
#else
__attribute__((naked)) int sph_setjmp(__attribute__((unused)) void* env) {
    __asm__(
        "movq %rbx, 0(%rdi)\n\t"
        "movq %rbp, 8(%rdi)\n\t"
        "leaq 8(%rsp), %rax\n\t"
        "movq %rax, 16(%rdi)\n\t"
        "movq %r12, 24(%rdi)\n\t"
        "movq %r13, 32(%rdi)\n\t"
        "movq %r14, 40(%rdi)\n\t"
        "movq %r15, 48(%rdi)\n\t"
        "movq (%rsp), %rax\n\t"
        "movq %rax, 56(%rdi)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t"
    );
}

__attribute__((naked)) void sph_longjmp(__attribute__((unused)) void* env, __attribute__((unused)) int val) {
    __asm__(
        "movl %esi, %eax\n\t"
        "testl %eax, %eax\n\t"
        "jnz 1f\n\t"
        "incl %eax\n\t"
        "1:\n\t"
        "movq 0(%rdi), %rbx\n\t"
        "movq 8(%rdi), %rbp\n\t"
        "movq 16(%rdi), %rsp\n\t"
        "movq 24(%rdi), %r12\n\t"
        "movq 32(%rdi), %r13\n\t"
        "movq 40(%rdi), %r14\n\t"
        "movq 48(%rdi), %r15\n\t"
        "movq 56(%rdi), %rdx\n\t"
        "jmp *%rdx\n\t"
    );
}
#endif
#else
// Portable fallback for non-x86_64 architectures (e.g. AArch64 Linux/macOS)
#include <setjmp.h>
int sph_setjmp(void* env) {
    return setjmp(*(jmp_buf*)env);
}
void sph_longjmp(void* env, int val) {
    longjmp(*(jmp_buf*)env, val ? val : 1);
}
#endif

void sph_exception_throw(void* exception_obj) {
    sph_exception_state* st = sph_current_exception_state();
    st->current_exception = exception_obj;
    sph_exception_frame* top = (sph_exception_frame*)st->top_frame;
    if (top) {
        top->caught_exception = exception_obj;
        sph_longjmp(top->env, 1);
    }
    const char* msg = "Exception";
    if (exception_obj) {
        if (sph_is_object(exception_obj) || (sph_value_get_type(exception_obj) == SPH_TYPE_OBJECT)) {
            void* msg_val = sph_object_get_property(exception_obj, "message");
            if (msg_val) {
                msg = sph_value_to_string(msg_val);
            }
        } else if (sph_is_string(exception_obj)) {
            msg = sph_value_to_string(exception_obj);
        }
    }
    fprintf(stderr, "Fatal error: Uncaught Exception: %s\n", msg ? msg : "");
    fflush(stderr);
    exit(1);
}

// ============================================================================
// Database Interoperability (PDO & SQLite via winsqlite3.dll / sqlite3.dll)
// ============================================================================

#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_DONE 101
#define SQLITE_INTEGER 1
#define SQLITE_FLOAT 2
#define SQLITE_TEXT 3
#define SQLITE_BLOB 4
#define SQLITE_NULL 5
#define SQLITE_TRANSIENT ((void(*)(void*))-1)

typedef int (*pfn_sqlite3_open)(const char *filename, void **ppDb);
typedef int (*pfn_sqlite3_close)(void *pDb);
typedef int (*pfn_sqlite3_exec)(void *pDb, const char *sql, int (*callback)(void*,int,char**,char**), void *, char **errmsg);
typedef int (*pfn_sqlite3_prepare_v2)(void *pDb, const char *zSql, int nByte, void **ppStmt, const char **pzTail);
typedef int (*pfn_sqlite3_step)(void *pStmt);
typedef int (*pfn_sqlite3_finalize)(void *pStmt);
typedef int (*pfn_sqlite3_reset)(void *pStmt);
typedef int (*pfn_sqlite3_column_count)(void *pStmt);
typedef const char* (*pfn_sqlite3_column_name)(void *pStmt, int N);
typedef int (*pfn_sqlite3_column_type)(void *pStmt, int iCol);
typedef int64_t (*pfn_sqlite3_column_int64)(void *pStmt, int iCol);
typedef double (*pfn_sqlite3_column_double)(void *pStmt, int iCol);
typedef const unsigned char* (*pfn_sqlite3_column_text)(void *pStmt, int iCol);
typedef int (*pfn_sqlite3_column_bytes)(void *pStmt, int iCol);
typedef int64_t (*pfn_sqlite3_last_insert_rowid)(void *pDb);
typedef int (*pfn_sqlite3_changes)(void *pDb);
typedef int (*pfn_sqlite3_bind_text)(void *pStmt, int, const char*, int, void(*)(void*));
typedef int (*pfn_sqlite3_bind_int64)(void *pStmt, int, int64_t);
typedef int (*pfn_sqlite3_bind_double)(void *pStmt, int, double);
typedef int (*pfn_sqlite3_bind_null)(void *pStmt, int);
typedef int (*pfn_sqlite3_bind_parameter_index)(void *pStmt, const char *zName);
typedef const char* (*pfn_sqlite3_errmsg)(void *pDb);
typedef void (*pfn_sqlite3_free)(void *ptr);

static sph_lib_handle g_sph_sqlite_dll = NULL;
static volatile int g_sph_sqlite_state = 0;

static pfn_sqlite3_open fn_sqlite3_open = NULL;
static pfn_sqlite3_close fn_sqlite3_close = NULL;
static pfn_sqlite3_exec fn_sqlite3_exec = NULL;
static pfn_sqlite3_prepare_v2 fn_sqlite3_prepare_v2 = NULL;
static pfn_sqlite3_step fn_sqlite3_step = NULL;
static pfn_sqlite3_finalize fn_sqlite3_finalize = NULL;
static pfn_sqlite3_reset fn_sqlite3_reset = NULL;
static pfn_sqlite3_column_count fn_sqlite3_column_count = NULL;
static pfn_sqlite3_column_name fn_sqlite3_column_name = NULL;
static pfn_sqlite3_column_type fn_sqlite3_column_type = NULL;
static pfn_sqlite3_column_int64 fn_sqlite3_column_int64 = NULL;
static pfn_sqlite3_column_double fn_sqlite3_column_double = NULL;
static pfn_sqlite3_column_text fn_sqlite3_column_text = NULL;
static pfn_sqlite3_column_bytes fn_sqlite3_column_bytes = NULL;
static pfn_sqlite3_last_insert_rowid fn_sqlite3_last_insert_rowid = NULL;
static pfn_sqlite3_changes fn_sqlite3_changes = NULL;
static pfn_sqlite3_bind_text fn_sqlite3_bind_text = NULL;
static pfn_sqlite3_bind_int64 fn_sqlite3_bind_int64 = NULL;
static pfn_sqlite3_bind_double fn_sqlite3_bind_double = NULL;
static pfn_sqlite3_bind_null fn_sqlite3_bind_null = NULL;
static pfn_sqlite3_bind_parameter_index fn_sqlite3_bind_parameter_index = NULL;
static pfn_sqlite3_errmsg fn_sqlite3_errmsg = NULL;
static pfn_sqlite3_free fn_sqlite3_free = NULL;

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcast-function-type"
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

static int sph_sqlite_ensure_loaded(void) {
    int st = __atomic_load_n(&g_sph_sqlite_state, __ATOMIC_ACQUIRE);
    if (st == 2) {
        return (g_sph_sqlite_dll != NULL);
    }
    int expected = 0;
    if (!__atomic_compare_exchange_n(&g_sph_sqlite_state, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&g_sph_sqlite_state, __ATOMIC_ACQUIRE) != 2) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
        return (g_sph_sqlite_dll != NULL);
    }
#if defined(_WIN32)
    g_sph_sqlite_dll = SPH_LIB_OPEN("winsqlite3.dll");
    if (!g_sph_sqlite_dll) {
        g_sph_sqlite_dll = SPH_LIB_OPEN("libsqlite3-0.dll");
    }
    if (!g_sph_sqlite_dll) {
        g_sph_sqlite_dll = SPH_LIB_OPEN("sqlite3.dll");
    }
#else
    g_sph_sqlite_dll = SPH_LIB_OPEN("libsqlite3.so.0");
    if (!g_sph_sqlite_dll) g_sph_sqlite_dll = SPH_LIB_OPEN("libsqlite3.so");
    if (!g_sph_sqlite_dll) g_sph_sqlite_dll = SPH_LIB_OPEN("libsqlite3.dylib");
#endif
    if (!g_sph_sqlite_dll) {
        __atomic_store_n(&g_sph_sqlite_state, 2, __ATOMIC_RELEASE);
        return 0;
    }

    fn_sqlite3_open = (pfn_sqlite3_open)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_open");
    fn_sqlite3_close = (pfn_sqlite3_close)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_close");
    fn_sqlite3_exec = (pfn_sqlite3_exec)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_exec");
    fn_sqlite3_prepare_v2 = (pfn_sqlite3_prepare_v2)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_prepare_v2");
    fn_sqlite3_step = (pfn_sqlite3_step)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_step");
    fn_sqlite3_finalize = (pfn_sqlite3_finalize)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_finalize");
    fn_sqlite3_reset = (pfn_sqlite3_reset)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_reset");
    fn_sqlite3_column_count = (pfn_sqlite3_column_count)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_count");
    fn_sqlite3_column_name = (pfn_sqlite3_column_name)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_name");
    fn_sqlite3_column_type = (pfn_sqlite3_column_type)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_type");
    fn_sqlite3_column_int64 = (pfn_sqlite3_column_int64)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_int64");
    fn_sqlite3_column_double = (pfn_sqlite3_column_double)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_double");
    fn_sqlite3_column_text = (pfn_sqlite3_column_text)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_text");
    fn_sqlite3_column_bytes = (pfn_sqlite3_column_bytes)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_column_bytes");
    fn_sqlite3_last_insert_rowid = (pfn_sqlite3_last_insert_rowid)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_last_insert_rowid");
    fn_sqlite3_changes = (pfn_sqlite3_changes)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_changes");
    fn_sqlite3_bind_text = (pfn_sqlite3_bind_text)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_bind_text");
    fn_sqlite3_bind_int64 = (pfn_sqlite3_bind_int64)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_bind_int64");
    fn_sqlite3_bind_double = (pfn_sqlite3_bind_double)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_bind_double");
    fn_sqlite3_bind_null = (pfn_sqlite3_bind_null)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_bind_null");
    fn_sqlite3_bind_parameter_index = (pfn_sqlite3_bind_parameter_index)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_bind_parameter_index");
    fn_sqlite3_errmsg = (pfn_sqlite3_errmsg)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_errmsg");
    fn_sqlite3_free = (pfn_sqlite3_free)SPH_LIB_SYM(g_sph_sqlite_dll, "sqlite3_free");

    if (!(fn_sqlite3_open && fn_sqlite3_prepare_v2 && fn_sqlite3_step && fn_sqlite3_finalize)) {
        SPH_LIB_CLOSE(g_sph_sqlite_dll);
        g_sph_sqlite_dll = NULL;
        __atomic_store_n(&g_sph_sqlite_state, 2, __ATOMIC_RELEASE);
        return 0;
    }
    __atomic_store_n(&g_sph_sqlite_state, 2, __ATOMIC_RELEASE);
    return 1;
}

struct sph_pdo {
    void* db;
    char* dsn;
    int is_closed;
};

struct sph_pdo_statement {
    sph_pdo* pdo;
    void* stmt;
    char* sql;
    int has_stepped;
    int done;
    int64_t row_count;
};

static sph_pdo* sph_unwrap_pdo(void* pdo_ptr) {
    sph_object* obj = sph_unwrap_object(pdo_ptr);
    if (obj) {
        return sph_handle_registry_has(obj->native_instance, SPH_HND_PDO)
                   ? (sph_pdo*)obj->native_instance
                   : NULL;
    }
    return sph_handle_registry_has(pdo_ptr, SPH_HND_PDO) ? (sph_pdo*)pdo_ptr : NULL;
}

static sph_pdo_statement* sph_unwrap_stmt(void* stmt_ptr) {
    sph_object* obj = sph_unwrap_object(stmt_ptr);
    if (obj) {
        return sph_handle_registry_has(obj->native_instance, SPH_HND_STMT)
                   ? (sph_pdo_statement*)obj->native_instance
                   : NULL;
    }
    return sph_handle_registry_has(stmt_ptr, SPH_HND_STMT) ? (sph_pdo_statement*)stmt_ptr : NULL;
}

void* sph_pdo_open(const char* dsn, const char* username, const char* password) {
    (void)username; (void)password;
    if (!sph_sqlite_ensure_loaded()) {
        sph_panic("PDO: SQLite library (winsqlite3.dll / sqlite3.dll) not available");
    }
    char* raw_dsn = sph_dup_raw_string(dsn);
    const char* path = raw_dsn && raw_dsn[0] != '\0' ? raw_dsn : ":memory:";
    if (strncmp(path, "sqlite:", 7) == 0) {
        path += 7;
    }
    sph_pdo* pdo = (sph_pdo*)malloc(sizeof(sph_pdo));
    if (!pdo) {
        free(raw_dsn);
        sph_panic("out of memory creating PDO instance");
    }
    pdo->db = NULL;
    pdo->dsn = strdup(raw_dsn && raw_dsn[0] != '\0' ? raw_dsn : ":memory:");
    pdo->is_closed = 0;

    int rc = fn_sqlite3_open(path, &pdo->db);
    free(raw_dsn);
    if (rc != SQLITE_OK) {
        const char* err = (fn_sqlite3_errmsg && pdo->db) ? fn_sqlite3_errmsg(pdo->db) : "failed to open database";
        char buf[256];
        snprintf(buf, sizeof(buf), "PDOException: %s", err ? err : "failed to open database");
        if (pdo->db && fn_sqlite3_close) fn_sqlite3_close(pdo->db);
        if (pdo->dsn) free(pdo->dsn);
        free(pdo);
        sph_panic(buf);
    }
    sph_handle_registry_add(pdo, SPH_HND_PDO);
    return sph_value_create_object("PDO", pdo);
}

void sph_pdo_close(void* pdo_ptr) {
    sph_pdo* pdo = sph_unwrap_pdo(pdo_ptr);
    if (pdo && !pdo->is_closed && pdo->db) {
        if (fn_sqlite3_close) fn_sqlite3_close(pdo->db);
        pdo->db = NULL;
        pdo->is_closed = 1;
    }
}

int64_t sph_pdo_exec(void* pdo_ptr, const char* sql) {
    sph_pdo* pdo = sph_unwrap_pdo(pdo_ptr);
    if (!pdo || !pdo->db || pdo->is_closed) return -1;
    char* raw_sql = sph_dup_raw_string(sql);
    if (!raw_sql || !raw_sql[0]) {
        free(raw_sql);
        return 0;
    }

    char* errmsg = NULL;
    int rc = fn_sqlite3_exec(pdo->db, raw_sql, NULL, NULL, &errmsg);
    free(raw_sql);
    if (errmsg) {
        if (fn_sqlite3_free) fn_sqlite3_free(errmsg);
    }
    if (rc != SQLITE_OK) {
        return -1;
    }
    return fn_sqlite3_changes ? (int64_t)fn_sqlite3_changes(pdo->db) : 0;
}

void* sph_pdo_prepare(void* pdo_ptr, const char* sql) {
    sph_pdo* pdo = sph_unwrap_pdo(pdo_ptr);
    char* raw_sql = sph_dup_raw_string(sql);
    if (!pdo || !pdo->db || pdo->is_closed || !raw_sql || !raw_sql[0]) {
        free(raw_sql);
        return sph_value_create_null();
    }

    void* stmt = NULL;
    int rc = fn_sqlite3_prepare_v2(pdo->db, raw_sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK || !stmt) {
        free(raw_sql);
        return sph_value_create_null();
    }

    sph_pdo_statement* pdo_stmt = (sph_pdo_statement*)malloc(sizeof(sph_pdo_statement));
    if (!pdo_stmt) {
        if (fn_sqlite3_finalize) fn_sqlite3_finalize(stmt);
        free(raw_sql);
        sph_panic("out of memory creating PDOStatement");
    }
    pdo_stmt->pdo = pdo;
    pdo_stmt->stmt = stmt;
    pdo_stmt->sql = raw_sql;
    pdo_stmt->has_stepped = 0;
    pdo_stmt->done = 0;
    pdo_stmt->row_count = 0;
    sph_handle_registry_add(pdo_stmt, SPH_HND_STMT);

    return sph_value_create_object("PDOStatement", pdo_stmt);
}

void* sph_pdo_query(void* pdo_ptr, const char* sql) {
    void* stmt_obj = sph_pdo_prepare(pdo_ptr, sql);
    if (sph_value_get_type(stmt_obj) == SPH_TYPE_NULL) {
        return stmt_obj;
    }
    sph_pdostatement_execute(stmt_obj, NULL);
    return stmt_obj;
}

int32_t sph_pdostatement_execute(void* stmt_ptr, void* params_arr_or_val) {
    sph_pdo_statement* stmt = sph_unwrap_stmt(stmt_ptr);
    if (!stmt || !stmt->stmt) return 0;

    if (fn_sqlite3_reset) fn_sqlite3_reset(stmt->stmt);
    stmt->has_stepped = 0;
    stmt->done = 0;
    stmt->row_count = 0;

    if (params_arr_or_val) {
        sph_array* arr = NULL;
        sph_value* v = sph_as_value(params_arr_or_val);
        if (v && v->type == SPH_TYPE_ARRAY) {
            arr = sph_get_or_vivify_array(v->data.a, 0);
        } else if (v && v->type == SPH_TYPE_OBJECT) {
            sph_object* obj = sph_unwrap_object(params_arr_or_val);
            if (obj) arr = obj->properties;
        } else if (!v) {
            arr = sph_get_or_vivify_array(params_arr_or_val, 0);
        }
        if (arr && arr->head) {
            for (sph_array_entry* cur = arr->head; cur != NULL; cur = cur->next) {
                int idx = 0;
                if (!cur->is_string_key) {
                    idx = (int)cur->int_key + 1; // 1-based index for SQLite ?
                } else if (cur->str_key && fn_sqlite3_bind_parameter_index) {
                    idx = fn_sqlite3_bind_parameter_index(stmt->stmt, cur->str_key);
                    if (idx == 0 && cur->str_key[0] != ':') {
                        char named[128];
                        snprintf(named, sizeof(named), ":%s", cur->str_key);
                        idx = fn_sqlite3_bind_parameter_index(stmt->stmt, named);
                    }
                }
                if (idx > 0) {
                    sph_value tmp_val;
                    sph_value* val = sph_decode_value(cur->val, &tmp_val);
                    if (!cur->val || (val && val->type == SPH_TYPE_NULL)) {
                        if (fn_sqlite3_bind_null) fn_sqlite3_bind_null(stmt->stmt, idx);
                    } else if (val && val->type == SPH_TYPE_INT) {
                        if (fn_sqlite3_bind_int64) fn_sqlite3_bind_int64(stmt->stmt, idx, val->data.i);
                    } else if (val && val->type == SPH_TYPE_FLOAT) {
                        if (fn_sqlite3_bind_double) fn_sqlite3_bind_double(stmt->stmt, idx, val->data.f);
                    } else if (val && val->type == SPH_TYPE_BOOL) {
                        if (fn_sqlite3_bind_int64) fn_sqlite3_bind_int64(stmt->stmt, idx, val->data.b ? 1 : 0);
                    } else {
                        char* s = sph_value_to_string(cur->val);
                        if (fn_sqlite3_bind_text) fn_sqlite3_bind_text(stmt->stmt, idx, s ? s : "", -1, SQLITE_TRANSIENT);
                        if (s) free(s);
                    }
                }
            }
        }
    }

    int cols = fn_sqlite3_column_count ? fn_sqlite3_column_count(stmt->stmt) : 0;
    if (cols == 0) {
        // Non-query statement (INSERT, UPDATE, DELETE, etc.)
        int rc = fn_sqlite3_step ? fn_sqlite3_step(stmt->stmt) : SQLITE_DONE;
        stmt->done = 1;
        if (stmt->pdo && stmt->pdo->db && fn_sqlite3_changes) {
            stmt->row_count = (int64_t)fn_sqlite3_changes(stmt->pdo->db);
        }
        return (rc == SQLITE_DONE || rc == SQLITE_OK || rc == SQLITE_ROW) ? 1 : 0;
    }

    return 1;
}

void* sph_pdostatement_fetch(void* stmt_ptr, int32_t mode) {
    sph_pdo_statement* stmt = sph_unwrap_stmt(stmt_ptr);
    if (!stmt || !stmt->stmt || stmt->done) return sph_value_create_bool(0);

    int rc = fn_sqlite3_step(stmt->stmt);
    if (rc != SQLITE_ROW) {
        stmt->done = 1;
        return sph_value_create_bool(0);
    }
    stmt->has_stepped = 1;
    stmt->row_count++;

    int cols = fn_sqlite3_column_count ? fn_sqlite3_column_count(stmt->stmt) : 0;
    sph_array* row = (sph_array*)sph_array_create();

    for (int i = 0; i < cols; ++i) {
        const char* col_name = fn_sqlite3_column_name ? fn_sqlite3_column_name(stmt->stmt, i) : "";
        int col_type = fn_sqlite3_column_type ? fn_sqlite3_column_type(stmt->stmt, i) : SQLITE_TEXT;
        void* val = NULL;
        switch (col_type) {
            case SQLITE_INTEGER:
                val = sph_value_create_int(fn_sqlite3_column_int64 ? fn_sqlite3_column_int64(stmt->stmt, i) : 0);
                break;
            case SQLITE_FLOAT:
                val = sph_value_create_float(fn_sqlite3_column_double ? fn_sqlite3_column_double(stmt->stmt, i) : 0.0);
                break;
            case SQLITE_NULL:
                val = sph_value_create_null();
                break;
            case SQLITE_TEXT:
            default: {
                const char* txt = fn_sqlite3_column_text ? (const char*)fn_sqlite3_column_text(stmt->stmt, i) : "";
                val = sph_value_create_string(txt ? txt : "");
                break;
            }
        }
        int want_assoc = (mode == SPH_PDO_FETCH_ASSOC || mode == SPH_PDO_FETCH_BOTH || mode == 0);
        int want_num = (mode == SPH_PDO_FETCH_NUM || mode == SPH_PDO_FETCH_BOTH);
        if (want_assoc && want_num) {
            void* num_copy = sph_value_clone_for_copy(val, 0);
            sph_array_set_kv(row, 1, 0, col_name ? col_name : "", val);
            sph_array_set_kv(row, 0, i, "", num_copy);
        } else if (want_assoc) {
            sph_array_set_kv(row, 1, 0, col_name ? col_name : "", val);
        } else if (want_num) {
            sph_array_set_kv(row, 0, i, "", val);
        } else {
            sph_value_destroy(val);
        }
    }

    return sph_value_create_array(row);
}

void* sph_pdostatement_fetch_all(void* stmt_ptr, int32_t mode) {
    sph_array* all = (sph_array*)sph_array_create();
    while (1) {
        void* row = sph_pdostatement_fetch(stmt_ptr, mode);
        if (!sph_value_to_bool(row)) {
            sph_value_destroy(row);
            break;
        }
        sph_array_append(all, row);
    }
    return sph_value_create_array(all);
}

int64_t sph_pdostatement_row_count(void* stmt_ptr) {
    sph_pdo_statement* stmt = sph_unwrap_stmt(stmt_ptr);
    return stmt ? stmt->row_count : 0;
}

int32_t sph_pdostatement_column_count(void* stmt_ptr) {
    sph_pdo_statement* stmt = sph_unwrap_stmt(stmt_ptr);
    return (stmt && stmt->stmt && fn_sqlite3_column_count) ? fn_sqlite3_column_count(stmt->stmt) : 0;
}

void sph_pdostatement_close(void* stmt_ptr) {
    sph_object* obj = sph_unwrap_object(stmt_ptr);
    sph_pdo_statement* stmt = sph_unwrap_stmt(stmt_ptr);
    if (stmt && sph_handle_registry_remove(stmt, SPH_HND_STMT)) {
        if (obj) obj->native_instance = NULL;
        if (stmt->stmt && fn_sqlite3_finalize) {
            fn_sqlite3_finalize(stmt->stmt);
            stmt->stmt = NULL;
        }
        if (stmt->sql) {
            free(stmt->sql);
            stmt->sql = NULL;
        }
        free(stmt);
    }
}

int64_t sph_pdo_last_insert_id(void* pdo_ptr) {
    sph_pdo* pdo = sph_unwrap_pdo(pdo_ptr);
    return (pdo && pdo->db && !pdo->is_closed && fn_sqlite3_last_insert_rowid) ? fn_sqlite3_last_insert_rowid(pdo->db) : 0;
}

// ============================================================================
// HTTP Client (cURL & WinHTTP Interoperability)
// ============================================================================

typedef struct sph_curl_header_entry {
    char* header;
    struct sph_curl_header_entry* next;
} sph_curl_header_entry;

typedef struct sph_curl_handle {
    char* url;
    int is_post;
    char* post_fields;
    char* custom_request;
    int return_transfer;
    int timeout_sec;
    sph_curl_header_entry* headers;
    int64_t http_code;
    char* response_body;
    int response_len;
} sph_curl_handle;

static sph_curl_handle* sph_unwrap_curl(void* ch) {
    sph_object* obj = sph_unwrap_object(ch);
    if (obj) {
        return sph_handle_registry_has(obj->native_instance, SPH_HND_CURL)
                   ? (sph_curl_handle*)obj->native_instance
                   : NULL;
    }
    return sph_handle_registry_has(ch, SPH_HND_CURL) ? (sph_curl_handle*)ch : NULL;
}

static int sph_curl_header_safe(const char* s) {
    if (!s) return 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p == '\r' || *p == '\n' || (*p < 0x20 && *p != '\t') || *p == 0x7f) return 0;
    }
    return 1;
}

void* sph_curl_init(const char* url) {
    sph_curl_handle* h = (sph_curl_handle*)calloc(1, sizeof(sph_curl_handle));
    if (!h) sph_panic("out of memory creating cURL handle");
    char* raw_url = url ? sph_dup_raw_string(url) : NULL;
    if (raw_url && raw_url[0]) {
        h->url = raw_url;
    } else {
        free(raw_url);
    }
    h->return_transfer = 0;
    h->timeout_sec = 30;
    h->http_code = 0;
    sph_handle_registry_add(h, SPH_HND_CURL);
    return sph_value_create_object("CurlHandle", h);
}

int32_t sph_curl_setopt(void* ch, int32_t opt, void* val_ptr) {
    sph_curl_handle* h = sph_unwrap_curl(ch);
    if (!h) return 0;

    switch (opt) {
        case SPH_CURLOPT_URL:
            if (h->url) free(h->url);
            h->url = sph_dup_raw_string(val_ptr);
            break;
        case SPH_CURLOPT_RETURNTRANSFER:
            h->return_transfer = sph_value_to_bool(val_ptr);
            break;
        case SPH_CURLOPT_POST:
            h->is_post = sph_value_to_bool(val_ptr);
            break;
        case SPH_CURLOPT_POSTFIELDS:
            if (h->post_fields) free(h->post_fields);
            h->post_fields = sph_dup_raw_string(val_ptr);
            h->is_post = 1;
            break;
        case SPH_CURLOPT_TIMEOUT:
            h->timeout_sec = (int)sph_value_to_int(val_ptr);
            break;
        case SPH_CURLOPT_CUSTOMREQUEST:
            if (h->custom_request) free(h->custom_request);
            h->custom_request = sph_dup_raw_string(val_ptr);
            break;
        case SPH_CURLOPT_HTTPHEADER: {
            sph_array* arr = sph_get_or_vivify_array(val_ptr, 0);
            if (arr && arr->head) {
                for (sph_array_entry* cur = arr->head; cur != NULL; cur = cur->next) {
                    char* hdr_str = sph_value_to_string(cur->val);
                    if (hdr_str && hdr_str[0] && sph_curl_header_safe(hdr_str)) {
                        sph_curl_header_entry* e = (sph_curl_header_entry*)malloc(sizeof(sph_curl_header_entry));
                        if (e) {
                            e->header = strdup(hdr_str);
                            if (e->header) {
                                e->next = h->headers;
                                h->headers = e;
                            } else {
                                free(e);
                            }
                        }
                    }
                    if (hdr_str) free(hdr_str);
                }
            }
            break;
        }
        default:
            break;
    }
    return 1;
}

void* sph_curl_exec(void* ch) {
    sph_curl_handle* h = sph_unwrap_curl(ch);
    if (!h || !h->url || !h->url[0]) {
        if (h) h->http_code = 0;
        return sph_value_create_bool(0);
    }

    h->http_code = 0;
    if (h->response_body) {
        free(h->response_body);
        h->response_body = NULL;
        h->response_len = 0;
    }

    int is_mock = (strncmp(h->url, "http://mock/", 12) == 0 ||
                   strncmp(h->url, "https://mock/", 13) == 0 ||
                   strncmp(h->url, "mock://", 7) == 0);
    int is_http = (strncmp(h->url, "http://", 7) == 0 || strncmp(h->url, "https://", 8) == 0);
    if (!is_mock && !is_http) {
        return sph_value_create_bool(0);
    }

    if (is_mock) {
        h->http_code = 200;
        char mock_buf[1024];
        if (h->is_post && h->post_fields) {
            snprintf(mock_buf, sizeof(mock_buf),
                     "{\"status\":\"ok\",\"action\":\"created\",\"received\":\"%s\"}",
                     h->post_fields);
        } else {
            snprintf(mock_buf, sizeof(mock_buf),
                     "{\"status\":\"ok\",\"message\":\"SantientPHP HTTP service active\",\"url\":\"%s\"}",
                     h->url);
        }
        h->response_body = strdup(mock_buf);
        h->response_len = h->response_body ? (int)strlen(mock_buf) : 0;
        if (h->return_transfer) {
            return sph_value_create_string_len(h->response_body ? h->response_body : "", h->response_len);
        }
        if (h->response_body && h->response_len > 0) {
            fwrite(h->response_body, 1, (size_t)h->response_len, stdout);
        }
        return sph_value_create_bool(1);
    }

    char* flat_headers = NULL;
    if (h->headers) {
        size_t total_hdr_len = 1;
        for (sph_curl_header_entry* e = h->headers; e != NULL; e = e->next) {
            if (e->header) total_hdr_len += strlen(e->header) + 2;
        }
        flat_headers = (char*)malloc(total_hdr_len);
        if (flat_headers) {
            size_t pos = 0;
            for (sph_curl_header_entry* e = h->headers; e != NULL; e = e->next) {
                if (e->header) {
                    size_t hl = strlen(e->header);
                    memcpy(flat_headers + pos, e->header, hl);
                    pos += hl;
                    flat_headers[pos++] = '\r';
                    flat_headers[pos++] = '\n';
                }
            }
            flat_headers[pos] = '\0';
        }
    }

    const char* method = (h->custom_request && h->custom_request[0])
                             ? h->custom_request
                             : (h->is_post ? "POST" : "GET");
    const char* body = (h->is_post || (h->post_fields && h->post_fields[0])) ? h->post_fields : NULL;

    int64_t status_code = 0;
    char* resp_body = NULL;
    int64_t resp_len = 0;
    int32_t rc = sph_http_raw_request(h->url, method, flat_headers, body,
                                      (int32_t)h->timeout_sec, &status_code, &resp_body, &resp_len);
    if (flat_headers) free(flat_headers);

    if (rc != 0) {
        if (resp_body) free(resp_body);
        h->http_code = 0;
        return sph_value_create_bool(0);
    }

    h->http_code = status_code;
    h->response_body = resp_body;
    h->response_len = (int)resp_len;

    if (h->return_transfer) {
        return sph_value_create_string_len(h->response_body ? h->response_body : "", resp_len);
    }
    if (h->response_body && resp_len > 0) {
        fwrite(h->response_body, 1, (size_t)resp_len, stdout);
    }
    return sph_value_create_bool(1);
}

void* sph_curl_getinfo(void* ch, int32_t opt) {
    (void)opt;
    sph_curl_handle* h = sph_unwrap_curl(ch);
    return sph_value_create_int(h ? h->http_code : 0);
}

void sph_curl_close(void* ch) {
    sph_object* obj = sph_unwrap_object(ch);
    sph_curl_handle* h = sph_unwrap_curl(ch);
    if (h && sph_handle_registry_remove(h, SPH_HND_CURL)) {
        if (obj) obj->native_instance = NULL;
        if (h->url) free(h->url);
        if (h->post_fields) free(h->post_fields);
        if (h->custom_request) free(h->custom_request);
        if (h->response_body) free(h->response_body);
        sph_curl_header_entry* cur = h->headers;
        while (cur) {
            sph_curl_header_entry* next = cur->next;
            if (cur->header) free(cur->header);
            free(cur);
            cur = next;
        }
        free(h);
    }
}

void sph_object_destroy(void* obj_ptr) {
    if (!obj_ptr) return;
    if (!sph_handle_registry_remove(obj_ptr, SPH_HND_OBJECT)) return;
    sph_object* obj = (sph_object*)obj_ptr;
    if (obj->native_instance && obj->class_name) {
        if (strcmp(obj->class_name, "PDO") == 0) {
            if (sph_handle_registry_remove(obj->native_instance, SPH_HND_PDO)) {
                sph_pdo* pdo = (sph_pdo*)obj->native_instance;
                if (!pdo->is_closed && pdo->db && fn_sqlite3_close) {
                    fn_sqlite3_close(pdo->db);
                    pdo->db = NULL;
                    pdo->is_closed = 1;
                }
                if (pdo->dsn) free(pdo->dsn);
                free(pdo);
            }
            obj->native_instance = NULL;
        } else if (strcmp(obj->class_name, "PDOStatement") == 0) {
            if (sph_handle_registry_has(obj->native_instance, SPH_HND_STMT)) {
                sph_pdostatement_close(obj->native_instance);
            }
            obj->native_instance = NULL;
        } else if (strcmp(obj->class_name, "CurlHandle") == 0) {
            if (sph_handle_registry_has(obj->native_instance, SPH_HND_CURL)) {
                sph_curl_close(obj->native_instance);
            }
            obj->native_instance = NULL;
        }
    }
    if (obj->class_name) free(obj->class_name);
    if (obj->properties) sph_array_destroy(obj->properties);
    free(obj);
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

static char* sph_compat_http_get(const char* url) {
    void* ch = sph_curl_init(url);
    sph_curl_setopt(ch, SPH_CURLOPT_RETURNTRANSFER, sph_value_create_bool(1));
    void* res = sph_curl_exec(ch);
    char* ret = NULL;
    if (sph_is_bool(res) && !sph_value_to_bool(res)) {
        ret = strdup("");
    } else {
        ret = sph_value_to_string(res);
    }
    sph_value_destroy(res);
    sph_curl_close(ch);
    sph_value_destroy(ch);
    return ret ? ret : strdup("");
}



#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor))
static void sph_compat_init_hook(void) {
    sph_register_http_get_hook(sph_compat_http_get);
}
#endif
