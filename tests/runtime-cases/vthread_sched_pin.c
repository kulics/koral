// Pins one thread group's virtual-thread scheduler + park-based sync layer
// (virtual-thread-design.md P1). The point of the pin: many more runnable and
// blocked virtual threads than carrier threads (here one), without parking the
// whole carrier -- if any wait still blocked that OS thread, these shapes would
// hang or collapse instead of finishing promptly.
//
//   1. mutex storm     -- 500 vthreads x 100 increments under one mutex
//   2. prod/cons       -- 4 producers x 500 items through a capacity-64
//                         bounded buffer (condvar wait/signal) with 4
//                         consumers; totals must match
//   3. timed wait      -- condvar_wait_timeout with no signal reports 0 after
//                         roughly the budget; with a signaler reports 1
//   4. yield storm     -- 200 vthreads x 500 yields
//   5. sleep overlap   -- 20 vthreads sleeping 50ms finish in far less than
//                         20 x 50ms (the timer wakes them concurrently)
//   6. timer cancel    -- a vthread parked in timer_sleep wakes with rc=1
//                         when another context cancels
//   7. rwlock          -- mixed readers/writers land on the right value
//   8. blocking        -- an unparkable body honestly blocks its group
//
// Build (see "vthread context pins" in scripts/verify.sh):
//   clang vthread_sched_pin.c std/koral_runtime.c std/runtime/*.c -I std -o vthread_sched_pin

#include "koral_runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static double now_ms(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
static void os_sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
static void os_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
#endif

// Sync FFI surface (exported by koral_runtime.c; declared by generated code
// through `let unsafe foreign`, so the pin declares them too).
extern void* __koral_mutex_create(void);
extern void __koral_mutex_destroy(void* m);
extern void __koral_mutex_lock(void* m);
extern int32_t __koral_mutex_try_lock(void* m);
extern void __koral_mutex_unlock(void* m);
extern void* __koral_condvar_create(void);
extern void __koral_condvar_destroy(void* cv);
extern void __koral_condvar_wait(void* cv, void* m);
extern int32_t __koral_condvar_wait_timeout(void* cv, void* m, int64_t budget_ms);
extern void __koral_condvar_signal(void* cv);
extern void __koral_condvar_broadcast(void* cv);
extern void* __koral_shared_mutex_create(void);
extern void __koral_shared_mutex_destroy(void* rw);
extern void __koral_shared_mutex_read_lock(void* rw);
extern void __koral_shared_mutex_read_unlock(void* rw);
extern void __koral_shared_mutex_write_lock(void* rw);
extern void __koral_shared_mutex_write_unlock(void* rw);
extern void* __koral_timer_context_create(void);
extern void __koral_timer_context_cancel(void* ctx);
extern void __koral_timer_context_destroy(void* ctx);
extern int32_t __koral_timer_sleep(void* ctx, int64_t secs, int64_t nanos);

// ---- 1. mutex storm ----------------------------------------------------------

typedef struct {
    void* mutex;
    int64_t counter;
    int32_t iters;
} MutexBox;

static void mutex_body(void* arg) {
    MutexBox* b = (MutexBox*)arg;
    for (int32_t i = 0; i < b->iters; i++) {
        __koral_mutex_lock(b->mutex);
        b->counter++;
        __koral_mutex_unlock(b->mutex);
    }
}

static int test_mutex_storm(void) {
    enum { N = 500, ITERS = 100 };
    static __koral_VtCtx ctxs[N];
    MutexBox box;
    memset(&box, 0, sizeof(box));
    box.mutex = __koral_mutex_create();
    box.iters = ITERS;
    for (int32_t i = 0; i < N; i++) {
        if (__koral_vt_spawn(&ctxs[i], 0, mutex_body, &box) != 0) {
            printf("mutex_spawn_failed %d\n", (int)i);
            return 2;
        }
    }
    int64_t last_counter = -1;
    int32_t stall = 0;
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < N; i++) {
            done += (ctxs[i].finished != 0);
        }
        if (done == N) {
            break;
        }
        if (box.counter == last_counter) {
            stall++;
        } else {
            stall = 0;
            last_counter = box.counter;
        }
        if (stall == 3000) {
            // Watchdog: no counter progress for ~3s while vthreads remain.
            printf("STALL done=%d counter=%lld\n", (int)done, (long long)box.counter);
            return 9;
        }
        __koral_vt_sleep_ms(1);
    }
    int ok = (box.counter == (int64_t)N * ITERS);
    printf("mutex_storm %s (%lld)\n", ok ? "ok" : "FAIL", (long long)box.counter);
    for (int32_t i = 0; i < N; i++) {
        __koral_vt_ctx_destroy(&ctxs[i]);
    }
    __koral_mutex_destroy(box.mutex);
    return ok ? 0 : 3;
}

