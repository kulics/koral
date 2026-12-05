// vthread_println_pin — the Windows-lost-wake guard (P1b bug class 6 in
// docs/implementation/virtual-thread-implementation.md). The old Fiber
// backend froze at ~25% on exactly this shape: virtual threads hammering a
// mutex whose critical section contains a WRITE SYSCALL (the println path:
// stdout mutex + write). The asm+TEB backend must run it clean.
//
// Shape: N concurrent group bodies x M iterations of
//     mutex_lock -> write("worker line") -> mutex_unlock
// plus a join-style drain. 8 x 300 keeps it fast; the flake window was the
// long-hold lock x context-switch interleave, and every iteration opens it.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "koral_runtime.h"

extern void* __koral_mutex_create(void);
extern void __koral_mutex_destroy(void* mutex);
extern void __koral_mutex_lock(void* mutex);
extern void __koral_mutex_unlock(void* mutex);
extern int64_t __koral_write(int32_t fd, const uint8_t* buf, uint64_t count);

static void* g_lock;
static volatile int g_done = 0;

static void worker_body(void* arg) {
    (void)arg;
    static const uint8_t line[] = "worker line\n";
    for (int i = 0; i < 300; i++) {
        __koral_mutex_lock(g_lock);
        (void)__koral_write(1, line, sizeof(line) - 1);  // the long hold
        __koral_mutex_unlock(g_lock);
    }
    __atomic_fetch_add(&g_done, 1, __ATOMIC_RELAXED);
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
    g_lock = __koral_mutex_create();
    if (g_lock == NULL) {
        printf("create_failed\n");
        return 2;
    }
    int n = 8;
    __koral_VtCtx** ctxs = (__koral_VtCtx**)calloc((size_t)n, sizeof(__koral_VtCtx*));
    for (int i = 0; i < n; i++) {
        ctxs[i] = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
        if (__koral_vt_spawn(ctxs[i], 0, worker_body, NULL) != 0) {
            printf("spawn_failed\n");
            return 2;
        }
    }
    for (int i = 0; i < n; i++) {
        while (ctxs[i]->finished == 0) {
            __koral_vt_sleep_ms(1);
        }
    }
    free(ctxs);
    __koral_mutex_destroy(g_lock);
    printf("workers_done=%d\n", g_done);
    if (g_done != n) {
        printf("done_fail\n");
        return 1;
    }
    printf("all_ok\n");
    return 0;
}

int main(void) { return run_in_group(test_main); }
