// Pins the unified stack-overflow report (2026-11-13 batch, thread name added
// 2026-11-16). A runaway recursion used to die with a bare platform artifact
// -- SIGSEGV/SIGBUS on macOS, SIGSEGV on Linux, EXCEPTION_STACK_OVERFLOW
// (0xC00000FD) on Windows, and nothing printed. The runtime now reports one
// line, identically on every platform:
//
//     Panic: stack overflow (thread: NAME)
//
// and aborts. NAME is the per-thread name set through
// __koral_thread_set_name (Task.spawn's wrapper closure does this from Koral
// land before the user closure runs); this pin sets "pin-overflow" the same
// way from inside the thread, so the expected line is
//
//     Panic: stack overflow (thread: pin-overflow)
//
// A thread that never sets a name reports `unnamed`; the thread running the
// program's main body reports `main`. The request here is 1 byte (clamps to
// the 64KB floor), so ~256KB of recursion MUST overflow: were the request
// silently upgraded to the 8MB default the recursion would survive and this
// pin fails on "did not crash". Frames stay small on purpose -- on macOS a
// large frame runs __chkstk_darwin, which extends a thread's stack past its
// set size and swallows the overflow (see stack_contract_pin.c).
//
// Mode `slab` creates the same fault on a default-sized concurrent body. That
// body is backed by a per-group fixed slab slot, so it pins the fixed-slot
// guard/TEB path as well as the standalone growable-stack path above.
//
// Build (see the "stack contract pins" stage in scripts/verify.sh):
//   clang stack_overflow_pin.c std/koral_runtime.c std/runtime/*.c -I std -o stack_overflow_pin

#include "koral_runtime.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

static size_t measure_frame(void) {
    uintptr_t marks[2] = {0, 0};
    (void)eat(1, marks);
    return (size_t)(marks[1] - marks[0]);
}

static void overflow_body(void) {
    // The same call Task.spawn's wrapper makes first: name the thread so the
    // overflow report can say who died.
    __koral_thread_set_name((uint8_t*)"pin-overflow", 12);
    size_t frame = measure_frame();
    size_t depth = (frame > 0) ? ((size_t)(256 * 1024) / frame) : 1;
    (void)eat((int)depth, NULL);
    printf("survived\n");
    fflush(stdout);
}

static void slab_overflow_body(void* arg) {
    (void)arg;
    __koral_thread_set_name((uint8_t*)"pin-slab-overflow", 17);
    size_t frame = measure_frame();
    size_t depth = (frame > 0) ? ((size_t)(16 * 1024 * 1024) / frame) : 1;
    (void)eat((int)depth, NULL);
    printf("slab_survived\n");
    fflush(stdout);
}

static void slab_entry_body(void* arg) {
    (void)arg;
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = slab_overflow_body;
    closure.env = NULL;
    closure.drop = NULL;
    if (__koral_spawn_concurrent(&handle, &tid, closure, 0) != 0) {
        printf("slab_spawn_failed\n");
        fflush(stdout);
        return;
    }
    (void)__koral_thread_join(handle);
}

static int run_standalone_overflow(void) {
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = (void*)overflow_body;
    closure.env = NULL;
    closure.drop = NULL;
    if (__koral_spawn_parallel(&handle, &tid, closure, 1) != 0) {
        printf("spawn_failed\n");
        return 2;
    }
    __koral_thread_join(handle);
    printf("no_overflow\n");
    return 3;
}

static int run_slab_overflow(void) {
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = slab_entry_body;
    closure.env = NULL;
    closure.drop = NULL;
    if (__koral_spawn_parallel(&handle, &tid, closure, 0) != 0) {
        printf("slab_spawn_failed\n");
        return 2;
    }
    __koral_thread_join(handle);
    printf("no_slab_overflow\n");
    return 3;
}

int main(int argc, char** argv) {
    if (argc > 1 && strcmp(argv[1], "slab") == 0) {
        return run_slab_overflow();
    }
    return run_standalone_overflow();
}