// ---- 2. producer/consumer ----------------------------------------------------

typedef struct {
    void* mutex;
    void* not_full;
    void* not_empty;
    int64_t buf[64];
    int32_t head, count;
    int64_t produced, consumed;
    int32_t items;
} PCBox;

static void producer_body(void* arg) {
    PCBox* b = (PCBox*)arg;
    for (int32_t i = 0; i < b->items; i++) {
        __koral_mutex_lock(b->mutex);
        while (b->count == 64) {
            __koral_condvar_wait(b->not_full, b->mutex);
        }
        b->buf[(b->head + b->count) % 64] = i;
        b->count++;
        b->produced++;
        __koral_condvar_signal(b->not_empty);
        __koral_mutex_unlock(b->mutex);
    }
    // Wake every consumer so parked ones can see "all produced, buffer empty"
    // and terminate (a lone signal would strand the rest).
    __koral_mutex_lock(b->mutex);
    __koral_condvar_broadcast(b->not_empty);
    __koral_mutex_unlock(b->mutex);
}

static void consumer_body(void* arg) {
    PCBox* b = (PCBox*)arg;
    for (;;) {
        __koral_mutex_lock(b->mutex);
        while (b->count == 0) {
            if (b->produced == (int64_t)b->items * 4 && b->count == 0) {
                __koral_mutex_unlock(b->mutex);
                return;
            }
            __koral_condvar_wait(b->not_empty, b->mutex);
        }
        (void)b->buf[b->head];
        b->head = (b->head + 1) % 64;
        b->count--;
        b->consumed++;
        __koral_condvar_signal(b->not_full);
        __koral_mutex_unlock(b->mutex);
    }
}

static int test_prod_cons(void) {
    enum { PROD = 4, CONS = 4, ITEMS = 500 };
    static __koral_VtCtx pctx[PROD], cctx[CONS];
    PCBox box;
    memset(&box, 0, sizeof(box));
    box.mutex = __koral_mutex_create();
    box.not_full = __koral_condvar_create();
    box.not_empty = __koral_condvar_create();
    box.items = ITEMS;
    for (int32_t i = 0; i < CONS; i++) {
        if (__koral_vt_spawn(&cctx[i], 0, consumer_body, &box) != 0) return 2;
    }
    for (int32_t i = 0; i < PROD; i++) {
        if (__koral_vt_spawn(&pctx[i], 0, producer_body, &box) != 0) return 2;
    }
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < PROD; i++) done += (pctx[i].finished != 0);
        for (int32_t i = 0; i < CONS; i++) done += (cctx[i].finished != 0);
        if (done == PROD + CONS) break;
        __koral_vt_sleep_ms(1);
    }
    int ok = (box.consumed == (int64_t)PROD * ITEMS) &&
             (box.produced == (int64_t)PROD * ITEMS);
    printf("prod_cons %s (prod=%lld cons=%lld)\n", ok ? "ok" : "FAIL",
           (long long)box.produced, (long long)box.consumed);
    __koral_condvar_destroy(box.not_full);
    __koral_condvar_destroy(box.not_empty);
    __koral_mutex_destroy(box.mutex);
    return ok ? 0 : 3;
}

// ---- 3. timed wait -----------------------------------------------------------

typedef struct {
    void* mutex;
    void* cv;
    int32_t rc;
    double elapsed;
} TimedBox;

static void timed_waiter_body(void* arg) {
    TimedBox* b = (TimedBox*)arg;
    __koral_mutex_lock(b->mutex);
    double t0 = now_ms();
    b->rc = __koral_condvar_wait_timeout(b->cv, b->mutex, 150);
    b->elapsed = now_ms() - t0;
    __koral_mutex_unlock(b->mutex);
}

static void timed_signaler_body(void* arg) {
    TimedBox* b = (TimedBox*)arg;
    __koral_vt_sleep_ms(30);
    __koral_mutex_lock(b->mutex);
    __koral_condvar_signal(b->cv);
    __koral_mutex_unlock(b->mutex);
}

