// Per-group poller regression pin.
// Covers socket migration, overlapped pipes, process exits, and (on Linux)
// eventfd/inotify/pidfd through the same registration path.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "koral_runtime.h"

typedef struct {
    uint32_t pid;
    int32_t stdin_fd;
    int32_t stdout_fd;
    int32_t stderr_fd;
} KoralProcess;

extern int32_t __koral_spawn(
    const uint8_t* program, const uint8_t** argv, int32_t argc,
    const uint8_t** envp, int32_t envc, const uint8_t* cwd,
    int32_t stdin_mode, int32_t stdout_mode, int32_t stderr_mode,
    int32_t stdin_fd_in, int32_t stdout_fd_in, int32_t stderr_fd_in,
    KoralProcess* out);
extern int32_t __koral_waitpid_wnowait(uint32_t pid);
extern int32_t __koral_waitpid_full(
    uint32_t pid, int32_t* exit_code, int32_t* signal_num,
    uint64_t* maxrss);
extern int64_t __koral_pipe_read(int32_t fd, uint8_t* buf, uint64_t count);
extern int32_t __koral_pipe_close(int32_t fd);
extern int32_t __koral_read_all_pipes(
    int32_t stdout_fd, int32_t stderr_fd, int64_t timeout_ms,
    uint8_t** stdout_data, uint64_t* stdout_len,
    uint8_t** stderr_data, uint64_t* stderr_len,
    int32_t* timed_out);
extern int32_t __koral_spawn_parallel(
    uint8_t** out_handle, uint64_t* out_tid,
    struct __koral_Closure closure, uint64_t stack_size);
extern int32_t __koral_thread_join(uint8_t* handle);
extern int64_t __koral_socket_create(
    int32_t domain, int32_t type, int32_t protocol);
extern int32_t __koral_socket_bind(
    int64_t fd, uint8_t* addr, uint32_t len);
extern int32_t __koral_socket_listen(int64_t fd, int32_t backlog);
extern int64_t __koral_socket_accept(
    int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out);
extern int32_t __koral_socket_connect(
    int64_t fd, uint8_t* addr, uint32_t len);
extern int64_t __koral_socket_send(
    int64_t fd, uint8_t* buf, uint64_t len, int32_t flags);
extern int32_t __koral_socket_wait_readable(
    int64_t fd, int64_t timeout_ms);
extern int32_t __koral_socket_close(int64_t fd);

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")
static void platform_start(void) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
}
static void child_sleep_ms(uint32_t ms) { Sleep(ms); }
static void raw_sleep_ms(uint32_t ms) { Sleep(ms); }
static uint16_t bound_port(int64_t fd) {
    struct sockaddr_in addr;
    int length = (int)sizeof(addr);
    getsockname((SOCKET)fd, (struct sockaddr*)&addr, &length);
    return ntohs(addr.sin_port);
}
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static void platform_start(void) {}
static void child_sleep_ms(uint32_t ms) {
    struct timespec duration;
    duration.tv_sec = ms / 1000;
    duration.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&duration, NULL);
}
static void raw_sleep_ms(uint32_t ms) { child_sleep_ms(ms); }
static uint16_t bound_port(int64_t fd) {
    struct sockaddr_in addr;
    socklen_t length = (socklen_t)sizeof(addr);
    getsockname((int)fd, (struct sockaddr*)&addr, &length);
    return ntohs(addr.sin_port);
}
#endif

static volatile int g_failures = 0;
static const char* g_program;

static void mark_failure(const char* reason) {
    printf("%s\n", reason);
    __atomic_fetch_add(&g_failures, 1, __ATOMIC_RELAXED);
}

static void fill_loopback(uint8_t* buffer, uint32_t* length, uint16_t port) {
    memset(buffer, 0, 16);
    buffer[0] = 2;
    buffer[2] = (uint8_t)(port >> 8);
    buffer[3] = (uint8_t)port;
    buffer[4] = 127;
    buffer[5] = 0;
    buffer[6] = 0;
    buffer[7] = 1;
    *length = 16;
}

