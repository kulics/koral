#ifndef KORAL_RUNTIME_INTERNAL_H
#define KORAL_RUNTIME_INTERNAL_H

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include <ctype.h>
#include <signal.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <direct.h>
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <sys/stat.h>
#include <wchar.h>
#else
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <pthread.h>
#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/syscall.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
#include <sys/event.h>
#endif
extern char** environ;
#endif

#include "../koral_runtime.h"

typedef struct CFile CFile;
typedef struct __koral_Group __koral_Group;

typedef struct {
#if defined(_WIN32) || defined(_WIN64)
    SRWLOCK srw;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
#endif
} KoralWaitPair;

#if defined(_WIN32) || defined(_WIN64)
#define KORAL_WP_STATIC_INIT { SRWLOCK_INIT, CONDITION_VARIABLE_INIT }
#else
#define KORAL_WP_STATIC_INIT \
    { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER }
#endif

typedef struct KoralStackBucket KoralStackBucket;
typedef struct KoralStackSlab KoralStackSlab;

#define KORAL_STACK_SLAB_SLOTS 4

typedef struct KoralStackSlot {
    struct KoralStackSlot* free_next;
    KoralStackBucket* bucket;
    KoralStackSlab* slab;
    uint8_t* base;
    uint64_t size;
    uint32_t initialized;
    void* stack_limit;
} KoralStackSlot;

typedef struct KoralStackSlab {
    KoralStackSlab* next;
    void* base;
    uint64_t map_size;
    KoralStackSlot* slots;
} KoralStackSlab;

typedef struct KoralStackBucket {
    KoralStackBucket* next;
    __koral_Group* group;
    uint64_t slot_size;
    KoralStackSlot* free_head;
    KoralStackSlab* slabs;
} KoralStackBucket;

typedef struct __koral_Group {
    __koral_VtCtx* rq_head;
    __koral_VtCtx* rq_tail;
    uint32_t rq_count;
    __koral_VtCtx* ioq_head;
    __koral_VtCtx* ioq_tail;
    uint32_t ioq_count;
    uint32_t io_run_streak;
    KoralStackBucket* stack_buckets;
    int32_t live;
    KoralWaitPair sync;
    void* poller;
    uint32_t poller_failed;
    uint64_t id;
    __koral_VtCtx* bodies_head;
    __koral_VtCtx* current;
    uint64_t last_dispatch_ms;
    uint32_t stall_reported;
    struct __koral_Group* reg_next;
} __koral_Group;

typedef struct __koral_Waiter {
    struct __koral_Waiter* next;
    struct __koral_Waiter* context_next;
    __koral_VtCtx* vt;
    uint32_t outcome;
    uint32_t cancellable;
    uint32_t refs;
    uint64_t enqueued_ms;
    uint64_t cancellation_deadline_ms;
    void* cancellation_state;
} __koral_Waiter;

KORAL_NORETURN void __koral_panic_print(const char* msg, const char* loc);
KORAL_NORETURN void __koral_abort_quiet(void);
void __koral_stdio_write(CFile* file, const uint8_t* data, uint64_t len);
int32_t __koral_random_fill(uint8_t* buffer, int32_t length);

void __koral_clear_error_snapshots(void);
void __koral_errno_record_error(int32_t code);
void __koral_record_error_text(const char* msg);
void __koral_system_error_record_resolver(int32_t code, const char* detail);
#if defined(_WIN32) || defined(_WIN64)
void __koral_win_record_error(DWORD code);
void __koral_winsock_record_error(DWORD code);
wchar_t* __koral_utf8_to_wide(const char* text);
char* __koral_wide_to_utf8(const wchar_t* text);
wchar_t* __koral_win_wcsdup(const wchar_t* text);
int32_t __koral_errno_snapshot_code(void);
DWORD __koral_win32_snapshot_code(void);
#endif

uint64_t __koral_now_ms(void);
int64_t __koral_io_pipe_read_timed(
    int32_t fd, uint8_t* buf, uint64_t count, int64_t timeout_ms);
int64_t __koral_io_pipe_read(int32_t fd, uint8_t* buf, uint64_t count);
int64_t __koral_io_pipe_write(int32_t fd, const uint8_t* buf, uint64_t count);
int32_t __koral_io_pipe_close(int32_t fd);
int32_t __koral_process_wait(uint32_t pid, int64_t timeout_ms);
int32_t __koral_process_release_poll_source(uint32_t pid);

void __koral_wp_init(KoralWaitPair* pair);
void __koral_wp_lock(KoralWaitPair* pair);
void __koral_wp_unlock(KoralWaitPair* pair);
__koral_Waiter* __koral_waiter_new(__koral_VtCtx* vt, int timed);
void __koral_waiter_unref(__koral_Waiter* waiter);
void __koral_timer_push_locked(__koral_Waiter* waiter, uint64_t deadline_ms);
void __koral_timer_push(__koral_Waiter* waiter, uint64_t deadline_ms);
int32_t __koral_waiter_claim_locked(__koral_Waiter* waiter, uint32_t outcome);
void __koral_waiter_wait_claimed(__koral_Waiter* waiter);
void __koral_vt_unpark_io(__koral_VtCtx* vt);

void __koral_group_poller_kick(__koral_Group* group);
void __koral_group_poller_wait(__koral_Group* group);
void __koral_group_poller_poll(__koral_Group* group);
void __koral_group_poller_destroy(__koral_Group* group);

#if defined(_WIN32) || defined(_WIN64)
HANDLE __koral_process_handle_duplicate(DWORD pid);
int __koral_win_wait_handle(HANDLE handle, int64_t timeout_ms);
#endif

#endif