static int test_timed_wait(void) {
    static __koral_VtCtx wctx, sctx;
    TimedBox box;
    memset(&box, 0, sizeof(box));
    box.mutex = __koral_mutex_create();
    box.cv = __koral_condvar_create();
    // (a) no signaler: must time out and report 0.
    box.rc = -1;
    if (__koral_vt_spawn(&wctx, 0, timed_waiter_body, &box) != 0) return 2;
    while (!wctx.finished) __koral_vt_sleep_ms(1);
    int ok_a = (box.rc == 0 && box.elapsed >= 100.0 && box.elapsed < 5000.0);
    printf("timed_wait_timeout %s (rc=%d %.0fms)\n", ok_a ? "ok" : "FAIL",
           box.rc, box.elapsed);
    __koral_vt_ctx_destroy(&wctx);
    // (b) with signaler: must be woken early and report 1.
    box.rc = -1;
    if (__koral_vt_spawn(&wctx, 0, timed_waiter_body, &box) != 0) return 2;
    if (__koral_vt_spawn(&sctx, 0, timed_signaler_body, &box) != 0) return 2;
    while (!wctx.finished || !sctx.finished) __koral_vt_sleep_ms(1);
    int ok_b = (box.rc == 1 && box.elapsed < 150.0);
    printf("timed_wait_signal %s (rc=%d %.0fms)\n", ok_b ? "ok" : "FAIL",
           box.rc, box.elapsed);
    __koral_vt_ctx_destroy(&wctx);
    __koral_vt_ctx_destroy(&sctx);
    __koral_condvar_destroy(box.cv);
    __koral_mutex_destroy(box.mutex);
    return (ok_a && ok_b) ? 0 : 3;
}

// ---- 4. yield storm ----------------------------------------------------------

static void yield_body(void* arg) {
    int32_t n = *(int32_t*)arg;
    for (int32_t i = 0; i < n; i++) {
        __koral_vt_yield_now();
    }
}

static int test_yield_storm(void) {
    enum { N = 200, ITERS = 500 };
    static __koral_VtCtx ctxs[N];
    int32_t iters = ITERS;
    double t0 = now_ms();
    for (int32_t i = 0; i < N; i++) {
        if (__koral_vt_spawn(&ctxs[i], 0, yield_body, &iters) != 0) return 2;
    }
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < N; i++) done += (ctxs[i].finished != 0);
        if (done == N) break;
        __koral_vt_sleep_ms(1);
    }
    double elapsed = now_ms() - t0;
    int ok = (elapsed < 30000.0);
    printf("yield_storm %s (%.0fms)\n", ok ? "ok" : "FAIL", elapsed);
    for (int32_t i = 0; i < N; i++) __koral_vt_ctx_destroy(&ctxs[i]);
    return ok ? 0 : 3;
}

// ---- 5. sleep overlap --------------------------------------------------------

static void sleep_body(void* arg) {
    (void)arg;
    __koral_vt_sleep_ms(50);
}

static int test_sleep_overlap(void) {
    enum { N = 20 };
    static __koral_VtCtx ctxs[N];
    double t0 = now_ms();
    for (int32_t i = 0; i < N; i++) {
        if (__koral_vt_spawn(&ctxs[i], 0, sleep_body, NULL) != 0) return 2;
    }
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < N; i++) done += (ctxs[i].finished != 0);
        if (done == N) break;
        __koral_vt_sleep_ms(1);
    }
    double elapsed = now_ms() - t0;
    // 20 serial sleeps would take >= 1000ms; concurrent must be far less.
    int ok = (elapsed < 500.0);
    printf("sleep_overlap %s (%.0fms)\n", ok ? "ok" : "FAIL", elapsed);
    for (int32_t i = 0; i < N; i++) __koral_vt_ctx_destroy(&ctxs[i]);
    return ok ? 0 : 3;
}

// ---- 6. timer cancel ---------------------------------------------------------

typedef struct {
    void* tctx;
    int32_t rc;
    double elapsed;
} CancelBox;

static void cancel_sleeper_body(void* arg) {
    CancelBox* b = (CancelBox*)arg;
    double t0 = now_ms();
    b->rc = __koral_timer_sleep(b->tctx, 30, 0);  // 30s unless cancelled
    b->elapsed = now_ms() - t0;
}

static int test_timer_cancel(void) {
    static __koral_VtCtx sctx;
    CancelBox box;
    memset(&box, 0, sizeof(box));
    box.tctx = __koral_timer_context_create();
    box.rc = -1;
    if (__koral_vt_spawn(&sctx, 0, cancel_sleeper_body, &box) != 0) return 2;
    __koral_vt_sleep_ms(30);
    __koral_timer_context_cancel(box.tctx);
    while (!sctx.finished) __koral_vt_sleep_ms(1);
    int ok = (box.rc == 1 && box.elapsed < 5000.0);
    printf("timer_cancel %s (rc=%d %.0fms)\n", ok ? "ok" : "FAIL", box.rc,
           box.elapsed);
    __koral_vt_ctx_destroy(&sctx);
    __koral_timer_context_destroy(box.tctx);
    return ok ? 0 : 3;
}

