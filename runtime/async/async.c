#if !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 600
#endif
#endif
#endif

#include "async.h"
#include "../core/core.h"
#include "../pal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <setjmp.h>

#ifndef SPH_TLS
#if defined(_MSC_VER)
#define SPH_TLS __declspec(thread)
#else
#define SPH_TLS __thread
#endif
#endif

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__)) && !defined(__APPLE__) && !defined(_WIN32)
typedef void* sph_async_jmp_buf[5];
#define SPH_ASYNC_SETJMP(buf) __builtin_setjmp(buf)
#define SPH_ASYNC_LONGJMP(buf) __builtin_longjmp(buf, 1)
#else
typedef jmp_buf sph_async_jmp_buf;
#define SPH_ASYNC_SETJMP(buf) setjmp(buf)
#define SPH_ASYNC_LONGJMP(buf) longjmp(buf, 1)
#endif

#if !defined(_WIN32)
#include <ucontext.h>
#if !defined(__EMSCRIPTEN__)
#include <sys/mman.h>
#include <unistd.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif
#endif

// ============================================================================
// Concurrency, Threading, and Atomics (Phase 11 Milestone 11A)
// ============================================================================

static inline int sph_map_mem_order(int32_t order) {
    switch (order) {
        case SPH_MEMORDER_RELAXED: return __ATOMIC_RELAXED;
        case SPH_MEMORDER_ACQUIRE: return __ATOMIC_ACQUIRE;
        case SPH_MEMORDER_RELEASE: return __ATOMIC_RELEASE;
        case SPH_MEMORDER_ACQ_REL: return __ATOMIC_ACQ_REL;
        case SPH_MEMORDER_SEQ_CST:
        default:                   return __ATOMIC_SEQ_CST;
    }
}

// Atomics for i32
int32_t sph_atomic_load_i32(void* atomic_ptr, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_load_n((int32_t*)atomic_ptr, sph_map_mem_order(order));
}

void sph_atomic_store_i32(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return;
    int ord = sph_map_mem_order(order);
    if (ord == __ATOMIC_ACQUIRE || ord == __ATOMIC_ACQ_REL) ord = __ATOMIC_RELAXED;
    __atomic_store_n((int32_t*)atomic_ptr, val, ord);
}

