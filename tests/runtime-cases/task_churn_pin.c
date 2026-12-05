// Task/timer churn pin (bug class 9 guard): the exact load shape under which
// the worker loop's stale `vt->finished` read double-published a finished
// context (double-free of its stack + context struct; crashes showed up as
// ntdll heap internals, GS-cookie fast-fails, and smashed return addresses).
//
// Shape: N (waiter, canceller) pairs where the churner thread does Task.parallel
// style spawns through the FULL handle path (spawn_parallel + join) while
// tasks churn a timer context with cancel/rebuild races under a mutex, and
// cancellers yield-loop to force park/re-enqueue cycles. The bug needed PARALLEL
// LOAD (preemption between a worker's finalizer re-enqueue and its finished
// read), so verify.sh runs this as a battery of concurrent processes; a single
// run may pass even with the bug present.
//
// Contract observed: one sleeper per timer context, reset never during wait
// (the std layer's guarantee); closure envs carry the refcount header the
// retain/release protocol requires (retain = ++*env).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
extern int64_t __koral_write(int32_t fd, const uint8_t* buf, uint64_t count);
static void wout(const char* m) { (void)__koral_write(2, (const uint8_t*)m, strlen(m)); }
#include <stdlib.h>

#include "koral_runtime.h"

extern void* __koral_mutex_create(void);
extern void __koral_mutex_lock(void* m);
extern void __koral_mutex_unlock(void* m);
extern void* __koral_timer_context_create(void);
extern void __koral_timer_context_cancel(void* c);
extern void __koral_timer_context_destroy(void* c);
extern int32_t __koral_timer_sleep(void* c, int64_t secs, int64_t nanos);
extern int32_t __koral_spawn_parallel(uint8_t** out_handle, uint64_t* out_tid,
                                     struct __koral_Closure closure,
                                     uint64_t stack_size);
extern int32_t __koral_thread_join(uint8_t* handle);

// One (waiter, canceller) pair per timer context.
typedef struct {
    void* mutex;
    void* ctx;
    volatile int cancelled;
    volatile int stop;
} Pair;

// Closure env protocol: the first word at `env` is a REFCOUNT (retain/release
// do ++*/--* on it) -- a raw arg must live behind such a header.
typedef struct {
    intptr_t refcount;
    Pair* pair;
} Env;

#define NPAIRS 6
#define NITER 200

static Pair g_pairs[NPAIRS];

static void churner_body(void* arg) {
    Pair* p = ((Env*)arg)->pair;
    for (int i = 0; i < NITER; i++) {
        __koral_mutex_lock(p->mutex);
        if (p->cancelled) {
            __koral_timer_context_destroy(p->ctx);
            p->ctx = __koral_timer_context_create();
            p->cancelled = 0;
        }
        void* ctx = p->ctx;
        __koral_mutex_unlock(p->mutex);
        (void)__koral_timer_sleep(ctx, 0, 1000000);
    }
    fprintf(stderr, "churner done\n");
}

static void canceller_body(void* arg) {
    Pair* p = ((Env*)arg)->pair;
    while (__atomic_load_n(&p->stop, __ATOMIC_ACQUIRE) == 0) {
        __koral_mutex_lock(p->mutex);
        if (!p->cancelled) {
            __koral_timer_context_cancel(p->ctx);
            p->cancelled = 1;
        }
        __koral_mutex_unlock(p->mutex);
        __koral_vt_yield_now();
    }
}

static uint8_t* spawn(void (*fn)(void*), void* env) {
    struct __koral_Closure c;
    c.fn = fn;
    c.env = env;
    c.drop = NULL;
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    if (__koral_spawn_parallel(&handle, &tid, c, 0) != 0) {
        printf("spawn_failed\n");
        exit(2);
    }
    return handle;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static Env envs[NPAIRS];
    uint8_t* churners[NPAIRS];
    uint8_t* cancellers[NPAIRS];
    for (int i = 0; i < NPAIRS; i++) {
        g_pairs[i].mutex = __koral_mutex_create();
        g_pairs[i].ctx = __koral_timer_context_create();
        g_pairs[i].cancelled = 0;
        g_pairs[i].stop = 0;
        envs[i].refcount = 1;
        envs[i].pair = &g_pairs[i];
        churners[i] = spawn(churner_body, &envs[i]);
        cancellers[i] = spawn(canceller_body, &envs[i]);
    }
    for (int i = 0; i < NPAIRS; i++) {
        fprintf(stderr, "join churner %d\n", i);
        (void)__koral_thread_join(churners[i]);
    }
    for (int i = 0; i < NPAIRS; i++) {
        if (cancellers[i] == NULL) {
            continue;
        }
        fprintf(stderr, "join canceller %d\n", i);
        __atomic_store_n(&g_pairs[i].stop, 1, __ATOMIC_RELEASE);
        (void)__koral_thread_join(cancellers[i]);
    }
    printf("all_ok\n");
    return 0;
}
