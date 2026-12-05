// Detached concurrent bodies do not return a Thread handle, so the group
// loop owns their final context/stack reclamation. This pin tracks every
// runtime allocation whose size matches __koral_VtCtx. One permanent timer
// service context is expected after the first concurrent spawn; every
// additional VtCtx must be reclaimed, with no live detached context left.

#include "koral_runtime.h"

#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef union {
    max_align_t align;
    size_t size;
} TrackedHeader;

static _Atomic int32_t g_live_contexts;

void* koral_test_malloc(size_t size) {
    TrackedHeader* header =
        (TrackedHeader*)malloc(sizeof(TrackedHeader) + size);
    if (header == NULL) {
        return NULL;
    }
    header->size = size;
    if (size == sizeof(__koral_VtCtx)) {
        atomic_fetch_add(&g_live_contexts, 1);
    }
    return header + 1;
}

void* koral_test_calloc(size_t count, size_t size) {
    if (size != 0 && count > (SIZE_MAX - sizeof(TrackedHeader)) / size) {
        return NULL;
    }
    size_t total = count * size;
    void* raw = koral_test_malloc(total);
    if (raw != NULL) {
        memset(raw, 0, total);
    }
    return raw;
}

void* koral_test_realloc(void* ptr, size_t size) {
    if (ptr == NULL) {
        return koral_test_malloc(size);
    }
    TrackedHeader* header = (TrackedHeader*)ptr - 1;
    size_t old_size = header->size;
    TrackedHeader* resized =
        (TrackedHeader*)realloc(header, sizeof(TrackedHeader) + size);
    if (resized == NULL) {
        return NULL;
    }
    resized->size = size;
    if (old_size == sizeof(__koral_VtCtx)) {
        atomic_fetch_sub(&g_live_contexts, 1);
    }
    if (size == sizeof(__koral_VtCtx)) {
        atomic_fetch_add(&g_live_contexts, 1);
    }
    return resized + 1;
}

void koral_test_free(void* ptr) {
    if (ptr == NULL) {
        return;
    }
    TrackedHeader* header = (TrackedHeader*)ptr - 1;
    if (header->size == sizeof(__koral_VtCtx)) {
        atomic_fetch_sub(&g_live_contexts, 1);
    }
    free(header);
}

#define BODIES 500

static _Atomic int32_t g_completed;

static void detached_body(void) {
    atomic_fetch_add(&g_completed, 1);
}

static void group_body(void) {
    struct __koral_Closure closure;
    closure.fn = (void*)detached_body;
    closure.env = NULL;
    closure.drop = NULL;
    for (int i = 0; i < BODIES; i++) {
        if (__koral_spawn_concurrent(NULL, NULL, closure, 0) != 0) {
            fprintf(stderr, "detached spawn failed\n");
            abort();
        }
        if ((i & 15) == 15) {
            __koral_vt_yield_now();
        }
    }
    while (atomic_load(&g_completed) != BODIES) {
        __koral_vt_yield_now();
    }
}

int main(void) {
#if defined(_WIN32) || defined(_WIN64)
    (void)_putenv_s("KORAL_STALL_REPORT_MS", "0");
#else
    (void)setenv("KORAL_STALL_REPORT_MS", "0", 1);
#endif
    struct __koral_Closure closure;
    closure.fn = (void*)group_body;
    closure.env = NULL;
    closure.drop = NULL;
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    if (__koral_spawn_parallel(&handle, &tid, closure, 0) != 0) {
        fprintf(stderr, "group spawn failed\n");
        return 1;
    }
    if (__koral_thread_join(handle) != 0) {
        return 1;
    }
    if (atomic_load(&g_completed) != BODIES) {
        fprintf(stderr, "completed=%d\n", atomic_load(&g_completed));
        return 1;
    }
    int32_t live = atomic_load(&g_live_contexts);
    for (int i = 0; i < 10000 && live > 1; i++) {
        __koral_thread_yield();
        live = atomic_load(&g_live_contexts);
    }
    if (live != 1) {
        fprintf(stderr, "unexpected live contexts=%d (timer service = 1)\n", live);
        return 1;
    }
    printf("detached_reclaim_ok\n");
    return 0;
}