static int spawn_helper(const char* mode, int capture_stdout,
                        KoralProcess* process) {
    const uint8_t* args[2] = {
        (const uint8_t*)g_program,
        (const uint8_t*)mode,
    };
    return __koral_spawn(
        (const uint8_t*)g_program, args, 2, NULL, -1, NULL,
        0, capture_stdout ? 1 : 0, 0, -1, -1, -1, process);
}

static void pipe_ticker(void* arg) {
    volatile int* progressed = (volatile int*)arg;
    __koral_vt_sleep_ms(30);
    __atomic_store_n(progressed, 1, __ATOMIC_RELEASE);
}

static void process_pipe_case(void) {
    KoralProcess child;
    memset(&child, 0, sizeof(child));
    if (spawn_helper("pipe-child", 1, &child) != 0) {
        mark_failure("pipe_spawn_fail");
        return;
    }
    volatile int progressed = 0;
    __koral_VtCtx ticker;
    memset(&ticker, 0, sizeof(ticker));
    if (__koral_vt_spawn(&ticker, 0, pipe_ticker, (void*)&progressed) != 0) {
        mark_failure("pipe_ticker_spawn_fail");
        return;
    }

    uint8_t* output = NULL;
    uint64_t output_len = 0;
    uint8_t* error = NULL;
    uint64_t error_len = 0;
    int32_t timed_out = 0;
    if (__koral_read_all_pipes(
            child.stdout_fd, -1, -1, &output, &output_len,
            &error, &error_len, &timed_out) != 0) {
        mark_failure("pipe_read_fail");
    }
    if (output_len != 10 || memcmp(output, "pipe-ready", 10) != 0) {
        mark_failure("pipe_bytes_fail");
    }
    while (!__atomic_load_n(&ticker.finished, __ATOMIC_ACQUIRE)) {
        __koral_vt_yield_now();
    }
    if (!__atomic_load_n(&progressed, __ATOMIC_ACQUIRE)) {
        mark_failure("pipe_park_blocked_group");
    }
    int32_t exit_code = -1;
    int32_t signal_num = 0;
    uint64_t maxrss = 0;
    if (__koral_waitpid_wnowait(child.pid) != 0 ||
        __koral_waitpid_full(
            child.pid, &exit_code, &signal_num, &maxrss) != 0 ||
        exit_code != 0 || signal_num != 0) {
        mark_failure("pipe_child_wait_fail");
    }
    free(output);
    free(error);
    __koral_pipe_close(child.stdout_fd);

    KoralProcess waiting_child;
    memset(&waiting_child, 0, sizeof(waiting_child));
    if (spawn_helper("wait-child", 0, &waiting_child) != 0) {
        mark_failure("wait_spawn_fail");
        return;
    }
    volatile int wait_progressed = 0;
    __koral_VtCtx wait_ticker;
    memset(&wait_ticker, 0, sizeof(wait_ticker));
    if (__koral_vt_spawn(
            &wait_ticker, 0, pipe_ticker, (void*)&wait_progressed) != 0) {
        mark_failure("wait_ticker_spawn_fail");
        return;
    }
    if (__koral_waitpid_wnowait(waiting_child.pid) != 0) {
        mark_failure("process_wait_fail");
    }
    if (__koral_waitpid_full(
            waiting_child.pid, &exit_code, &signal_num, &maxrss) != 0 ||
        exit_code != 0 || signal_num != 0) {
        mark_failure("process_reap_fail");
    }
    if (!__atomic_load_n(&wait_progressed, __ATOMIC_ACQUIRE)) {
        mark_failure("process_wait_blocked_group");
    }
}

#if defined(__linux__)
typedef struct {
    int64_t fd;
    int ok;
    uint64_t value;
} EventfdProbe;

static void eventfd_reader(void* arg) {
    EventfdProbe* probe = (EventfdProbe*)arg;
    probe->ok =
        __koral_eventfd_read(probe->fd, &probe->value) == 8 &&
        probe->value == 17;
}

