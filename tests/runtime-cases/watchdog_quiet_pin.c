// Stall watchdog quiet pin (issue 15): a group that dispatches frequently
// must NEVER be reported, even with a tight threshold. 40 quick bodies
// (yield + 1ms sleep each) keep the run queue draining constantly; any
// "Koral stall watchdog:" line here is a false positive and the pin fails.
//
// Build (see "watchdog + dump pins" in scripts/verify.sh):
//   clang watchdog_quiet_pin.c std/koral_runtime.c std/runtime/*.c -I std -o watchdog_quiet_pin
// Run with KORAL_STALL_REPORT_MS=200; the runner greps stderr and requires
// the report prefix to be ABSENT.

#include "koral_runtime.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { N = 40 };

static _Atomic int g_done = 0;

static void quick_body(void* arg) {
    (void)arg;
    __koral_vt_yield_now();
    __koral_vt_sleep_ms(1);
    atomic_fetch_add(&g_done, 1);
}

static int test_main(void) {
    static __koral_VtCtx ctxs[N];
    for (int32_t i = 0; i < N; i++) {
        if (__koral_vt_spawn(&ctxs[i], 0, quick_body, NULL) != 0) return 2;
    }
    // Wait for the wave: the entry polls, so it dispatches constantly too.
    while (atomic_load(&g_done) < N) {
        __koral_vt_sleep_ms(2);
    }
    for (int32_t i = 0; i < N; i++) {
        __koral_vt_ctx_destroy(&ctxs[i]);
    }
    printf("quiet_ok\n");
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

int main(void) { return run_in_group(test_main); }
