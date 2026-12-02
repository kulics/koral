// pin_api_pin — P2b: pin API + worker-count config (virtual-thread-design.md
// P2). Modes (argv[1]):
//
//   "pin"  (default) — a POOLED virtual thread pinned with pin_current_thread
//              keeps its carrier OS thread across every wait (the wait blocks
//              the carrier instead of parking, so there is no migration by
//              construction): C TLS and thread affinity stay stable. An
//              unpinned control runs the same waits and reports (not asserts)
//              how often its carrier changed -- on a many-carrier pool that is
//              the discriminating contrast.
//   "pool" — verify.sh runs this with KORAL_WORKERS=2: 200 sleeping tasks must
//              all complete on the 2-carrier pool (the pool's first user counts
//              as one carrier).
//
// Process-lifetime raw contexts (no free after spawn -- the worker loop
// finalizes them post-`finished`; freeing needs the handle path).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "koral_runtime.h"

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
static uintptr_t os_thread_token(void) { return (uintptr_t)GetCurrentThreadId(); }
#else
#include <pthread.h>
static uintptr_t os_thread_token(void) { return (uintptr_t)pthread_self(); }
#endif

extern int32_t __koral_thread_pin(void);
extern int32_t __koral_thread_unpin(void);

static volatile int g_pin_ok = 0;
static volatile int g_control_migrations = -1;
static volatile int g_tasks_done = 0;

static void pinned_body(void* arg) {
    (void)arg;
    int32_t was_pinned = __koral_thread_pin();
    uintptr_t first = os_thread_token();
    int stable = 1;
    for (int i = 0; i < 20; i++) {
        __koral_vt_sleep_ms(5);  // scheduler wait: unpinned this may migrate
        if (os_thread_token() != first) {
            stable = 0;
        }
    }
    if (stable && was_pinned == 0) {
        g_pin_ok = 1;
    }
    (void)__koral_thread_unpin();
}

static void control_body(void* arg) {
    (void)arg;
    uintptr_t first = os_thread_token();
    int migrations = 0;
    uintptr_t last = first;
    for (int i = 0; i < 20; i++) {
        __koral_vt_sleep_ms(5);
        uintptr_t t = os_thread_token();
        if (t != last) {
            migrations++;
            last = t;
        }
    }
    g_control_migrations = migrations;
}

static void task_body(void* arg) {
    (void)arg;
    __koral_vt_sleep_ms(2);
    __atomic_fetch_add(&g_tasks_done, 1, __ATOMIC_RELAXED);
}

static __koral_VtCtx* spawn_one(void (*fn)(void*)) {
    __koral_VtCtx* c = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
    if (c == NULL || __koral_vt_spawn(c, 0, fn, NULL) != 0) {
        printf("spawn_failed\n");
        exit(2);
    }
    return c;
}

static void wait_done(__koral_VtCtx* c) {
    while (c->finished == 0) {
        __koral_vt_sleep_ms(1);
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char* mode = (argc > 1) ? argv[1] : "pin";
    printf("workers=%u\n", __koral_hardware_concurrency());

    if (strcmp(mode, "pool") == 0) {
        int n = 200;
        __koral_VtCtx** ctxs =
            (__koral_VtCtx**)calloc((size_t)n, sizeof(__koral_VtCtx*));
        for (int i = 0; i < n; i++) {
            ctxs[i] = spawn_one(task_body);
        }
        for (int i = 0; i < n; i++) {
            wait_done(ctxs[i]);
        }
        free(ctxs);
        printf("tasks=%d\n", g_tasks_done);
        if (g_tasks_done != n) {
            printf("tasks_fail\n");
            return 1;
        }
        printf("all_ok\n");
        return 0;
    }

    __koral_VtCtx* pinned = spawn_one(pinned_body);
    __koral_VtCtx* control = spawn_one(control_body);
    wait_done(pinned);
    wait_done(control);
    if (!g_pin_ok) {
        printf("pin_fail\n");
        return 1;
    }
    printf("pin ok (carrier stable across 20 waits)\n");
    printf("control migrations=%d (informational)\n", g_control_migrations);
    printf("all_ok\n");
    return 0;
}
