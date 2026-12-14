// Dump pin (issue 15): __koral_dump_state must enumerate every thread group
// and its execution bodies with a stable, greppable shape. The pin runs one
// entry body + one parked child and dumps mid-wait; the runner requires a
// "koral-dump" group line and a body line naming both states.
//
// Build (see "watchdog + dump pins" in scripts/verify.sh):
//   clang dump_state_pin.c std/koral_runtime.c std/runtime/*.c -I std -o dump_state_pin

#include "koral_runtime.h"

#include <stdint.h>
#include <stdio.h>

static void sleeper_body(void* arg) {
    (void)arg;
    __koral_vt_sleep_ms(400);  // parked body in the dump window
}

static int test_main(void) {
    static __koral_VtCtx ctx;
    if (__koral_vt_spawn(&ctx, 0, sleeper_body, NULL) != 0) return 2;
    __koral_vt_sleep_ms(100);  // let the child park, then dump
    __koral_dump_state();
    __koral_vt_sleep_ms(500);  // let the child finish before teardown
    __koral_vt_ctx_destroy(&ctx);
    printf("dump_ok\n");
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