static void eventfd_writer(void* arg) {
    EventfdProbe* probe = (EventfdProbe*)arg;
    __koral_vt_sleep_ms(40);
    if (__koral_eventfd_write(probe->fd, 17) != 8) {
        probe->ok = 0;
    }
}

typedef struct {
    int64_t fd;
    char path[256];
    int ok;
} InotifyProbe;

static void inotify_reader(void* arg) {
    InotifyProbe* probe = (InotifyProbe*)arg;
    uint8_t buffer[512];
    probe->ok = __koral_inotify_read(
        probe->fd, buffer, sizeof(buffer)) > 0;
}

static void inotify_writer(void* arg) {
    InotifyProbe* probe = (InotifyProbe*)arg;
    __koral_vt_sleep_ms(40);
    int fd = open(probe->path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        close(fd);
    } else {
        probe->ok = 0;
    }
}

static void linux_sources_case(void) {
    EventfdProbe event_probe;
    memset(&event_probe, 0, sizeof(event_probe));
    event_probe.fd = __koral_eventfd_create(0, 0);
    if (event_probe.fd < 0) {
        mark_failure("eventfd_create_fail");
        return;
    }
    __koral_VtCtx event_reader;
    __koral_VtCtx event_writer;
    memset(&event_reader, 0, sizeof(event_reader));
    memset(&event_writer, 0, sizeof(event_writer));
    __koral_vt_spawn(
        &event_reader, 0, eventfd_reader, &event_probe);
    __koral_vt_spawn(
        &event_writer, 0, eventfd_writer, &event_probe);
    while (!event_reader.finished || !event_writer.finished) {
        __koral_vt_yield_now();
    }
    if (!event_probe.ok) mark_failure("eventfd_wait_fail");
    __koral_eventfd_close(event_probe.fd);

    char directory[] = "/tmp/koral-poller-XXXXXX";
    if (mkdtemp(directory) == NULL) {
        mark_failure("inotify_mkdtemp_fail");
        return;
    }
    InotifyProbe notify;
    memset(&notify, 0, sizeof(notify));
    notify.fd = __koral_inotify_init(0);
    if (notify.fd < 0 ||
        __koral_inotify_add_watch(
            notify.fd, (const uint8_t*)directory, 0x00000100) < 0) {
        mark_failure("inotify_setup_fail");
        return;
    }
    snprintf(notify.path, sizeof(notify.path), "%s/event", directory);
    __koral_VtCtx notify_reader;
    __koral_VtCtx notify_writer;
    memset(&notify_reader, 0, sizeof(notify_reader));
    memset(&notify_writer, 0, sizeof(notify_writer));
    __koral_vt_spawn(
        &notify_reader, 0, inotify_reader, &notify);
    __koral_vt_spawn(
        &notify_writer, 0, inotify_writer, &notify);
    while (!notify_reader.finished || !notify_writer.finished) {
        __koral_vt_yield_now();
    }
    if (!notify.ok) mark_failure("inotify_wait_fail");
    __koral_inotify_close(notify.fd);
    unlink(notify.path);
    rmdir(directory);

    KoralProcess child;
    memset(&child, 0, sizeof(child));
    if (spawn_helper("wait-child", 0, &child) != 0) {
        mark_failure("pidfd_spawn_fail");
        return;
    }
    int64_t pidfd = __koral_pidfd_open(child.pid, 0);
    if (pidfd < 0) {
        mark_failure("pidfd_open_fail");
        return;
    }
    volatile int progressed = 0;
    __koral_VtCtx ticker;
    memset(&ticker, 0, sizeof(ticker));
    __koral_vt_spawn(&ticker, 0, pipe_ticker, (void*)&progressed);
    if (__koral_pidfd_wait(pidfd, 5000) != 1) {
        mark_failure("pidfd_wait_fail");
    }
    if (!__atomic_load_n(&progressed, __ATOMIC_ACQUIRE)) {
        mark_failure("pidfd_wait_blocked_group");
    }
    __koral_pidfd_close(pidfd);
    int32_t exit_code = -1;
    int32_t signal_num = 0;
    uint64_t maxrss = 0;
    if (__koral_waitpid_full(
            child.pid, &exit_code, &signal_num, &maxrss) != 0) {
        mark_failure("pidfd_reap_fail");
    }
}
#endif

