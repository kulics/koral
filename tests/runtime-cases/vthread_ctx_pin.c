// Pins the virtual-thread execution-context core (virtual-thread-design.md
// P0). One virtual thread = one full policy-sized stack + a saved register
// context; the platform back-ends are the Windows Fiber API and per-arch
// assembly on POSIX. Three things are pinned here:
//
//   1. mechanics -- a virtual thread runs real recursion (fib) on its own
//      stack and the value round-trips; ping-pong switching lands both sides
//      exactly where they suspended;
//   2. cost      -- per-switch and per-create numbers are printed for the P0
//      report, with huge-margin ceilings so a catastrophic regression (e.g. a
//      syscall sneaking into the switch) fails the pin without flaking;
//   3. overflow  -- a runaway recursion on a virtual-thread stack dies with
//      the same one-line report a thread makes, because the overflow
//      classifier consults the context's own stack bounds (the pthread query
//      would answer for the carrier thread's stack):
//
//          Panic: stack overflow (thread: vt-overflow)
//
// Mode 2 runs the recursion and MUST die; scripts/verify.sh greps the line.
//
// Build (see the "vthread context pins" stage in scripts/verify.sh):
//   clang vthread_ctx_pin.c std/koral_runtime.c std/runtime/*.c -I std -o vthread_ctx_pin

#include "koral_runtime.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static double now_ns(void) {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e9 / (double)f.QuadPart;
}
#else
#include <time.h>
static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}
#endif

static int64_t fib(int n) {
    return (n < 2) ? (int64_t)n : fib(n - 1) + fib(n - 2);
}

typedef struct {
    int64_t value;
    int32_t iters;
} Box;

static void fib_body(void* arg) {
    Box* b = (Box*)arg;
    b->value = fib(27);
}

// Each swap_to(return_to) lands back in the worker's swap; the swap returns
// here only when the worker swaps in again.
static void pong_body(void* arg) {
    Box* b = (Box*)arg;
    __koral_VtCtx* self = __koral_vt_current();
    for (int32_t i = 0; i < b->iters; i++) {
        __koral_vt_swap_to(self->return_to);
    }
}

__attribute__((noinline)) static int eat(int depth, uintptr_t* marks) {
    char pad;
    if (marks != NULL) {
        marks[depth] = (uintptr_t)&pad;
    }
    if (depth <= 0) {
        return 1;
    }
    int r = eat(depth - 1, marks);
    pad = (char)r;
    return r;
}

static void overflow_body(void* arg) {
    (void)arg;
    // Same call Task.spawn's wrapper makes first: the overflow report must
    // name the virtual thread, not the carrier.
    __koral_thread_set_name((uint8_t*)"vt-overflow", 11);
    uintptr_t marks[2] = {0, 0};
    (void)eat(1, marks);
    size_t frame = (size_t)(marks[1] - marks[0]);
    size_t depth = (frame > 0) ? ((size_t)(512 * 1024) / frame) : 1;
    (void)eat((int)depth, NULL);
    printf("survived\n");
    fflush(stdout);
}

static int run_overflow(void) {
    __koral_VtCtx ctx;
    if (__koral_vt_ctx_create(&ctx, 256 * 1024, overflow_body, NULL) != 0) {
        printf("create_failed\n");
        return 2;
    }
    __koral_vt_swap_to(&ctx);
    printf("no_overflow\n");
    return 3;
}

#define PINGPONG_ITERS 200000
#define CREATE_CYCLES 2000
#define POLICY_CTXS 256

static int run_mechanics(void) {
    // 1. Real recursion on a virtual-thread stack round-trips its value.
    Box box;
    memset(&box, 0, sizeof(box));
    __koral_VtCtx ctx;
    if (__koral_vt_ctx_create(&ctx, 256 * 1024, fib_body, &box) != 0) {
        printf("create_failed\n");
        return 2;
    }
    __koral_vt_swap_to(&ctx);
    if (ctx.finished == 0 || box.value != fib(27)) {
        printf("fib_mismatch\n");
        return 3;
    }
    __koral_vt_ctx_destroy(&ctx);

    // 2. Ping-pong cost: each worker swap runs one pong swap back, so the
    //    timed loop performs 2 * PINGPONG_ITERS switches. One untimed "reap"
    //    swap afterwards lets pong's last swap return and the body finish.
    Box pbox;
    memset(&pbox, 0, sizeof(pbox));
    pbox.iters = PINGPONG_ITERS;
    __koral_VtCtx pctx;
    if (__koral_vt_ctx_create(&pctx, 256 * 1024, pong_body, &pbox) != 0) {
        printf("create_failed\n");
        return 2;
    }
    double t0 = now_ns();
    for (int32_t i = 0; i < PINGPONG_ITERS; i++) {
        __koral_vt_swap_to(&pctx);
    }
    double t1 = now_ns();
    __koral_vt_swap_to(&pctx);  // reap
    if (pctx.finished == 0) {
        printf("pong_unfinished\n");
        return 4;
    }
    __koral_vt_ctx_destroy(&pctx);
    double swap_ns = (t1 - t0) / (2.0 * (double)PINGPONG_ITERS);

    // 3. Create/destroy cost on small stacks (never switched in).
    double t2 = now_ns();
    for (int32_t i = 0; i < CREATE_CYCLES; i++) {
        __koral_VtCtx c;
        if (__koral_vt_ctx_create(&c, 256 * 1024, fib_body, &box) != 0) {
            printf("create_failed\n");
            return 2;
        }
        __koral_vt_ctx_destroy(&c);
    }
    double t3 = now_ns();
    double create_us = (t3 - t2) / (double)CREATE_CYCLES / 1000.0;

    // 4. Many full-policy stacks at once: reservation, not commit (same
    //    contract as thread stacks).
    static __koral_VtCtx many[POLICY_CTXS];
    for (int32_t i = 0; i < POLICY_CTXS; i++) {
        if (__koral_vt_ctx_create(&many[i], 0, fib_body, &box) != 0) {
            printf("policy_create_failed %d\n", (int)i);
            return 5;
        }
    }
    for (int32_t i = 0; i < POLICY_CTXS; i++) {
        __koral_vt_swap_to(&many[i]);
        if (many[i].finished == 0 || box.value != fib(27)) {
            printf("policy_run_failed %d\n", (int)i);
            return 6;
        }
        __koral_vt_ctx_destroy(&many[i]);
    }

    printf("swap_ns=%.1f create_us=%.2f policy_ctxs=%d\n", swap_ns, create_us,
           POLICY_CTXS);
    if (!(swap_ns < 50000.0)) {
        printf("swap_too_slow\n");
        return 7;
    }
    if (!(create_us < 10000.0)) {
        printf("create_too_slow\n");
        return 8;
    }
    printf("all_ok\n");
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "overflow") == 0) {
        return run_overflow();
    }
    return run_mechanics();
}