// ---- 7. rwlock ---------------------------------------------------------------

typedef struct {
    void* rw;
    int64_t value;
    int32_t w_iters;
} RwBox;

static void rw_reader_body(void* arg) {
    RwBox* b = (RwBox*)arg;
    for (int32_t i = 0; i < 200; i++) {
        __koral_shared_mutex_read_lock(b->rw);
        (void)b->value;
        __koral_shared_mutex_read_unlock(b->rw);
    }
}

static void rw_writer_body(void* arg) {
    RwBox* b = (RwBox*)arg;
    for (int32_t i = 0; i < b->w_iters; i++) {
        __koral_shared_mutex_write_lock(b->rw);
        b->value++;
        __koral_shared_mutex_write_unlock(b->rw);
    }
}

static int test_rwlock(void) {
    enum { READERS = 8, WRITERS = 4, WITERS = 100 };
    static __koral_VtCtx rctx[READERS], wctx[WRITERS];
    RwBox box;
    memset(&box, 0, sizeof(box));
    box.rw = __koral_shared_mutex_create();
    box.w_iters = WITERS;
    for (int32_t i = 0; i < READERS; i++) {
        if (__koral_vt_spawn(&rctx[i], 0, rw_reader_body, &box) != 0) return 2;
    }
    for (int32_t i = 0; i < WRITERS; i++) {
        if (__koral_vt_spawn(&wctx[i], 0, rw_writer_body, &box) != 0) return 2;
    }
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < READERS; i++) done += (rctx[i].finished != 0);
        for (int32_t i = 0; i < WRITERS; i++) done += (wctx[i].finished != 0);
        if (done == READERS + WRITERS) break;
        __koral_vt_sleep_ms(1);
    }
    int ok = (box.value == (int64_t)WRITERS * WITERS);
    printf("rwlock %s (%lld)\n", ok ? "ok" : "FAIL", (long long)box.value);
    for (int32_t i = 0; i < READERS; i++) __koral_vt_ctx_destroy(&rctx[i]);
    for (int32_t i = 0; i < WRITERS; i++) __koral_vt_ctx_destroy(&wctx[i]);
    __koral_shared_mutex_destroy(box.rw);
    return ok ? 0 : 3;
}

// ---- 8. unparkable blocking -------------------------------------------------

static void blocking_body(void* arg) {
    (void)arg;
    os_sleep_ms(30);  // an un-parkable foreign-style block
}

static int test_unparkable_blocking(void) {
    enum { N = 8 };
    static __koral_VtCtx ctxs[N];
    for (int32_t i = 0; i < N; i++) {
        if (__koral_vt_spawn(&ctxs[i], 0, blocking_body, NULL) != 0) return 2;
    }
    for (;;) {
        int32_t done = 0;
        for (int32_t i = 0; i < N; i++) done += (ctxs[i].finished != 0);
        if (done == N) break;
        __koral_vt_sleep_ms(1);
    }
    printf("blocking_contract ok\n");
    for (int32_t i = 0; i < N; i++) __koral_vt_ctx_destroy(&ctxs[i]);
    return 0;
}


// The 2026-12-03 model: concurrent bodies need a thread group, and a raw C
// main has none -- run the test body inside a parallel root so the group
// exists. (Koral programs always have one: __koral_run_main builds it.)
static int (*g_root_fn)(void);
static int g_root_code;
static void root_entry(void* arg) {
    (void)arg;
    g_root_code = g_root_fn();
}
static int run_in_group(int (*fn)(void)) {
    g_root_fn = fn;
    uint8_t* h = NULL;
    uint64_t t = 0;
    struct __koral_Closure c;
    c.fn = (void*)root_entry;
    c.env = NULL;
    c.drop = NULL;
    if (__koral_spawn_parallel(&h, &t, c, 0) != 0) {
        return 2;
    }
    (void)__koral_thread_join(h);
    return g_root_code;
}

static int test_main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int rc = 0;
    rc |= test_mutex_storm();
    rc |= test_prod_cons();
    rc |= test_timed_wait();
    rc |= test_yield_storm();
    rc |= test_sleep_overlap();
    rc |= test_timer_cancel();
    rc |= test_rwlock();
    rc |= test_unparkable_blocking();
    if (rc == 0) {
        printf("all_ok\n");
    }
    return rc;
}

int main(void) { return run_in_group(test_main); }