static int64_t g_migration_fd = -1;
static int g_migration_ready = 0;
static int g_migration_timeout_ok = 0;
static int g_migration_timeout_done = 0;
static int g_migration_release_first = 0;

static void migration_timeout_group(void* arg) {
    (void)arg;
    g_migration_timeout_ok =
        __koral_socket_wait_readable(g_migration_fd, 20) == 0;
    __atomic_store_n(&g_migration_timeout_done, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(
            &g_migration_release_first, __ATOMIC_ACQUIRE)) {
        __koral_vt_yield_now();
    }
}

static void migration_ready_group(void* arg) {
    (void)arg;
    g_migration_ready =
        __koral_socket_wait_readable(g_migration_fd, 5000) == 1;
}

static void socket_migration_case(void) {
    int64_t listener = __koral_socket_create(2, 1, 0);
    uint8_t addr[16];
    uint32_t length = 0;
    fill_loopback(addr, &length, 0);
    if (listener < 0 ||
        __koral_socket_bind(listener, addr, length) != 0 ||
        __koral_socket_listen(listener, 4) != 0) {
        mark_failure("migration_listen_fail");
        return;
    }
    fill_loopback(addr, &length, bound_port(listener));
    int64_t peer = __koral_socket_create(2, 1, 0);
    if (peer < 0 || __koral_socket_connect(peer, addr, length) != 0) {
        mark_failure("migration_connect_fail");
        return;
    }
    g_migration_fd = __koral_socket_accept(listener, NULL, NULL);
    uint8_t* first_handle = NULL;
    uint64_t first_tid = 0;
    struct __koral_Closure first_closure;
    first_closure.fn = (void*)migration_timeout_group;
    first_closure.env = NULL;
    first_closure.drop = NULL;
    if (g_migration_fd < 0 ||
        __koral_spawn_parallel(
            &first_handle, &first_tid, first_closure, 0) != 0) {
        mark_failure("migration_first_group_fail");
        return;
    }
    for (int i = 0; i < 1000 &&
         !__atomic_load_n(&g_migration_timeout_done, __ATOMIC_ACQUIRE); i++) {
        raw_sleep_ms(1);
    }
    if (!g_migration_timeout_ok) {
        mark_failure("migration_first_group_fail");
        __atomic_store_n(
            &g_migration_release_first, 1, __ATOMIC_RELEASE);
        (void)__koral_thread_join(first_handle);
        return;
    }

    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = (void*)migration_ready_group;
    closure.env = NULL;
    closure.drop = NULL;
    if (__koral_spawn_parallel(&handle, &tid, closure, 0) != 0) {
        mark_failure("migration_second_spawn_fail");
        return;
    }
    raw_sleep_ms(60);
    uint8_t byte = 7;
    if (__koral_socket_send(
            peer, &byte, sizeof(byte), 0) != (int64_t)sizeof(byte)) {
        mark_failure("migration_send_fail");
    }
    if (__koral_thread_join(handle) != 0 || !g_migration_ready) {
        mark_failure("migration_second_group_fail");
    }
    __atomic_store_n(
        &g_migration_release_first, 1, __ATOMIC_RELEASE);
    if (__koral_thread_join(first_handle) != 0) {
        mark_failure("migration_first_group_release_fail");
    }
    __koral_socket_close(g_migration_fd);
    __koral_socket_close(peer);
    __koral_socket_close(listener);
}

static int64_t g_shared_listener = -1;
static int g_shared_accept_entered = 0;
static int g_shared_accept_release = 0;
static int64_t g_shared_accepted[2] = {-1, -1};

static void shared_accept_group(int index) {
    __atomic_fetch_add(&g_shared_accept_entered, 1, __ATOMIC_ACQ_REL);
    while (!__atomic_load_n(
            &g_shared_accept_release, __ATOMIC_ACQUIRE)) {
        __koral_vt_yield_now();
    }
    g_shared_accepted[index] =
        __koral_socket_accept(g_shared_listener, NULL, NULL);
}

