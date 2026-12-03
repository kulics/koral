// Group model pin (2026-12-03 model guards, virtual-thread-design.md):
//   1. thread stability  -- a body's OS thread id is the SAME before and after
//      every park (bodies never migrate: the model's foundation).
//   2. group reclaim     -- a parallel thread outlives its entry body while
//      concurrent children live, and is reclaimed once the group drains.
//   3. TLS sibling share -- two concurrent bodies on one thread see one C TLS
//      slot (stable AND shared: a per-thread namespace, not per-body).
//   4. kind cost         -- parallel spawns a NEW OS thread (tid differs from
//      the spawner's); concurrent shares the spawner's thread (tid equal).
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "koral_runtime.h"

extern void* __koral_timer_context_create(void);
extern void __koral_timer_context_destroy(void* c);
extern int32_t __koral_timer_sleep(void* c, int64_t secs, int64_t nanos);
extern int32_t __koral_spawn_parallel(uint8_t** out_handle, uint64_t* out_tid,
                                      struct __koral_Closure closure,
                                      uint64_t stack_size);
extern int32_t __koral_spawn_concurrent(uint8_t** out_handle, uint64_t* out_tid,
                                        struct __koral_Closure closure,
                                        uint64_t stack_size);
extern int32_t __koral_thread_join(uint8_t* handle);

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <tlhelp32.h>
static uint64_t os_tid(void) { return (uint64_t)GetCurrentThreadId(); }
static int32_t thread_count(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return -1;
    THREADENTRY32 te;
    te.dwSize = sizeof(te);
    DWORD me = GetCurrentProcessId();
    int32_t n = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == me) n++;
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return n;
}
#else
#include <pthread.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach/mach.h>
static uint64_t os_tid(void) { return (uint64_t)pthread_self(); }
static int32_t thread_count(void) {
    thread_act_array_t list = NULL;
    mach_msg_type_number_t cnt = 0;
    if (task_threads(mach_task_self(), &list, &cnt) != KERN_SUCCESS) return -1;
    for (mach_msg_type_number_t i = 0; i < cnt; i++) {
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)list, cnt * sizeof(thread_t));
    return (int32_t)cnt;
}
#else
#include <dirent.h>
static uint64_t os_tid(void) { return (uint64_t)(uintptr_t)pthread_self(); }
static int32_t thread_count(void) {
    DIR* d = opendir("/proc/self/task");
    if (d == NULL) return -1;
    int32_t n = 0;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.') n++;
    }
    closedir(d);
    return n;
}
#endif
#endif

// One C TLS slot: the model's contract is "stable but sibling-shared".
static _Thread_local int32_t g_tls_slot = 0;

typedef struct {
    intptr_t refcount;  // closure env protocol: retain = ++*env
    int32_t flag;
    uint64_t os_tid;
    int32_t ok;
    uint8_t* child_handles[2];
} Probe;

static void nap_ms(int64_t ms) {
    void* timer = __koral_timer_context_create();
    (void)__koral_timer_sleep(timer, 0, ms * 1000 * 1000);
    __koral_timer_context_destroy(timer);
}

// ---- 1/4: thread stability ---------------------------------------------------
static void stability_body(void* arg) {
    Probe* p = (Probe*)arg;
    uint64_t before = os_tid();
    nap_ms(20);  // park
    uint64_t mid = os_tid();
    nap_ms(20);  // park again
    p->ok = (before == mid) && (before == os_tid());
    p->os_tid = before;
}

// ---- 2/4 + 3/4: children outlive the entry; TLS sibling sharing --------------
static void child_writer(void* arg) {
    Probe* p = (Probe*)arg;
    g_tls_slot = 42;
    __atomic_store_n(&p->flag, 1, __ATOMIC_RELEASE);
    nap_ms(150);  // stay alive past the entry body's return
}

static void child_reader(void* arg) {
    Probe* p = (Probe*)arg;
    while (__atomic_load_n(&p->flag, __ATOMIC_ACQUIRE) == 0) {
        __koral_vt_yield_now();
    }
    __koral_vt_yield_now();  // let the writer's stamp land
    if (g_tls_slot != 42) {
        p->ok = 0;  // same thread => same TLS slot (3/4)
    }
    if (os_tid() != p->os_tid) {
        p->ok = 0;  // concurrent children share the entry's thread (4/4)
    }
    nap_ms(150);  // stay alive past the entry body's return
}

static void entry_body(void* arg) {
    Probe* p = (Probe*)arg;
    p->os_tid = os_tid();
    struct __koral_Closure c;
    c.drop = NULL;
    c.fn = (void*)child_writer;
    c.env = (void*)p;
    uint64_t tid = 0;
    if (__koral_spawn_concurrent(&p->child_handles[0], &tid, c, 0) != 0) {
        p->ok = 0;
    }
    c.fn = (void*)child_reader;
    c.env = (void*)p;
    if (__koral_spawn_concurrent(&p->child_handles[1], &tid, c, 0) != 0) {
        p->ok = 0;
    }
    // No joins here: the children MUST outlive this entry body (2/4).
}