int32_t sph_atomic_fetch_add_i32(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_fetch_add((int32_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int32_t sph_atomic_fetch_sub_i32(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_fetch_sub((int32_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int32_t sph_atomic_exchange_i32(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_exchange_n((int32_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int32_t sph_atomic_compare_exchange_i32(void* atomic_ptr, int32_t expected, int32_t desired, int32_t succ_order, int32_t fail_order) {
    if (!atomic_ptr) return 0;
    int32_t exp = expected;
    int s_ord = sph_map_mem_order(succ_order);
    int f_ord = sph_map_mem_order(fail_order);
    if (f_ord > s_ord) f_ord = s_ord;
    if (f_ord == __ATOMIC_RELEASE) f_ord = __ATOMIC_RELAXED;
    if (f_ord == __ATOMIC_ACQ_REL) f_ord = __ATOMIC_ACQUIRE;
    bool success = __atomic_compare_exchange_n((int32_t*)atomic_ptr, &exp, desired, 0, s_ord, f_ord);
    return success ? 1 : 0;
}

// Atomics for i64
int64_t sph_atomic_load_i64(void* atomic_ptr, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_load_n((int64_t*)atomic_ptr, sph_map_mem_order(order));
}

void sph_atomic_store_i64(void* atomic_ptr, int64_t val, int32_t order) {
    if (!atomic_ptr) return;
    int ord = sph_map_mem_order(order);
    if (ord == __ATOMIC_ACQUIRE || ord == __ATOMIC_ACQ_REL) ord = __ATOMIC_RELAXED;
    __atomic_store_n((int64_t*)atomic_ptr, val, ord);
}

int64_t sph_atomic_fetch_add_i64(void* atomic_ptr, int64_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_fetch_add((int64_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int64_t sph_atomic_fetch_sub_i64(void* atomic_ptr, int64_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_fetch_sub((int64_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int64_t sph_atomic_exchange_i64(void* atomic_ptr, int64_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_exchange_n((int64_t*)atomic_ptr, val, sph_map_mem_order(order));
}

int32_t sph_atomic_compare_exchange_i64(void* atomic_ptr, int64_t expected, int64_t desired, int32_t succ_order, int32_t fail_order) {
    if (!atomic_ptr) return 0;
    int64_t exp = expected;
    int s_ord = sph_map_mem_order(succ_order);
    int f_ord = sph_map_mem_order(fail_order);
    if (f_ord > s_ord) f_ord = s_ord;
    if (f_ord == __ATOMIC_RELEASE) f_ord = __ATOMIC_RELAXED;
    if (f_ord == __ATOMIC_ACQ_REL) f_ord = __ATOMIC_ACQUIRE;
    bool success = __atomic_compare_exchange_n((int64_t*)atomic_ptr, &exp, desired, 0, s_ord, f_ord);
    return success ? 1 : 0;
}

// Atomics for bool
int32_t sph_atomic_load_bool(void* atomic_ptr, int32_t order) {
    if (!atomic_ptr) return 0;
    return __atomic_load_n((uint8_t*)atomic_ptr, sph_map_mem_order(order)) ? 1 : 0;
}

void sph_atomic_store_bool(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return;
    int ord = sph_map_mem_order(order);
    if (ord == __ATOMIC_ACQUIRE || ord == __ATOMIC_ACQ_REL) ord = __ATOMIC_RELAXED;
    uint8_t v = val ? 1 : 0;
    __atomic_store_n((uint8_t*)atomic_ptr, v, ord);
}

int32_t sph_atomic_exchange_bool(void* atomic_ptr, int32_t val, int32_t order) {
    if (!atomic_ptr) return 0;
    uint8_t v = val ? 1 : 0;
    return __atomic_exchange_n((uint8_t*)atomic_ptr, v, sph_map_mem_order(order)) ? 1 : 0;
}

int32_t sph_atomic_compare_exchange_bool(void* atomic_ptr, int32_t expected, int32_t desired, int32_t succ_order, int32_t fail_order) {
    if (!atomic_ptr) return 0;
    uint8_t exp = expected ? 1 : 0;
    uint8_t des = desired ? 1 : 0;
    int s_ord = sph_map_mem_order(succ_order);
    int f_ord = sph_map_mem_order(fail_order);
    if (f_ord > s_ord) f_ord = s_ord;
    if (f_ord == __ATOMIC_RELEASE) f_ord = __ATOMIC_RELAXED;
    if (f_ord == __ATOMIC_ACQ_REL) f_ord = __ATOMIC_ACQUIRE;
    bool success = __atomic_compare_exchange_n((uint8_t*)atomic_ptr, &exp, des, 0, s_ord, f_ord);
    return success ? 1 : 0;
}

// ============================================================================
// Native Threading via Platform Abstraction Layer (PAL)
// ============================================================================

typedef struct sph_thread_start_info {
    void* fn_ptr;
    void* arg;
} sph_thread_start_info;

#if defined(_WIN32)

static DWORD WINAPI sph_thread_trampoline(LPVOID lpParam) {
    sph_thread_start_info* info = (sph_thread_start_info*)lpParam;
    void* fn_ptr = info->fn_ptr;
    void* arg = info->arg;
    free(info);

    typedef void* (*sph_thread_fn)(void*);
    sph_thread_fn func = (sph_thread_fn)(intptr_t)fn_ptr;
    func(arg);
    return 0;
}

void* sph_thread_spawn(void* fn_ptr, void* arg) {
    if (!fn_ptr) return NULL;
    sph_thread_start_info* info = (sph_thread_start_info*)malloc(sizeof(sph_thread_start_info));
    if (!info) return NULL;
    info->fn_ptr = fn_ptr;
    info->arg = arg;
    HANDLE hThread = CreateThread(NULL, 0, sph_thread_trampoline, info, 0, NULL);
    if (!hThread) {
        free(info);
        return NULL;
    }
    return (void*)hThread;
}

void sph_thread_join(void* thread_handle) {
    if (!thread_handle) return;
    HANDLE hThread = (HANDLE)thread_handle;
    WaitForSingleObject(hThread, INFINITE);
    CloseHandle(hThread);
}

void sph_thread_sleep_ms(int32_t ms) {
    if (ms > 0) {
        Sleep((DWORD)ms);
    }
}

typedef struct sph_mutex {
    CRITICAL_SECTION cs;
} sph_mutex;

void* sph_mutex_create(void) {
    sph_mutex* m = (sph_mutex*)malloc(sizeof(sph_mutex));
    if (!m) return NULL;
    InitializeCriticalSection(&m->cs);
    return (void*)m;
}

void sph_mutex_lock(void* mutex_ptr) {
    if (!mutex_ptr) return;
    EnterCriticalSection(&((sph_mutex*)mutex_ptr)->cs);
}

void sph_mutex_unlock(void* mutex_ptr) {
    if (!mutex_ptr) return;
    LeaveCriticalSection(&((sph_mutex*)mutex_ptr)->cs);
}

void sph_mutex_destroy(void* mutex_ptr) {
    if (!mutex_ptr) return;
    DeleteCriticalSection(&((sph_mutex*)mutex_ptr)->cs);
    free(mutex_ptr);
}

#else

static void* sph_posix_thread_trampoline(void* param) {
    sph_thread_start_info* info = (sph_thread_start_info*)param;
    void* fn_ptr = info->fn_ptr;
    void* arg = info->arg;
    free(info);

    typedef void* (*sph_thread_fn)(void*);
    sph_thread_fn func = (sph_thread_fn)(intptr_t)fn_ptr;
    func(arg);
    return NULL;
}

void* sph_thread_spawn(void* fn_ptr, void* arg) {
    if (!fn_ptr) return NULL;
    sph_thread_start_info* info = (sph_thread_start_info*)malloc(sizeof(sph_thread_start_info));
    if (!info) return NULL;
    info->fn_ptr = fn_ptr;
    info->arg = arg;

    pthread_t* tid = (pthread_t*)malloc(sizeof(pthread_t));
    if (!tid) {
        free(info);
        return NULL;
    }
    if (pthread_create(tid, NULL, sph_posix_thread_trampoline, info) != 0) {
        free(info);
        free(tid);
        return NULL;
    }
    return (void*)tid;
}

void sph_thread_join(void* thread_handle) {
    if (!thread_handle) return;
    pthread_t* tid = (pthread_t*)thread_handle;
    pthread_join(*tid, NULL);
    free(tid);
}

void sph_thread_sleep_ms(int32_t ms) {
    if (ms > 0) {
        struct timespec ts;
        ts.tv_sec = ms / 1000;
        ts.tv_nsec = (ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
    }
}

typedef struct sph_mutex {
    pthread_mutex_t mtx;
} sph_mutex;

void* sph_mutex_create(void) {
    sph_mutex* m = (sph_mutex*)malloc(sizeof(sph_mutex));
    if (!m) return NULL;
    pthread_mutex_init(&m->mtx, NULL);
    return (void*)m;
}

void sph_mutex_lock(void* mutex_ptr) {
    if (!mutex_ptr) return;
    pthread_mutex_lock(&((sph_mutex*)mutex_ptr)->mtx);
}

void sph_mutex_unlock(void* mutex_ptr) {
    if (!mutex_ptr) return;
    pthread_mutex_unlock(&((sph_mutex*)mutex_ptr)->mtx);
}

void sph_mutex_destroy(void* mutex_ptr) {
    if (!mutex_ptr) return;
    pthread_mutex_destroy(&((sph_mutex*)mutex_ptr)->mtx);
    free(mutex_ptr);
}

#endif

// ============================================================================
// Coroutine, Promise & EventLoop Subsystem
// ============================================================================

typedef struct sph_coroutine_node {
    void* fiber;
    struct sph_coroutine_node* next;
} sph_coroutine_node;

typedef struct sph_event_loop_state {
    void* main_fiber;
    void* running_fiber;
    sph_coroutine_node* queue_head;
    sph_coroutine_node* queue_tail;
    int is_initialized;
} sph_event_loop_state;

typedef struct sph_fiber_base {
    sph_event_loop_state* owner_loop;
    sph_promise* waiting_on;
} sph_fiber_base;

static SPH_TLS sph_event_loop_state g_event_loop = {0};

#if defined(_WIN32)
static CRITICAL_SECTION g_event_loop_lock;
static CONDITION_VARIABLE g_event_loop_cv;
static volatile int g_event_loop_lock_state = 0;
static void sph_event_loop_lock_enter(void) {
    if (__atomic_load_n(&g_event_loop_lock_state, __ATOMIC_ACQUIRE) != 2) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_event_loop_lock_state, &expected, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            InitializeCriticalSection(&g_event_loop_lock);
            InitializeConditionVariable(&g_event_loop_cv);
            __atomic_store_n(&g_event_loop_lock_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&g_event_loop_lock_state, __ATOMIC_ACQUIRE) != 2) {
                Sleep(0);
            }
        }
    }
    EnterCriticalSection(&g_event_loop_lock);
}
static void sph_event_loop_lock_leave(void) {
    LeaveCriticalSection(&g_event_loop_lock);
}
static void sph_event_loop_notify_locked(void) {
    WakeAllConditionVariable(&g_event_loop_cv);
}
static void sph_event_loop_wait_ms_locked(DWORD ms) {
    SleepConditionVariableCS(&g_event_loop_cv, &g_event_loop_lock, ms);
}
#else
static pthread_mutex_t g_event_loop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_event_loop_cv = PTHREAD_COND_INITIALIZER;
static void sph_event_loop_lock_enter(void) {
    pthread_mutex_lock(&g_event_loop_lock);
}
static void sph_event_loop_lock_leave(void) {
    pthread_mutex_unlock(&g_event_loop_lock);
}
static void sph_event_loop_notify_locked(void) {
    pthread_cond_broadcast(&g_event_loop_cv);
}
static void sph_event_loop_wait_ms_locked(uint32_t ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000U);
    ts.tv_nsec += (long)((ms % 1000U) * 1000000UL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&g_event_loop_cv, &g_event_loop_lock, &ts);
}
#endif

static void sph_event_loop_queue_fiber_locked(sph_event_loop_state* target_loop, void* fiber) {
    if (!fiber) return;
    sph_event_loop_state* loop = target_loop ? target_loop : &g_event_loop;
    sph_coroutine_node* node = (sph_coroutine_node*)malloc(sizeof(sph_coroutine_node));
    if (!node) return;
    node->fiber = fiber;
    node->next = NULL;
    if (!loop->queue_head) {
        loop->queue_head = node;
        loop->queue_tail = node;
    } else {
        loop->queue_tail->next = node;
        loop->queue_tail = node;
    }
    sph_event_loop_notify_locked();
}

static void sph_event_loop_queue_fiber(void* fiber) {
    if (!fiber) return;
    sph_fiber_base* base = (sph_fiber_base*)fiber;
    sph_event_loop_lock_enter();
    sph_event_loop_queue_fiber_locked(base->owner_loop ? base->owner_loop : &g_event_loop, fiber);
    sph_event_loop_lock_leave();
}

static void* sph_event_loop_pop_fiber(void) {
    sph_event_loop_lock_enter();
    if (!g_event_loop.queue_head) {
        sph_event_loop_lock_leave();
        return NULL;
    }
    sph_coroutine_node* node = g_event_loop.queue_head;
    void* fiber = node->fiber;
    g_event_loop.queue_head = node->next;
    if (!g_event_loop.queue_head) {
        g_event_loop.queue_tail = NULL;
    }
    sph_event_loop_lock_leave();
    free(node);
    return fiber;
}

void* sph_cancel_token_create(void) {
    sph_cancel_token* tok = (sph_cancel_token*)calloc(1, sizeof(sph_cancel_token));
    if (!tok) return NULL;
    tok->cancelled = 0;
    tok->ref_count = 1;
    return (void*)tok;
}

void sph_cancel_token_cancel(void* token_ptr) {
    if (!token_ptr) return;
    sph_cancel_token* tok = (sph_cancel_token*)token_ptr;
    __atomic_store_n(&tok->cancelled, 1, __ATOMIC_RELEASE);
}

int32_t sph_cancel_token_is_cancelled(void* token_ptr) {
    if (!token_ptr) return 0;
    sph_cancel_token* tok = (sph_cancel_token*)token_ptr;
    return __atomic_load_n(&tok->cancelled, __ATOMIC_ACQUIRE) ? 1 : 0;
}

void sph_cancel_token_destroy(void* token_ptr) {
    if (!token_ptr) return;
    sph_cancel_token* tok = (sph_cancel_token*)token_ptr;
    if (__atomic_fetch_sub(&tok->ref_count, 1, __ATOMIC_ACQ_REL) == 1) {
        free(tok);
    }
}

void* sph_promise_create(void) {
    sph_promise* p = (sph_promise*)calloc(1, sizeof(sph_promise));
    if (!p) return NULL;
    p->state = SPH_PROMISE_PENDING;
    p->ref_count = 1;
    p->value = NULL;
    p->error = NULL;
    p->cancel_token = NULL;
    p->waiting_fibers = NULL;
    p->waiting_count = 0;
    p->waiting_capacity = 0;
    return (void*)p;
}

void sph_promise_retain(void* promise_ptr) {
    if (!promise_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    __atomic_fetch_add(&p->ref_count, 1, __ATOMIC_RELAXED);
}

void sph_promise_release(void* promise_ptr) {
    if (!promise_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    if (__atomic_fetch_sub(&p->ref_count, 1, __ATOMIC_ACQ_REL) == 1) {
        if (p->cancel_token) {
            sph_cancel_token_destroy(p->cancel_token);
            p->cancel_token = NULL;
        }
        if (p->waiting_fibers) {
            free(p->waiting_fibers);
            p->waiting_fibers = NULL;
        }
        free(p);
    }
}

static int sph_promise_is_settled_state_early(int32_t st) {
    return st == SPH_PROMISE_FULFILLED || st == SPH_PROMISE_REJECTED || st == SPH_PROMISE_CANCELLED;
}

static int sph_promise_add_waiter(sph_promise* p, void* fiber) {
    if (!p || !fiber) return 0;
    sph_event_loop_lock_enter();
    if (sph_promise_is_settled_state_early(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
        sph_event_loop_lock_leave();
        return 0;
    }
    for (int32_t i = 0; i < p->waiting_count; ++i) {
        if (p->waiting_fibers[i] == fiber) {
            sph_event_loop_lock_leave();
            return 1;
        }
    }
    if (p->waiting_count >= p->waiting_capacity) {
        int32_t new_cap = (p->waiting_capacity == 0) ? 4 : (p->waiting_capacity * 2);
        void** new_arr = (void**)realloc(p->waiting_fibers, sizeof(void*) * (size_t)new_cap);
        if (!new_arr) {
            sph_event_loop_lock_leave();
            return 1;
        }
        p->waiting_fibers = new_arr;
        p->waiting_capacity = new_cap;
    }
    ((sph_fiber_base*)fiber)->waiting_on = p;
    p->waiting_fibers[p->waiting_count++] = fiber;
    sph_event_loop_lock_leave();
    return 1;
}

#define SPH_PROMISE_COMPLETING (-1)

static void sph_promise_wake_waiters(sph_promise* p) {
    sph_event_loop_lock_enter();
    for (int32_t i = 0; i < p->waiting_count; ++i) {
        if (p->waiting_fibers[i]) {
            sph_fiber_base* fb = (sph_fiber_base*)p->waiting_fibers[i];
            fb->waiting_on = NULL;
            sph_event_loop_queue_fiber_locked(fb->owner_loop, p->waiting_fibers[i]);
        }
    }
    p->waiting_count = 0;
    sph_event_loop_notify_locked();
    sph_event_loop_lock_leave();
}

void sph_promise_resolve(void* promise_ptr, void* value) {
    if (!promise_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    int32_t expected = SPH_PROMISE_PENDING;
    if (!__atomic_compare_exchange_n(&p->state, &expected, SPH_PROMISE_COMPLETING, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    p->value = value;
    p->error = NULL;
    __atomic_store_n(&p->state, SPH_PROMISE_FULFILLED, __ATOMIC_RELEASE);
    sph_promise_wake_waiters(p);
}

void sph_promise_reject(void* promise_ptr, void* error) {
    if (!promise_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    int32_t expected = SPH_PROMISE_PENDING;
    if (!__atomic_compare_exchange_n(&p->state, &expected, SPH_PROMISE_COMPLETING, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    p->value = error;
    p->error = error;
    __atomic_store_n(&p->state, SPH_PROMISE_REJECTED, __ATOMIC_RELEASE);
    sph_promise_wake_waiters(p);
}

void sph_promise_cancel(void* promise_ptr) {
    if (!promise_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    if (p->cancel_token) {
        sph_cancel_token_cancel(p->cancel_token);
    }
    int32_t expected = SPH_PROMISE_PENDING;
    if (!__atomic_compare_exchange_n(&p->state, &expected, SPH_PROMISE_COMPLETING, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    static const char k_cancelled_msg[] = "Task cancelled";
    p->value = NULL;
    p->error = (void*)k_cancelled_msg;
    __atomic_store_n(&p->state, SPH_PROMISE_CANCELLED, __ATOMIC_RELEASE);
    sph_promise_wake_waiters(p);
}

void sph_promise_set_cancel_token(void* promise_ptr, void* token_ptr) {
    if (!promise_ptr || !token_ptr) return;
    sph_promise* p = (sph_promise*)promise_ptr;
    sph_cancel_token* tok = (sph_cancel_token*)token_ptr;
    __atomic_fetch_add(&tok->ref_count, 1, __ATOMIC_RELAXED);
    sph_event_loop_lock_enter();
    void* prev_tok = p->cancel_token;
    p->cancel_token = token_ptr;
    sph_event_loop_lock_leave();
    if (prev_tok && prev_tok != token_ptr) {
        sph_cancel_token_destroy(prev_tok);
    }
    if (sph_cancel_token_is_cancelled(token_ptr)) {
        sph_promise_cancel(promise_ptr);
    }
}

void sph_promise_destroy(void* promise_ptr) {
    sph_promise_release(promise_ptr);
}

int32_t sph_promise_is_ready(void* promise_ptr) {
    if (!promise_ptr) return 1;
    sph_promise* p = (sph_promise*)promise_ptr;
    int32_t state = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
    return (state == SPH_PROMISE_FULFILLED || state == SPH_PROMISE_REJECTED || state == SPH_PROMISE_CANCELLED) ? 1 : 0;
}

int32_t sph_promise_is_rejected(void* promise_ptr) {
    if (!promise_ptr) return 0;
    sph_promise* p = (sph_promise*)promise_ptr;
    return (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_REJECTED) ? 1 : 0;
}

int32_t sph_promise_is_cancelled(void* promise_ptr) {
    if (!promise_ptr) return 0;
    sph_promise* p = (sph_promise*)promise_ptr;
    return (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_CANCELLED) ? 1 : 0;
}

void* sph_promise_get_value(void* promise_ptr) {
    if (!promise_ptr) return NULL;
    sph_promise* p = (sph_promise*)promise_ptr;
    while (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_COMPLETING) {
    }
    return p->value;
}

void* sph_promise_get_error(void* promise_ptr) {
    if (!promise_ptr) return NULL;
    sph_promise* p = (sph_promise*)promise_ptr;
    while (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_COMPLETING) {
    }
    return p->error;
}

static sph_event_loop_pump_hook_fn g_event_loop_pump_hook = NULL;

void sph_event_loop_set_pump_hook(sph_event_loop_pump_hook_fn hook) {
    g_event_loop_pump_hook = hook;
}

#if defined(_WIN32)

void sph_event_loop_init(void) {
    if (g_event_loop.is_initialized) return;
    g_event_loop.main_fiber = ConvertThreadToFiber(NULL);
    if (!g_event_loop.main_fiber) {
        g_event_loop.main_fiber = GetCurrentFiber();
    }
    g_event_loop.running_fiber = g_event_loop.main_fiber;
    g_event_loop.is_initialized = 1;
}

typedef struct sph_coroutine_start_info {
    sph_fiber_base base;
    void* fn_ptr;
    void* arg;
    void* promise;
    void* fiber;
    sph_exception_state exc_state;
    sph_async_jmp_buf cancel_jmp;
} sph_coroutine_start_info;

static SPH_TLS sph_coroutine_start_info* g_fiber_ctx_to_delete = NULL;

static int sph_promise_is_settled_state(int32_t st) {
    return st == SPH_PROMISE_FULFILLED || st == SPH_PROMISE_REJECTED || st == SPH_PROMISE_CANCELLED;
}

static int sph_coro_should_cancel(sph_promise* p) {
    if (!p) return 0;
    if (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_CANCELLED) return 1;
    if (p->cancel_token && sph_cancel_token_is_cancelled(p->cancel_token)) return 1;
    return 0;
}

static VOID WINAPI sph_coroutine_trampoline(LPVOID lpParam) {
    sph_coroutine_start_info* info = (sph_coroutine_start_info*)lpParam;
    void* fn_ptr = info->fn_ptr;
    void* arg = info->arg;
    void* promise = info->promise;

    if (SPH_ASYNC_SETJMP(info->cancel_jmp) == 0) {
        if (!sph_coro_should_cancel((sph_promise*)promise)) {
            typedef void* (*sph_coro_fn)(void*);
            sph_coro_fn func = (sph_coro_fn)(intptr_t)fn_ptr;
            void* retVal = func(arg);

            if (promise) {
                if (sph_coro_should_cancel((sph_promise*)promise)) {
                    sph_promise_cancel(promise);
                } else {
                    sph_promise_resolve(promise, retVal);
                }
            }
        } else if (promise) {
            sph_promise_cancel(promise);
        }
    } else {
        if (promise) {
            sph_promise_cancel(promise);
        }
    }

    if (promise) {
        sph_promise_release(promise);
    }

    g_fiber_ctx_to_delete = info;
    SwitchToFiber(g_event_loop.main_fiber);
}

void* sph_event_loop_spawn(void* fn_ptr, void* arg) {
    if (!fn_ptr) return NULL;
    sph_event_loop_init();

    void* promise = sph_promise_create();
    if (!promise) return NULL;
    sph_promise_retain(promise); // Fiber holds one reference until trampoline finishes
    sph_coroutine_start_info* info = (sph_coroutine_start_info*)calloc(1, sizeof(sph_coroutine_start_info));
    if (!info) {
        sph_promise_release(promise);
        sph_promise_release(promise);
        return NULL;
    }
    info->base.owner_loop = &g_event_loop;
    info->base.waiting_on = NULL;
    info->fn_ptr = fn_ptr;
    info->arg = arg;
    info->promise = promise;
    info->exc_state.top_frame = NULL;
    info->exc_state.current_exception = NULL;

    void* fiber = CreateFiber(64 * 1024, sph_coroutine_trampoline, info);
    if (!fiber) {
        free(info);
        sph_promise_release(promise);
        sph_promise_release(promise);
        return NULL;
    }
    info->fiber = fiber;

    sph_event_loop_queue_fiber(info);
    return promise;
}

void sph_event_loop_yield(void) {
    sph_event_loop_init();
    void* cur = GetCurrentFiber();
    if (cur && cur != g_event_loop.main_fiber) {
        sph_coroutine_start_info* info = (sph_coroutine_start_info*)GetFiberData();
        if (info && sph_coro_should_cancel((sph_promise*)info->promise)) {
            SPH_ASYNC_LONGJMP(info->cancel_jmp);
        }
        sph_event_loop_queue_fiber(info ? (void*)info : cur);
        g_event_loop.running_fiber = g_event_loop.main_fiber;
        SwitchToFiber(g_event_loop.main_fiber);
        if (info && sph_coro_should_cancel((sph_promise*)info->promise)) {
            SPH_ASYNC_LONGJMP(info->cancel_jmp);
        }
    }
}

static sph_promise* sph_promise_wait_settled(void* promise_ptr) {
    if (!promise_ptr) return NULL;
    sph_promise* p = (sph_promise*)promise_ptr;
    if (sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
        return p;
    }

    sph_event_loop_init();
    void* cur = GetCurrentFiber();

    if (cur && cur != g_event_loop.main_fiber) {
        sph_coroutine_start_info* info = (sph_coroutine_start_info*)GetFiberData();
        while (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
            if (info && sph_coro_should_cancel((sph_promise*)info->promise)) {
                SPH_ASYNC_LONGJMP(info->cancel_jmp);
            }
            if (info) {
                if (!sph_promise_add_waiter(p, info)) {
                    break;
                }
            }
            g_event_loop.running_fiber = g_event_loop.main_fiber;
            SwitchToFiber(g_event_loop.main_fiber);
        }
        return p;
    } else {
        while (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
            if (g_event_loop_pump_hook) {
                g_event_loop_pump_hook();
            }
            sph_coroutine_start_info* next_info = (sph_coroutine_start_info*)sph_event_loop_pop_fiber();
            if (!next_info) {
                sph_event_loop_lock_enter();
                if (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE)) &&
                    !g_event_loop.queue_head) {
                    sph_event_loop_wait_ms_locked(g_event_loop_pump_hook ? 5 : 10);
                }
                sph_event_loop_lock_leave();
                continue;
            }
            sph_exception_state saved_main_exc;
            sph_swap_exception_state(&next_info->exc_state, &saved_main_exc);
            g_event_loop.running_fiber = next_info->fiber;
            SwitchToFiber(next_info->fiber);
            sph_swap_exception_state(&saved_main_exc, &next_info->exc_state);
            if (g_fiber_ctx_to_delete) {
                DeleteFiber(g_fiber_ctx_to_delete->fiber);
                free(g_fiber_ctx_to_delete);
                g_fiber_ctx_to_delete = NULL;
            }
            g_event_loop.running_fiber = g_event_loop.main_fiber;
        }
        return p;
    }
}

void* sph_promise_await(void* promise_ptr) {
    sph_promise* p = sph_promise_wait_settled(promise_ptr);
    if (!p) return NULL;
    int32_t st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
    if (st == SPH_PROMISE_REJECTED || st == SPH_PROMISE_CANCELLED) {
        sph_panic("sph_promise_await: awaited a rejected or cancelled promise (use sph_promise_await_result for Result propagation)");
    }
    return p->value;
}

void* sph_promise_await_result(void* promise_ptr) {
    sph_promise* p = sph_promise_wait_settled(promise_ptr);
    if (!p) {
        static const char k_null_err[] = "Null promise";
        void* err = (void*)k_null_err;
        return sph_result_create_err(sizeof(void*), &err);
    }
    int32_t st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
    if (st == SPH_PROMISE_FULFILLED) {
        void* val = p->value;
        return sph_result_create_ok(sizeof(void*), &val);
    }
    void* err = p->error ? p->error : (void*)"Promise rejected";
    return sph_result_create_err(sizeof(void*), &err);
}

void sph_event_loop_run(void) {
    sph_event_loop_init();
    while (1) {
        if (g_event_loop_pump_hook) {
            if (!g_event_loop_pump_hook()) {
                break;
            }
        }
        sph_coroutine_start_info* next_info = (sph_coroutine_start_info*)sph_event_loop_pop_fiber();
        if (!next_info) {
            if (g_event_loop_pump_hook) {
                Sleep(10);
                continue;
            }
            break;
        }
        sph_exception_state saved_main_exc;
        sph_swap_exception_state(&next_info->exc_state, &saved_main_exc);
        g_event_loop.running_fiber = next_info->fiber;
        SwitchToFiber(next_info->fiber);
        sph_swap_exception_state(&saved_main_exc, &next_info->exc_state);
        if (g_fiber_ctx_to_delete) {
            DeleteFiber(g_fiber_ctx_to_delete->fiber);
            free(g_fiber_ctx_to_delete);
            g_fiber_ctx_to_delete = NULL;
        }
        g_event_loop.running_fiber = g_event_loop.main_fiber;
    }
}

void sph_event_loop_shutdown(void) {
    void* queued = NULL;
    while ((queued = sph_event_loop_pop_fiber()) != NULL) {
        sph_coroutine_start_info* info = (sph_coroutine_start_info*)queued;
        if (info->promise) {
            sph_promise_cancel(info->promise);
            sph_promise_release(info->promise);
            info->promise = NULL;
        }
        if (info->fiber && info->fiber != g_event_loop.main_fiber) {
            DeleteFiber(info->fiber);
        }
        free(info);
    }
    g_event_loop.running_fiber = g_event_loop.main_fiber;
}

#else

// POSIX Coroutine Fiber implementation via ucontext_t
#define SPH_POSIX_CORO_STACK_SIZE (64 * 1024)

typedef struct sph_posix_coro {
    sph_fiber_base base;
    ucontext_t ctx;
    char* stack_alloc;
    size_t stack_alloc_size;
    char* stack_usable;
    int stack_is_mmap;
    void* fn_ptr;
    void* arg;
    void* promise;
    int is_finished;
    sph_exception_state exc_state;
    sph_async_jmp_buf cancel_jmp;
} sph_posix_coro;

static void sph_posix_coro_free(sph_posix_coro* coro) {
    if (!coro) return;
    if (coro->stack_alloc) {
#if !defined(__EMSCRIPTEN__)
        if (coro->stack_is_mmap) {
            munmap(coro->stack_alloc, coro->stack_alloc_size);
        } else {
            free(coro->stack_alloc);
        }
#else
        free(coro->stack_alloc);
#endif
    }
    free(coro);
}

static int sph_promise_is_settled_state(int32_t st) {
    return st == SPH_PROMISE_FULFILLED || st == SPH_PROMISE_REJECTED || st == SPH_PROMISE_CANCELLED;
}

static int sph_coro_should_cancel(sph_promise* p) {
    if (!p) return 0;
    if (__atomic_load_n(&p->state, __ATOMIC_ACQUIRE) == SPH_PROMISE_CANCELLED) return 1;
    if (p->cancel_token && sph_cancel_token_is_cancelled(p->cancel_token)) return 1;
    return 0;
}

static SPH_TLS ucontext_t g_posix_main_ctx;
static SPH_TLS sph_posix_coro* g_current_coro = NULL;

void sph_event_loop_init(void) {
    if (g_event_loop.is_initialized) return;
    getcontext(&g_posix_main_ctx);
    g_event_loop.main_fiber = (void*)&g_posix_main_ctx;
    g_event_loop.running_fiber = g_event_loop.main_fiber;
    g_event_loop.is_initialized = 1;
}

static void sph_posix_coro_entry(void) {
    sph_posix_coro* coro = g_current_coro;
    if (coro) {
        if (SPH_ASYNC_SETJMP(coro->cancel_jmp) == 0) {
            if (!sph_coro_should_cancel((sph_promise*)coro->promise)) {
                typedef void* (*sph_coro_fn)(void*);
                sph_coro_fn func = (sph_coro_fn)(intptr_t)coro->fn_ptr;
                void* retVal = func(coro->arg);
                if (coro->promise) {
                    if (sph_coro_should_cancel((sph_promise*)coro->promise)) {
                        sph_promise_cancel(coro->promise);
                    } else {
                        sph_promise_resolve(coro->promise, retVal);
                    }
                }
            } else if (coro->promise) {
                sph_promise_cancel(coro->promise);
            }
        } else if (coro->promise) {
            sph_promise_cancel(coro->promise);
        }
        if (coro->promise) {
            sph_promise_release(coro->promise);
        }
        coro->is_finished = 1;
        setcontext(&g_posix_main_ctx);
    }
}

void* sph_event_loop_spawn(void* fn_ptr, void* arg) {
    if (!fn_ptr) return NULL;
    sph_event_loop_init();

    void* volatile promise = sph_promise_create();
    if (!promise) return NULL;
    sph_promise_retain(promise);
    sph_posix_coro* volatile coro = (sph_posix_coro*)calloc(1, sizeof(sph_posix_coro));
    if (!coro) {
        sph_promise_release(promise);
        sph_promise_release(promise);
        return NULL;
    }
#if !defined(__EMSCRIPTEN__)
    long pg_raw = sysconf(_SC_PAGESIZE);
    size_t page_sz = (pg_raw > 0) ? (size_t)pg_raw : 4096U;
    size_t map_sz = page_sz + SPH_POSIX_CORO_STACK_SIZE;
    void* mapped = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped != MAP_FAILED) {
        mprotect(mapped, page_sz, PROT_NONE);
        coro->stack_alloc = (char*)mapped;
        coro->stack_alloc_size = map_sz;
        coro->stack_usable = (char*)mapped + page_sz;
        coro->stack_is_mmap = 1;
    } else
#endif
    {
        coro->stack_alloc = (char*)malloc(SPH_POSIX_CORO_STACK_SIZE);
        if (!coro->stack_alloc) {
            free(coro);
            sph_promise_release(promise);
            sph_promise_release(promise);
            return NULL;
        }
        coro->stack_alloc_size = SPH_POSIX_CORO_STACK_SIZE;
        coro->stack_usable = coro->stack_alloc;
        coro->stack_is_mmap = 0;
    }
    coro->base.owner_loop = &g_event_loop;
    coro->base.waiting_on = NULL;
    coro->fn_ptr = fn_ptr;
    coro->arg = arg;
    coro->promise = promise;
    coro->is_finished = 0;
    coro->exc_state.top_frame = NULL;
    coro->exc_state.current_exception = NULL;

    getcontext(&coro->ctx);
    coro->ctx.uc_stack.ss_sp = coro->stack_usable;
    coro->ctx.uc_stack.ss_size = SPH_POSIX_CORO_STACK_SIZE;
    coro->ctx.uc_link = &g_posix_main_ctx;
    makecontext(&coro->ctx, sph_posix_coro_entry, 0);

    sph_event_loop_queue_fiber(coro);
    return promise;
}

void sph_event_loop_yield(void) {
    sph_event_loop_init();
    if (g_current_coro) {
        sph_posix_coro* cur = g_current_coro;
        if (sph_coro_should_cancel((sph_promise*)cur->promise)) {
            SPH_ASYNC_LONGJMP(cur->cancel_jmp);
        }
        sph_event_loop_queue_fiber(cur);
        g_current_coro = NULL;
        swapcontext(&cur->ctx, &g_posix_main_ctx);
        if (sph_coro_should_cancel((sph_promise*)cur->promise)) {
            SPH_ASYNC_LONGJMP(cur->cancel_jmp);
        }
    }
}

static sph_promise* sph_promise_wait_settled(void* promise_ptr) {
    if (!promise_ptr) return NULL;
    sph_promise* p = (sph_promise*)promise_ptr;
    if (sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
        return p;
    }

    sph_event_loop_init();
    if (g_current_coro) {
        sph_posix_coro* cur = g_current_coro;
        while (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
            if (sph_coro_should_cancel((sph_promise*)cur->promise)) {
                SPH_ASYNC_LONGJMP(cur->cancel_jmp);
            }
            if (!sph_promise_add_waiter(p, cur)) {
                break;
            }
            g_current_coro = NULL;
            swapcontext(&cur->ctx, &g_posix_main_ctx);
        }
        return p;
    } else {
        while (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE))) {
            if (g_event_loop_pump_hook) {
                g_event_loop_pump_hook();
            }
            void* next = sph_event_loop_pop_fiber();
            if (!next) {
                sph_event_loop_lock_enter();
                if (!sph_promise_is_settled_state(__atomic_load_n(&p->state, __ATOMIC_ACQUIRE)) &&
                    !g_event_loop.queue_head) {
                    sph_event_loop_wait_ms_locked(g_event_loop_pump_hook ? 5U : 10U);
                }
                sph_event_loop_lock_leave();
                continue;
            }
            sph_posix_coro* coro = (sph_posix_coro*)next;
            sph_exception_state saved_main_exc;
            sph_swap_exception_state(&coro->exc_state, &saved_main_exc);
            g_current_coro = coro;
            swapcontext(&g_posix_main_ctx, &coro->ctx);
            sph_swap_exception_state(&saved_main_exc, &coro->exc_state);
            if (coro->is_finished) {
                sph_posix_coro_free(coro);
            }
        }
        return p;
    }
}

void* sph_promise_await(void* promise_ptr) {
    sph_promise* p = sph_promise_wait_settled(promise_ptr);
    if (!p) return NULL;
    int32_t st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
    if (st == SPH_PROMISE_REJECTED || st == SPH_PROMISE_CANCELLED) {
        sph_panic("sph_promise_await: awaited a rejected or cancelled promise (use sph_promise_await_result for Result propagation)");
    }
    return p->value;
}

void* sph_promise_await_result(void* promise_ptr) {
    sph_promise* p = sph_promise_wait_settled(promise_ptr);
    if (!p) {
        static const char k_null_err[] = "Null promise";
        void* err = (void*)k_null_err;
        return sph_result_create_err(sizeof(void*), &err);
    }
    int32_t st = __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
    if (st == SPH_PROMISE_FULFILLED) {
        void* val = p->value;
        return sph_result_create_ok(sizeof(void*), &val);
    }
    void* err = p->error ? p->error : (void*)"Promise rejected";
    return sph_result_create_err(sizeof(void*), &err);
}

void sph_event_loop_run(void) {
    sph_event_loop_init();
    while (1) {
        if (g_event_loop_pump_hook) {
            if (!g_event_loop_pump_hook()) {
                break;
            }
        }
        void* next = sph_event_loop_pop_fiber();
        if (!next) {
            if (g_event_loop_pump_hook) {
                sph_event_loop_lock_enter();
                if (!g_event_loop.queue_head) {
                    sph_event_loop_wait_ms_locked(10U);
                }
                sph_event_loop_lock_leave();
                continue;
            }
            break;
        }
        sph_posix_coro* coro = (sph_posix_coro*)next;
        sph_exception_state saved_main_exc;
        sph_swap_exception_state(&coro->exc_state, &saved_main_exc);
        g_current_coro = coro;
        swapcontext(&g_posix_main_ctx, &coro->ctx);
        sph_swap_exception_state(&saved_main_exc, &coro->exc_state);
        if (coro->is_finished) {
            sph_posix_coro_free(coro);
        }
    }
}

void sph_event_loop_shutdown(void) {
    void* queued = NULL;
    while ((queued = sph_event_loop_pop_fiber()) != NULL) {
        sph_posix_coro* coro = (sph_posix_coro*)queued;
        if (coro->promise) {
            sph_promise_cancel(coro->promise);
            sph_promise_release(coro->promise);
            coro->promise = NULL;
        }
        sph_posix_coro_free(coro);
    }
    g_current_coro = NULL;
    g_event_loop.running_fiber = g_event_loop.main_fiber;
}

#endif

