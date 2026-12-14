// Stall watchdog pin (issue 15, 2026-12-05): a group whose run queue is
// non-empty but whose loop has not dispatched for KORAL_STALL_REPORT_MS must
// be reported. The constructed shape: the entry body spawns a busy-spin
// sibling (never yields) and a second sibling, then sleeps -- the loop runs
// the spin body while the idle sibling sits queued, which is exactly the
// cooperative-scheduling starvation the watchdog must catch.
//
// Build (see "watchdog + dump pins" in scripts/verify.sh):
//   clang watchdog_stall_pin.c std/koral_runtime.c std/runtime/*.c -I std -o watchdog_stall_pin
// Run with KORAL_STALL_REPORT_MS=100; the runner greps stderr for
// "Koral stall watchdog:".

#include "koral_runtime.h"

#include <stdint.h>
#include <stdio.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static uint64_t now_ms(void) { return (uint64_t)GetTickCount64(); }
#else
#include <time.h>
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}
#endif

static void spin_body(void* arg) {
    (void)arg;
    // Wall-clock spin: a fixed iteration count would be platform-dependent
    // and could fall under the watchdog threshold on a fast machine.
    uint64_t start = now_ms();
    volatile uint64_t x = 0;
    while (now_ms() - start < 1500) {
        x++;
    }
}

static void idle_body(void* arg) { (void)arg; }

static int test_main(void) {
    static __koral_VtCtx spin_ctx;
    static __koral_VtCtx idle_ctx;
    if (__koral_vt_spawn(&spin_ctx, 0, spin_body, NULL) != 0) return 2;
    if (__koral_vt_spawn(&idle_ctx, 0, idle_body, NULL) != 0) return 2;
    // Park the entry: the loop is free to run the spin body with the idle
    // body queued behind it -- the watchdog window.
    __koral_vt_sleep_ms(2500);
    __koral_vt_ctx_destroy(&spin_ctx);
    __koral_vt_ctx_destroy(&idle_ctx);
    printf("stall_shape_ok\n");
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