static void shared_accept_group_zero(void) {
    shared_accept_group(0);
}

static void shared_accept_group_one(void) {
    shared_accept_group(1);
}

static void shared_listener_accept_case(void) {
    g_shared_listener = __koral_socket_create(2, 1, 0);
    uint8_t addr[16];
    uint32_t length = 0;
    fill_loopback(addr, &length, 0);
    if (g_shared_listener < 0 ||
        __koral_socket_bind(g_shared_listener, addr, length) != 0 ||
        __koral_socket_listen(g_shared_listener, 4) != 0) {
        mark_failure("shared_listener_setup_fail");
        return;
    }
    fill_loopback(addr, &length, bound_port(g_shared_listener));

    uint8_t* handles[2] = {NULL, NULL};
    uint64_t tids[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        struct __koral_Closure closure;
        closure.fn = (void*)(i == 0
            ? shared_accept_group_zero
            : shared_accept_group_one);
        closure.env = NULL;
        closure.drop = NULL;
        if (__koral_spawn_parallel(
                &handles[i], &tids[i], closure, 0) != 0) {
            mark_failure("shared_listener_spawn_fail");
            return;
        }
    }
    for (int i = 0; i < 1000 &&
         __atomic_load_n(
             &g_shared_accept_entered, __ATOMIC_ACQUIRE) != 2; i++) {
        raw_sleep_ms(1);
    }
    if (__atomic_load_n(
            &g_shared_accept_entered, __ATOMIC_ACQUIRE) != 2) {
        mark_failure("shared_listener_enter_fail");
    }
    __atomic_store_n(&g_shared_accept_release, 1, __ATOMIC_RELEASE);
    raw_sleep_ms(60);

    int64_t peers[2] = {-1, -1};
    for (int i = 0; i < 2; i++) {
        peers[i] = __koral_socket_create(2, 1, 0);
        if (peers[i] < 0 ||
            __koral_socket_connect(peers[i], addr, length) != 0) {
            mark_failure("shared_listener_connect_fail");
        }
    }
    for (int i = 0; i < 2; i++) {
        if (handles[i] != NULL && __koral_thread_join(handles[i]) != 0) {
            mark_failure("shared_listener_join_fail");
        }
        if (g_shared_accepted[i] < 0) {
            mark_failure("shared_listener_accept_fail");
        }
        if (g_shared_accepted[i] >= 0) {
            __koral_socket_close(g_shared_accepted[i]);
        }
        if (peers[i] >= 0) {
            __koral_socket_close(peers[i]);
        }
    }
    __koral_socket_close(g_shared_listener);
}

static void test_root(void* arg) {
    (void)arg;
    process_pipe_case();
#if defined(__linux__)
    linux_sources_case();
#endif
}

int main(int argc, char** argv) {
    if (argc > 1 && (strcmp(argv[1], "pipe-child") == 0 ||
                     strcmp(argv[1], "wait-child") == 0)) {
        if (strcmp(argv[1], "pipe-child") == 0) {
            fputs("pipe-ready", stdout);
            fflush(stdout);
        }
        child_sleep_ms(160);
        return 0;
    }
    platform_start();
    g_program = argv[0];

    socket_migration_case();
    shared_listener_accept_case();
    uint8_t* handle = NULL;
    uint64_t tid = 0;
    struct __koral_Closure closure;
    closure.fn = (void*)test_root;
    closure.env = NULL;
    closure.drop = NULL;
    if (__koral_spawn_parallel(
            &handle, &tid, closure, 0) != 0) {
        mark_failure("root_spawn_fail");
    } else if (__koral_thread_join(handle) != 0) {
        mark_failure("root_join_fail");
    }
    if (__atomic_load_n(&g_failures, __ATOMIC_ACQUIRE) == 0) {
        printf("all_ok\n");
        return 0;
    }
    printf("failures=%d\n", __atomic_load_n(&g_failures, __ATOMIC_ACQUIRE));
    return 1;
}
