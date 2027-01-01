// Pins both hidden lock protocols (concurrency-design.md §对象锁语义):
// __koral_Lock is the non-reentrant access-point short lock, while
// __koral_ReentrantLock backs explicit `locked ... in { ... }` user scopes.
// Both must give mutual exclusion and clean hand-off under contention; the
// reentrant lock must also accept same-thread recursion without deadlock.
//
// Build (see the "runtime stress" stage in scripts/verify.sh):
//   See scripts/verify.sh for the multi-unit tracked runtime build.
//   clang object_lock_stress.c rt.o -o lock_stress

#include "koral_runtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#define THREADS 8
#define ROUNDS 200000

static struct __koral_Lock g_lock;
static struct __koral_ReentrantLock g_reentrant_lock;
static _Atomic int g_guarded = 0;   // only touched under g_lock
static _Atomic int g_reentrant_guarded = 0;
static _Atomic int g_acquire_ok = 0;

// Every thread hammers the same counter under the lock: the critical section
// is a read-modify-write of one word, mirroring `c.hits = c.hits + 1` as two
// separate short-lock accesses in generated code (the read under one lock,
// the write under the next).
static void hammer(void* env) {
    (void)env;
    for (int i = 0; i < ROUNDS; i++) {
        __koral_lock_acquire(&g_lock);
        int v = atomic_load_explicit(&g_guarded, memory_order_relaxed);
        atomic_store_explicit(&g_guarded, v + 1, memory_order_relaxed);
        __koral_lock_release(&g_lock);
    }
}

static void reentrant_hammer(void* env) {
    (void)env;
    for (int i = 0; i < ROUNDS; i++) {
        __koral_reentrant_lock_acquire(&g_reentrant_lock);
        int v = atomic_load_explicit(
            &g_reentrant_guarded, memory_order_relaxed);
        atomic_store_explicit(
            &g_reentrant_guarded, v + 1, memory_order_relaxed);
        if ((i & 1023) == 0) {
            __koral_reentrant_lock_acquire(&g_reentrant_lock);
            __koral_reentrant_lock_release(&g_reentrant_lock);
        }
        __koral_reentrant_lock_release(&g_reentrant_lock);
    }
}

// A fresh acquire/release pair after the lock was last released: the hand-off
// must hand the lock to a waiting or later thread without residue.
static void acquire_probe(void* env) {
    (void)env;
    __koral_lock_acquire(&g_lock);
    atomic_store(&g_acquire_ok, 1);
    __koral_lock_release(&g_lock);
}

static void reentrant_acquire_probe(void* env) {
    (void)env;
    __koral_reentrant_lock_acquire(&g_reentrant_lock);
    atomic_store(&g_acquire_ok, 1);
    __koral_reentrant_lock_release(&g_reentrant_lock);
}

int main(void) {
    __koral_lock_init(&g_lock);
    __koral_reentrant_lock_init(&g_reentrant_lock);

    uint8_t* handles[THREADS];
    for (int t = 0; t < THREADS; t++) {
        uint64_t tid = 0;
        struct __koral_Closure closure;
        closure.fn = (void*)hammer;
        closure.env = NULL;
        closure.drop = NULL;
        if (__koral_spawn_parallel(&handles[t], &tid, closure, 0) != 0) {
            fprintf(stderr, "spawn failed\n");
            return 1;
        }
    }
    for (int t = 0; t < THREADS; t++) {
        __koral_thread_join(handles[t]);
    }

    int expected = THREADS * ROUNDS;
    int got = atomic_load(&g_guarded);
    if (got != expected) {
        fprintf(stderr, "mutual exclusion violated: %d != %d\n", got, expected);
        return 1;
    }

    for (int t = 0; t < THREADS; t++) {
        uint64_t tid = 0;
        struct __koral_Closure closure;
        closure.fn = (void*)reentrant_hammer;
        closure.env = NULL;
        closure.drop = NULL;
        if (__koral_spawn_parallel(&handles[t], &tid, closure, 0) != 0) {
            fprintf(stderr, "reentrant spawn failed\n");
            return 1;
        }
    }
    for (int t = 0; t < THREADS; t++) {
        __koral_thread_join(handles[t]);
    }

    got = atomic_load(&g_reentrant_guarded);
    if (got != expected) {
        fprintf(
            stderr,
            "reentrant mutual exclusion violated: %d != %d\n",
            got,
            expected);
        return 1;
    }

    __koral_reentrant_lock_acquire(&g_reentrant_lock);
    __koral_reentrant_lock_acquire(&g_reentrant_lock);
    __koral_reentrant_lock_release(&g_reentrant_lock);
    __koral_reentrant_lock_release(&g_reentrant_lock);

    // Hand-off: a fresh thread must be able to acquire after every holder
    // released.
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = (void*)acquire_probe;
    closure.env = NULL;
    closure.drop = NULL;
    atomic_store(&g_acquire_ok, 0);
    if (__koral_spawn_parallel(&handle, &tid, closure, 0) != 0) {
        fprintf(stderr, "spawn failed\n");
        return 1;
    }
    __koral_thread_join(handle);
    if (atomic_load(&g_acquire_ok) != 1) {
        fprintf(stderr, "hand-off probe failed\n");
        return 1;
    }

    atomic_store(&g_acquire_ok, 0);
    closure.fn = (void*)reentrant_acquire_probe;
    if (__koral_spawn_parallel(&handle, &tid, closure, 0) != 0) {
        fprintf(stderr, "reentrant hand-off spawn failed\n");
        return 1;
    }
    __koral_thread_join(handle);
    if (atomic_load(&g_acquire_ok) != 1) {
        fprintf(stderr, "reentrant hand-off probe failed\n");
        return 1;
    }

    printf("object lock protocol OK\n");
    return 0;
}
