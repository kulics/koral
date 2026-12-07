// Default concurrent stacks reserve reusable slab address space, but Windows
// must not commit 8MiB for every idle body. This pin keeps many bodies alive
// at once so serial create/destroy reuse cannot hide eager commitment.
#include "koral_runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <psapi.h>
#endif

extern int32_t __koral_spawn_parallel(
    uint8_t** out_handle, uint64_t* out_tid,
    struct __koral_Closure closure, uint64_t stack_size);
extern int32_t __koral_spawn_concurrent(
    uint8_t** out_handle, uint64_t* out_tid,
    struct __koral_Closure closure, uint64_t stack_size);
extern int32_t __koral_thread_join(uint8_t* handle);

#define HOLDERS 64

typedef struct {
    intptr_t refcount;
    volatile int ready;
    volatile int release;
    uint8_t* handles[HOLDERS];
    size_t commit_before;
    size_t commit_held;
    int failed;
} Probe;

static size_t process_commit_bytes(void) {
#if defined(_WIN32) || defined(_WIN64)
    PROCESS_MEMORY_COUNTERS counters;
    if (GetProcessMemoryInfo(
            GetCurrentProcess(), &counters, sizeof(counters))) {
        return (size_t)counters.PagefileUsage;
    }
#endif
    return 0;
}

static void holder_body(void* raw) {
    Probe* probe = (Probe*)raw;
    volatile uintptr_t pad[32];
    for (int i = 0; i < 32; i++) {
        pad[i] = (uintptr_t)i;
    }
    __atomic_fetch_add(&probe->ready, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&probe->release, __ATOMIC_ACQUIRE) == 0) {
        __koral_vt_yield_now();
    }
}

static void entry_body(void* raw) {
    Probe* probe = (Probe*)raw;
    probe->commit_before = process_commit_bytes();
    struct __koral_Closure holder;
    holder.fn = holder_body;
    holder.env = probe;
    holder.drop = NULL;
    for (int i = 0; i < HOLDERS; i++) {
        uint64_t tid = 0;
        if (__koral_spawn_concurrent(
                &probe->handles[i], &tid, holder, 0) != 0) {
            probe->failed = 1;
            __atomic_store_n(&probe->release, 1, __ATOMIC_RELEASE);
            return;
        }
    }
    while (__atomic_load_n(&probe->ready, __ATOMIC_ACQUIRE) != HOLDERS) {
        __koral_vt_yield_now();
    }
    probe->commit_held = process_commit_bytes();
    __atomic_store_n(&probe->release, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < HOLDERS; i++) {
        if (probe->handles[i] != NULL &&
            __koral_thread_join(probe->handles[i]) != 0) {
            probe->failed = 1;
        }
    }
}

int main(void) {
    Probe probe;
    memset(&probe, 0, sizeof(probe));
    probe.refcount = 1;

    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure entry;
    entry.fn = entry_body;
    entry.env = &probe;
    entry.drop = NULL;
    if (__koral_spawn_parallel(&handle, &tid, entry, 0) != 0) {
        printf("spawn_failed\n");
        return 1;
    }
    if (__koral_thread_join(handle) != 0 || probe.failed) {
        printf("join_failed\n");
        return 1;
    }

#if defined(_WIN32) || defined(_WIN64)
    size_t growth = probe.commit_held >= probe.commit_before
                        ? probe.commit_held - probe.commit_before
                        : 0;
    if (growth >= (size_t)32 * 1024 * 1024) {
        printf("slab_commit_fail growth=%llu\n",
               (unsigned long long)growth);
        return 1;
    }
    printf("slab_reserve_ok growth=%llu\n", (unsigned long long)growth);
#else
    printf("slab_reserve_ok\n");
#endif
    printf("all_ok\n");
    return 0;
}
