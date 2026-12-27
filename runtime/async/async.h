#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// Concurrency, Threading, and Atomics
// ============================================================================

typedef struct sph_atomic_i32 {
    int32_t value;
} sph_atomic_i32;

typedef struct sph_atomic_i64 {
    int64_t value;
} sph_atomic_i64;

typedef struct sph_atomic_bool {
    uint8_t value;
} sph_atomic_bool;

// Memory ordering models
#define SPH_MEMORDER_RELAXED 0
#define SPH_MEMORDER_ACQUIRE 1
#define SPH_MEMORDER_RELEASE 2
#define SPH_MEMORDER_ACQ_REL 3
#define SPH_MEMORDER_SEQ_CST 4

// Atomics for i32
int32_t sph_atomic_load_i32(void* atomic_ptr, int32_t order);
void sph_atomic_store_i32(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_fetch_add_i32(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_fetch_sub_i32(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_exchange_i32(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_compare_exchange_i32(void* atomic_ptr, int32_t expected, int32_t desired, int32_t succ_order, int32_t fail_order);

// Atomics for i64
int64_t sph_atomic_load_i64(void* atomic_ptr, int32_t order);
void sph_atomic_store_i64(void* atomic_ptr, int64_t val, int32_t order);
int64_t sph_atomic_fetch_add_i64(void* atomic_ptr, int64_t val, int32_t order);
int64_t sph_atomic_fetch_sub_i64(void* atomic_ptr, int64_t val, int32_t order);
int64_t sph_atomic_exchange_i64(void* atomic_ptr, int64_t val, int32_t order);
int32_t sph_atomic_compare_exchange_i64(void* atomic_ptr, int64_t expected, int64_t desired, int32_t succ_order, int32_t fail_order);

// Atomics for bool
int32_t sph_atomic_load_bool(void* atomic_ptr, int32_t order);
void sph_atomic_store_bool(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_exchange_bool(void* atomic_ptr, int32_t val, int32_t order);
int32_t sph_atomic_compare_exchange_bool(void* atomic_ptr, int32_t expected, int32_t desired, int32_t succ_order, int32_t fail_order);

// Native Threading via Platform Abstraction Layer (PAL)
void* sph_thread_spawn(void* fn_ptr, void* arg);
void sph_thread_join(void* thread_handle);
void sph_thread_sleep_ms(int32_t ms);

// Mutual Exclusion (Mutex)
void* sph_mutex_create(void);
void sph_mutex_lock(void* mutex_ptr);
void sph_mutex_unlock(void* mutex_ptr);
void sph_mutex_destroy(void* mutex_ptr);

// Coroutine, Promise & EventLoop Subsystem
typedef enum sph_promise_state {
    SPH_PROMISE_PENDING = 0,
    SPH_PROMISE_FULFILLED = 1,
    SPH_PROMISE_REJECTED = 2,
    SPH_PROMISE_CANCELLED = 3
} sph_promise_state;

typedef struct sph_promise {
    int32_t state;
    int32_t ref_count;
    void* value;
    void* error;
    void* cancel_token;
    void** waiting_fibers;
    int32_t waiting_count;
    int32_t waiting_capacity;
} sph_promise;

typedef struct sph_cancel_token {
    int32_t cancelled;
    int32_t ref_count;
} sph_cancel_token;

void* sph_cancel_token_create(void);
void sph_cancel_token_cancel(void* token_ptr);
int32_t sph_cancel_token_is_cancelled(void* token_ptr);
void sph_cancel_token_destroy(void* token_ptr);

void* sph_promise_create(void);
void sph_promise_retain(void* promise_ptr);
void sph_promise_release(void* promise_ptr);
void sph_promise_resolve(void* promise_ptr, void* value);
void sph_promise_reject(void* promise_ptr, void* error);
void sph_promise_cancel(void* promise_ptr);
void sph_promise_set_cancel_token(void* promise_ptr, void* token_ptr);
int32_t sph_promise_is_ready(void* promise_ptr);
int32_t sph_promise_is_rejected(void* promise_ptr);
int32_t sph_promise_is_cancelled(void* promise_ptr);
void* sph_promise_get_value(void* promise_ptr);
void* sph_promise_get_error(void* promise_ptr);
void* sph_promise_await(void* promise_ptr);
void* sph_promise_await_result(void* promise_ptr);
void sph_promise_destroy(void* promise_ptr);

void sph_event_loop_init(void);
void* sph_event_loop_spawn(void* fn_ptr, void* arg);
void sph_event_loop_yield(void);
void sph_event_loop_run(void);
void sph_event_loop_shutdown(void);

typedef int32_t (*sph_event_loop_pump_hook_fn)(void);
void sph_event_loop_set_pump_hook(sph_event_loop_pump_hook_fn hook);

#ifdef __cplusplus
}
#endif

