#include "common/test_framework.hpp"
#include "runtime/async/async.h"
#include "runtime/compat/compat.h"
#include "runtime/core/core.h"
#include "runtime/net/websocket.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

namespace sph {

TEST_CASE("Concurrency Stress: Multi-threaded atomic fetch-add contention") {
    int32_t atomicVal = 0;
    const int threadCount = 10;
    const int iterationsPerThread = 5000;

    std::vector<std::thread> threads;
    threads.reserve(threadCount);

    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([&atomicVal, iterationsPerThread]() {
            for (int i = 0; i < iterationsPerThread; ++i) {
                sph_atomic_fetch_add_i32(&atomicVal, 1, SPH_MEMORDER_SEQ_CST);
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    int32_t finalVal = sph_atomic_load_i32(&atomicVal, SPH_MEMORDER_SEQ_CST);
    CHECK_EQ(finalVal, threadCount * iterationsPerThread);
}

TEST_CASE("Concurrency Stress: Multi-threaded atomic compare-exchange") {
    int64_t target = 0;
    const int threadCount = 8;
    const int attemptsPerThread = 1000;
    std::atomic<int> successCount{0};

    std::vector<std::thread> threads;
    threads.reserve(threadCount);

    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([&target, &successCount, attemptsPerThread]() {
            for (int i = 0; i < attemptsPerThread; ++i) {
                int64_t current = sph_atomic_load_i64(&target, SPH_MEMORDER_RELAXED);
                if (sph_atomic_compare_exchange_i64(&target, current, current + 1, SPH_MEMORDER_SEQ_CST, SPH_MEMORDER_RELAXED)) {
                    successCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    int64_t finalVal = sph_atomic_load_i64(&target, SPH_MEMORDER_SEQ_CST);
    CHECK_EQ(finalVal, static_cast<int64_t>(successCount.load()));
}

TEST_CASE("Concurrency Stress: Mutex protects shared critical section under contention") {
    void* mtx = sph_mutex_create();
    CHECK(mtx != nullptr);

    int sharedResource = 0;
    const int threadCount = 8;
    const int iterations = 5000;

    std::vector<std::thread> threads;
    threads.reserve(threadCount);

    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([mtx, &sharedResource, iterations]() {
            for (int i = 0; i < iterations; ++i) {
                sph_mutex_lock(mtx);
                sharedResource++;
                sph_mutex_unlock(mtx);
            }
        });
    }

    for (auto& th : threads) {
        th.join();
    }

    sph_mutex_destroy(mtx);
    CHECK_EQ(sharedResource, threadCount * iterations);
}

TEST_CASE("Concurrency Stress: Atomic Promise Resolution race condition immunity") {
    void* promise = sph_promise_create();
    CHECK(promise != nullptr);
    CHECK_EQ(sph_promise_is_ready(promise), 0);

    const int raceThreads = 10;
    std::vector<std::thread> racers;
    racers.reserve(raceThreads);

    int val1 = 100;
    int val2 = 200;

    for (int i = 0; i < raceThreads; ++i) {
        racers.emplace_back([promise, i, &val1, &val2]() {
            if (i % 2 == 0) {
                sph_promise_resolve(promise, &val1);
            } else {
                sph_promise_reject(promise, &val2);
            }
        });
    }

    for (auto& th : racers) {
        th.join();
    }

    // Exactly one state must have won; must be ready
    CHECK_EQ(sph_promise_is_ready(promise), 1);
    void* winnerVal = sph_promise_get_value(promise);
    CHECK(winnerVal == &val1 || winnerVal == &val2);

    sph_promise_destroy(promise);
}

TEST_CASE("Network & WebSocket: Handshake parsing and safe resource teardown") {
    const char* sampleRequest =
        "GET /chat HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n\r\n";

    // Invalid fd should be rejected safely without crashing
    sph_ws_client* ws = sph_ws_accept_upgrade(-1, sampleRequest);
    CHECK(ws == nullptr);

    // Null safety tests
    CHECK_EQ(sph_ws_is_open(nullptr), 0);
    sph_ws_close(nullptr); // Must not crash
    CHECK_EQ(sph_ws_send_text(nullptr, "hello"), -1);
}

TEST_CASE("Concurrency Stress: Arc atomic retain and release under multi-thread contention") {
    void* arc = sph_arc_alloc(sizeof(int64_t));
    CHECK(arc != nullptr);
    *static_cast<int64_t*>(arc) = 123456789LL;
    CHECK_EQ(sph_arc_count(arc), 1);

    const int threadCount = 8;
    const int loops = 5000;
    std::vector<std::thread> threads;
    std::vector<int> threadOk(threadCount, 1);
    threads.reserve(threadCount);
    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([arc, loops, &threadOk, t]() {
            for (int i = 0; i < loops; ++i) {
                sph_arc_retain(arc);
                volatile int64_t v = *static_cast<int64_t*>(arc);
                if (v != 123456789LL) {
                    threadOk[t] = 0;
                }
                sph_arc_release(arc);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    for (int t = 0; t < threadCount; ++t) {
        CHECK_EQ(threadOk[t], 1);
    }

    CHECK_EQ(sph_arc_count(arc), 1);
    sph_arc_release(arc);
}

namespace {

struct FiberExcResult {
    int32_t caughtA = 0;
    int32_t caughtB = 0;
};

void* fiberA_fn(void* arg) {
    auto* res = static_cast<FiberExcResult*>(arg);
    sph_exception_frame frame;
    if (sph_setjmp(frame.env) == 0) {
        sph_exception_push_frame(&frame);
        sph_event_loop_yield();
        int payloadA = 111;
        sph_exception_throw(&payloadA);
        sph_exception_pop_frame();
    } else {
        sph_exception_pop_frame();
        int* caught = static_cast<int*>(sph_exception_get_current());
        if (caught && *caught == 111) {
            res->caughtA = 1;
        }
    }
    return nullptr;
}

void* fiberB_fn(void* arg) {
    auto* res = static_cast<FiberExcResult*>(arg);
    sph_exception_frame frame;
    if (sph_setjmp(frame.env) == 0) {
        sph_exception_push_frame(&frame);
        int payloadB = 222;
        sph_exception_throw(&payloadB);
        sph_exception_pop_frame();
    } else {
        sph_exception_pop_frame();
        int* caught = static_cast<int*>(sph_exception_get_current());
        if (caught && *caught == 222) {
            res->caughtB = 1;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Concurrency Stress: Thread-local and fiber-local exception isolation") {
    // 1. Multi-threaded parallel try/throw isolation
    const int threadCount = 6;
    std::vector<std::thread> threads;
    std::vector<int> threadOk(threadCount, 0);
    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([t, &threadOk]() {
            int ok = 1;
            for (int iter = 0; iter < 50; ++iter) {
                sph_exception_frame frame;
                int expected = (t + 1) * 1000 + iter;
                if (sph_setjmp(frame.env) == 0) {
                    sph_exception_push_frame(&frame);
                    sph_exception_throw(&expected);
                    sph_exception_pop_frame();
                    ok = 0;
                } else {
                    sph_exception_pop_frame();
                    int* val = static_cast<int*>(sph_exception_get_current());
                    if (!val || *val != expected) {
                        ok = 0;
                    }
                }
            }
            threadOk[t] = ok;
        });
    }
    for (auto& th : threads) th.join();
    for (int t = 0; t < threadCount; ++t) {
        CHECK_EQ(threadOk[t], 1);
    }

    // 2. Interleaved cooperative fiber exception isolation (Fiber A yields inside try while Fiber B throws)
    FiberExcResult res;
    void* pA = sph_event_loop_spawn(reinterpret_cast<void*>(&fiberA_fn), &res);
    void* pB = sph_event_loop_spawn(reinterpret_cast<void*>(&fiberB_fn), &res);
    sph_event_loop_run();
    CHECK_EQ(sph_promise_is_ready(pA), 1);
    CHECK_EQ(sph_promise_is_ready(pB), 1);
    CHECK_EQ(res.caughtA, 1);
    CHECK_EQ(res.caughtB, 1);
    sph_promise_destroy(pA);
    sph_promise_destroy(pB);
}

namespace {

struct AsyncStressTaskArg {
    int32_t mode = 0; // 0 = succeed, 1 = yield & cancel
    void* promiseToReject = nullptr;
    int32_t stepsCompleted = 0;
};

void* async_stress_worker(void* raw) {
    auto* arg = static_cast<AsyncStressTaskArg*>(raw);
    if (arg->mode == 0) {
        sph_event_loop_yield();
        arg->stepsCompleted = 42;
        return reinterpret_cast<void*>(static_cast<intptr_t>(42));
    }
    for (int i = 0; i < 10; ++i) {
        arg->stepsCompleted++;
        sph_event_loop_yield();
    }
    return reinterpret_cast<void*>(static_cast<intptr_t>(999));
}

} // namespace

TEST_CASE("Concurrency Stress: Promise rejection Result propagation and cooperative task cancellation") {
    // 1. Rejected promise returns Err via sph_promise_await_result
    void* pErr = sph_promise_create();
    const char* errText = "network timeout";
    sph_promise_reject(pErr, const_cast<char*>(errText));
    CHECK_EQ(sph_promise_is_ready(pErr), 1);
    CHECK_EQ(sph_promise_is_rejected(pErr), 1);
    CHECK_EQ(sph_promise_is_cancelled(pErr), 0);

    void* resErr = sph_promise_await_result(pErr);
    CHECK(resErr != nullptr);
    CHECK_EQ(sph_result_is_err(resErr), 1);
    CHECK_EQ(sph_result_is_ok(resErr), 0);
    sph_result_destroy(resErr);
    sph_promise_release(pErr);

    // 2. Concurrent tasks: Task A succeeds, Task B is cancelled mid-flight via CancellationToken
    AsyncStressTaskArg argOk{0, nullptr, 0};
    AsyncStressTaskArg argCancel{1, nullptr, 0};
    void* tok = sph_cancel_token_create();
    void* pOk = sph_event_loop_spawn(reinterpret_cast<void*>(&async_stress_worker), &argOk);
    void* pCan = sph_event_loop_spawn(reinterpret_cast<void*>(&async_stress_worker), &argCancel);
    sph_promise_set_cancel_token(pCan, tok);

    // Cancel token before/during event loop execution
    sph_cancel_token_cancel(tok);
    sph_event_loop_run();

    CHECK_EQ(sph_promise_is_ready(pOk), 1);
    CHECK_EQ(sph_promise_is_rejected(pOk), 0);
    CHECK_EQ(sph_promise_is_cancelled(pOk), 0);
    void* resOk = sph_promise_await_result(pOk);
    CHECK_EQ(sph_result_is_ok(resOk), 1);
    CHECK_EQ(argOk.stepsCompleted, 42);
    sph_result_destroy(resOk);

    CHECK_EQ(sph_promise_is_ready(pCan), 1);
    CHECK_EQ(sph_promise_is_cancelled(pCan), 1);
    void* resCan = sph_promise_await_result(pCan);
    CHECK_EQ(sph_result_is_err(resCan), 1);
    CHECK_EQ(argCancel.stepsCompleted, 0); // Cancelled cleanly before running body
    sph_result_destroy(resCan);

    sph_cancel_token_destroy(tok);
    sph_promise_release(pOk);
    sph_promise_release(pCan);
}

} // namespace sph