// ---- 4/4: kind cost ----------------------------------------------------------
static void tid_probe(void* arg) {
    Probe* p = (Probe*)arg;
    p->os_tid = os_tid();
}

int main(void) {
    int32_t failures = 0;

    // Warm up the service threads (the timer starts on first timed wait), then
    // measure the process's baseline thread count.
    {
        Probe w = {0};
        w.refcount = 1;
        uint8_t* hw = NULL;
        uint64_t tw = 0;
        struct __koral_Closure c;
        c.fn = (void*)stability_body;
        c.env = (void*)&w;
        c.drop = NULL;
        if (__koral_spawn_parallel(&hw, &tw, c, 0) != 0) {
            printf("spawn_failed\n");
            return 2;
        }
        (void)__koral_thread_join(hw);
    }
    // The warmup thread's reclaim trails its entry's join by a hair (the loop
    // drains, exits, then the pthread returns): sampling the baseline right
    // after the join can count a thread that is already dying and inflate
    // `base` by one -- which then swallows the outlive assertion. Wait for the
    // count to settle before trusting the baseline.
    {
        int32_t prev = thread_count();
        int32_t stable = 0;
        for (int32_t i = 0; i < 400 && stable < 4; i++) {
            int32_t cur = thread_count();
            stable = (cur == prev) ? stable + 1 : 0;
            prev = cur;
            nap_ms(5);
        }
    }
    int32_t base = thread_count();
    uint64_t main_tid = os_tid();

    // 1/4: stability -- parks never move a body to another thread.
    {
        Probe s = {0};
        s.refcount = 1;
        uint8_t* h = NULL;
        uint64_t t = 0;
        struct __koral_Closure c;
        c.fn = (void*)stability_body;
        c.env = (void*)&s;
        c.drop = NULL;
        if (__koral_spawn_parallel(&h, &t, c, 0) != 0) {
            printf("spawn_failed\n");
            return 2;
        }
        (void)__koral_thread_join(h);
        if (!s.ok) {
            printf("thread_stability_fail tid=%llu\n",
                   (unsigned long long)s.os_tid);
            failures++;
        }
    }

    // 4/4: kind cost -- parallel runs on a NEW thread (the concurrent
    // same-thread half is asserted inside child_reader, which runs in the
    // entry's group: a raw C main has no group to host concurrent bodies).
    {
        Probe a = {0};
        a.refcount = 1;
        uint8_t* h = NULL;
        uint64_t t = 0;
        struct __koral_Closure c;
        c.fn = (void*)tid_probe;
        c.env = (void*)&a;
        c.drop = NULL;
        if (__koral_spawn_parallel(&h, &t, c, 0) != 0) {
            printf("spawn_failed\n");
            return 2;
        }
        (void)__koral_thread_join(h);
        if (a.os_tid == 0 || a.os_tid == main_tid) {
            printf("kind_cost_fail parallel tid=%llu\n",
                   (unsigned long long)a.os_tid);
            failures++;
        }
    }

    // 2/4 + 3/4: the entry spawns two concurrent children and returns; the
    // children outlive it, share one TLS slot, and the thread is reclaimed
    // only after the whole group drains.
    {
        Probe e = {0};
        e.refcount = 1;
        e.ok = 1;
        uint8_t* h = NULL;
        uint64_t t = 0;
        struct __koral_Closure c;
        c.fn = (void*)entry_body;
        c.env = (void*)&e;
        c.drop = NULL;
        if (__koral_spawn_parallel(&h, &t, c, 0) != 0) {
            printf("spawn_failed\n");
            return 2;
        }
        (void)__koral_thread_join(h);  // entry done; children still sleeping
        int32_t during = thread_count();
        if (during <= base) {
            printf("group_outlive_fail count=%d base=%d\n", during, base);
            failures++;
        }
        (void)__koral_thread_join(e.child_handles[0]);
        (void)__koral_thread_join(e.child_handles[1]);
        // The group drains with the children; the thread exits with it.
        int32_t reclaimed = 0;
        for (int32_t i = 0; i < 400; i++) {
            if (thread_count() <= base) {
                reclaimed = 1;
                break;
            }
            nap_ms(5);
        }
        if (!reclaimed) {
            printf("group_reclaim_fail count=%d base=%d\n", thread_count(), base);
            failures++;
        }
        if (!e.ok) {
            printf("tls_sibling_share_fail\n");
            failures++;
        }
    }

    if (failures == 0) {
        printf("all_ok\n");
        return 0;
    }
    printf("failures=%d\n", failures);
    return 1;
}
