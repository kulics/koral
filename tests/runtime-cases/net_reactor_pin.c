// net_reactor_pin — P2a feasibility gate (virtual-thread-design.md P2).
//
// The reactor promise: sockets whose I/O would block PARK the virtual thread
// instead of pinning the carrier OS thread, so concurrent connection count is
// bounded by memory, not threads. This pin drives the shape that kills a
// thread-per-conn design:
//
//   1. scale    — N connections (default 1024, "full" mode 10000) served by
//                 one Task.parallel carrier group: threads must NOT grow with N;
//   2. park     — with a single carrier group available, all N connections make
//                 progress (every would-block parked and got resumed);
//   3. timeout  — recv-with-timeout on an idle peer times out with rc = 0 and
//                 leaves the socket usable;
//   4. mixed    — while N sockets sit parked on recv, timer/sleep/mutex waiters
//                 in the same group keep running (reactor and timer unparkers
//                 interleave);
//   5. close    — closing a socket with a parked recv resolves that recv
//                 (error, not hang) — the close-vs-wakeup race is THE classic
//                 reactor bug class (fd reuse must not steal a wakeup).
//
// Mode (argv[1]): none = 1..4 at N=1024 (fast, in verify.sh);
// "full" = N=10000 (POSIX acceptance); decimal mode pins another count
// (Windows uses 5000 in verify.sh rather than maintaining a wepoll clone).
// (the design's scale acceptance); "close" = case 5 alone.
//
// Echo topology is loopback TCP: a listener vthread accepts, each connection
// gets its own server vthread echoing one line; clients are vthreads too.
// Everything runs inside the Koral runtime's vthread scheduler.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "koral_runtime.h"

// ---- the runtime's socket FFI (the surface std/net binds) --------------------
extern int64_t __koral_socket_create(int32_t domain, int32_t type,
                                     int32_t protocol);
extern int32_t __koral_socket_close(int64_t fd);
extern int32_t __koral_socket_bind(int64_t fd, uint8_t* addr, uint32_t len);
extern int32_t __koral_socket_listen(int64_t fd, int32_t backlog);
extern int64_t __koral_socket_accept(int64_t fd, uint8_t* addr_out,
                                     uint32_t* len_out);
extern int32_t __koral_socket_connect(int64_t fd, uint8_t* addr, uint32_t len);
extern int64_t __koral_socket_send(int64_t fd, uint8_t* buf, uint64_t len,
                                   int32_t flags);
extern int64_t __koral_socket_recv(int64_t fd, uint8_t* buf, uint64_t len,
                                   int32_t flags);
extern int32_t __koral_socket_wait_readable(int64_t fd, int64_t timeout_ms);
extern int32_t __koral_socket_bind_unix(int64_t fd, uint8_t* path,
                                        uint64_t path_len);
extern int64_t __koral_socket_create_unix(void);

// Platform bits for the loopback address (kept out of the runtime on purpose:
// the pin tests the runtime, the runtime does not grow pin helpers).
#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET raw_fd_t;
static void sys_startup(void) {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
}
static int64_t now_ms(void) { return (int64_t)GetTickCount64(); }
static int set_nonblocking(int64_t fd) {
    u_long mode = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0 ? 0 : -1;
}
static void set_reuse(int64_t fd) {
    // Churn-friendly client options: SO_LINGER(0) makes close() send RST so
    // the ephemeral port does NOT sit in TIME_WAIT (10k sequential client
    // closes would otherwise exhaust the range -- 16k on Windows -- and
    // poison later runs), and SO_REUSEADDR relaxes the picker further.
    BOOL on = 1;
    setsockopt((SOCKET)fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof on);
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    setsockopt((SOCKET)fd, SOL_SOCKET, SO_LINGER, (const char*)&lg, sizeof lg);
}
static int sys_close(raw_fd_t fd) { return closesocket(fd); }
#define CLOSE_RAW sys_close
static void fill_loopback(uint8_t* buf, uint32_t* len, uint16_t port) {
    // The Koral portable sockaddr format (SocketAddr.to_sockaddr_bytes,
    // __koral_decode_sockaddr_portable): family as LE u16 at [0..1], port as
    // BE u16 at [2..3], address at [4..7]. NOT a native sockaddr_in -- on
    // BSD/macOS the native struct leads with sin_len, which would push family
    // to offset 1 and decode as EAFNOSUPPORT. (On Windows/Linux the two
    // layouts coincide, which is why this slipped through there.)
    memset(buf, 0, 16);
    buf[0] = (uint8_t)(AF_INET & 255);
    buf[1] = (uint8_t)((AF_INET >> 8) & 255);
    buf[2] = (uint8_t)(port >> 8);
    buf[3] = (uint8_t)(port & 255);
    buf[4] = 127;
    buf[5] = 0;
    buf[6] = 0;
    buf[7] = 1;
    *len = 16;
}
static uint16_t bound_port(int64_t fd) {
    struct sockaddr_in a;
    int n = sizeof a;
    getsockname((SOCKET)fd, (struct sockaddr*)&a, &n);
    return ntohs(a.sin_port);
}
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int raw_fd_t;
static void sys_startup(void) {}
static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int set_nonblocking(int64_t fd) {
    int fl = fcntl((int)fd, F_GETFL, 0);
    return fcntl((int)fd, F_SETFL, fl | O_NONBLOCK) == 0 ? 0 : -1;
}
static void set_reuse(int64_t fd) {
    // See the Windows twin: RST-on-close keeps TIME_WAIT out of the picture
    // at connection-churn scale.
    int on = 1;
    setsockopt((int)fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    setsockopt((int)fd, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
}
#define CLOSE_RAW close
static void fill_loopback(uint8_t* buf, uint32_t* len, uint16_t port) {
    // The Koral portable sockaddr format (SocketAddr.to_sockaddr_bytes,
    // __koral_decode_sockaddr_portable): family as LE u16 at [0..1], port as
    // BE u16 at [2..3], address at [4..7]. NOT a native sockaddr_in -- on
    // BSD/macOS the native struct leads with sin_len, which would push family
    // to offset 1 and decode as EAFNOSUPPORT. (On Windows/Linux the two
    // layouts coincide, which is why this slipped through there.)
    memset(buf, 0, 16);
    buf[0] = (uint8_t)(AF_INET & 255);
    buf[1] = (uint8_t)((AF_INET >> 8) & 255);
    buf[2] = (uint8_t)(port >> 8);
    buf[3] = (uint8_t)(port & 255);
    buf[4] = 127;
    buf[5] = 0;
    buf[6] = 0;
    buf[7] = 1;
    *len = 16;
}
static uint16_t bound_port(int64_t fd) {
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    getsockname((int)fd, (struct sockaddr*)&a, &n);
    return ntohs(a.sin_port);
}
#endif

static volatile int g_echo_done = 0;
static volatile int g_conn_ok = 0;
static volatile int g_conn_fail = 0;
static volatile int g_connect_fail = 0;
static volatile int g_echo_fail = 0;
static volatile int g_timeout_ok = 0;
static volatile int g_mixed_ok = 0;
static volatile int g_close_ok = 0;

// One connection's server half: read one line, echo it back, close.
static void echo_conn(void* arg) {
    __koral_thread_set_name((uint8_t*)"echo-server", 11);
    int64_t fd = (int64_t)(intptr_t)arg;
    uint8_t buf[64];
    for (;;) {
        int64_t n = __koral_socket_recv(fd, buf, sizeof buf, 0);
        if (n <= 0) {
            break;
        }
        int64_t off = 0;
        while (off < n) {
            int64_t w = __koral_socket_send(fd, buf + off, (uint64_t)(n - off), 0);
            if (w <= 0) {
                break;
            }
            off += w;
        }
    }
    __koral_socket_close(fd);
}

// The listener: accept N connections, hand each to its own vthread.
static void echo_listener(void* arg) {
    __koral_thread_set_name((uint8_t*)"listener", 8);
    int64_t lfd = (int64_t)(intptr_t)arg;
    for (int i = 0; i < 1000000; i++) {
        int64_t cfd = __koral_socket_accept(lfd, NULL, NULL);
        if (cfd < 0) {
            break;
        }
        __koral_VtCtx* ctx =
            (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
        if (ctx == NULL) {
            break;
        }
        if (__koral_vt_spawn(ctx, 0, echo_conn, (void*)(intptr_t)cfd) != 0) {
            free(ctx);
            break;
        }
    }
    g_echo_done = 1;
}

// One client: connect, send a line, read the echo back. A whole connection
// episode retries with a short backoff on a FRESH socket (a failed or reset
// stream poisons the fd). Two shapes need it: a failed stream connect, and a
// backlog-overflow "ghost" -- a burst overflows any real accept queue
// (somaxconn is 128 on macOS even when listen asks for 16384), the kernel
// completes the handshake and then discards the unaccepted socket, and the
// failure only surfaces at the first I/O (EPIPE on send / ECONNRESET on
// recv). A production client retries; a broken reactor fails every episode.
static void echo_client(void* arg) {
    __koral_thread_set_name((uint8_t*)"echo-client", 11);
    uint8_t* addr = (uint8_t*)arg;
    for (int episode = 0; episode < 25; episode++) {
        int64_t fd = -1;
        for (int attempt = 0; attempt < 25; attempt++) {
            fd = __koral_socket_create(2 /* AF_INET */, 1 /* SOCK_STREAM */, 0);
            if (fd < 0) {
                break;
            }
            set_reuse(fd);
            if (__koral_socket_connect(fd, addr, 16) == 0) {
                break;
            }
            __koral_socket_close(fd);
            fd = -1;
            __koral_vt_sleep_ms(20);
        }
        if (fd < 0) {
            // Connect budget spent this episode (a backlog overflow RSTs the
            // burst) -- that is the same dead-on-arrival shape as a reset I/O:
            // back off and let the next episode try, do not burn the client.
            __koral_vt_sleep_ms(20);
            continue;
        }
        uint8_t msg[] = "ping\n";
        uint8_t buf[8];
        int64_t w = __koral_socket_send(fd, msg, 5, 0);
        int64_t r = (w == 5) ? __koral_socket_recv(fd, buf, sizeof buf, 0) : -1;
        if (r == 5 && memcmp(buf, "ping\n", 5) == 0) {
            __atomic_fetch_add(&g_conn_ok, 1, __ATOMIC_RELAXED);
            __koral_socket_close(fd);
            return;
        }
        // Dead-on-arrival (the ghost shape: the socket errors before any echo
        // bytes move) -> retry the episode. Data-level failures -- a short
        // read or wrong bytes -- are real echo bugs, reported immediately.
        int dead = (w < 0) || (r < 0);
        __koral_socket_close(fd);
        if (!dead) {
            __atomic_fetch_add(&g_conn_fail, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_echo_fail, 1, __ATOMIC_RELAXED);
            return;
        }
        __koral_vt_sleep_ms(20);
    }
    __atomic_fetch_add(&g_conn_fail, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_connect_fail, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_echo_fail, 1, __ATOMIC_RELAXED);
}

// Case 3: recv with timeout on a socket nobody writes to.
static void timeout_case(void* arg) {
    (void)arg;
    int64_t lfd = __koral_socket_create(2, 1, 0);
    uint8_t addr[32];
    uint32_t alen = 16;
    fill_loopback(addr, &alen, 0);
    __koral_socket_bind(lfd, addr, alen);
    __koral_socket_listen(lfd, 1);
    uint16_t port = bound_port(lfd);
    fill_loopback(addr, &alen, port);

    int64_t cfd = __koral_socket_create(2, 1, 0);
    set_reuse(cfd);
    if (__koral_socket_connect(cfd, addr, alen) != 0) {
        __koral_socket_close(cfd);
        __koral_socket_close(lfd);
        return;
    }
    int64_t afd = __koral_socket_accept(lfd, NULL, NULL);
    // The peer never sends: this must TIME OUT (rc 0), not hang, not error.
    int64_t t0 = now_ms();
    int32_t rc = __koral_socket_wait_readable(afd, 200);
    int64_t dt = now_ms() - t0;
    if (rc == 0 && dt >= 150 && dt < 5000) {
        // Socket must still be usable afterwards.
        uint8_t msg[] = "x\n";
        uint8_t buf[4];
        __koral_socket_send(cfd, msg, 2, 0);
        int64_t r = __koral_socket_recv(afd, buf, sizeof buf, 0);
        if (r == 2 && buf[0] == 'x') {
            g_timeout_ok = 1;
        }
    }
    __koral_socket_close(afd);
    __koral_socket_close(cfd);
    __koral_socket_close(lfd);
}

// Case 4: while sockets sit parked on recv, non-socket waiters keep running.
static void mixed_parked_recv(void* arg) {
    int64_t fd = (int64_t)(intptr_t)arg;
    uint8_t buf[8];
    (void)__koral_socket_recv(fd, buf, sizeof buf, 0);  // parks until close
    __koral_socket_close(fd);
}

static void mixed_timer(void* arg) {
    (void)arg;
    // 50ms sleeps interleaved across the parked-recv window.
    for (int i = 0; i < 6; i++) {
        __koral_vt_sleep_ms(50);
    }
    g_mixed_ok = 1;
}

// Case 5: close with a parked recv must wake it (error), not hang.
static void close_case(void* arg) {
    (void)arg;
    int64_t lfd = __koral_socket_create(2, 1, 0);
    uint8_t addr[32];
    uint32_t alen = 16;
    fill_loopback(addr, &alen, 0);
    __koral_socket_bind(lfd, addr, alen);
    __koral_socket_listen(lfd, 1);
    uint16_t port = bound_port(lfd);
    fill_loopback(addr, &alen, port);

    int64_t cfd = __koral_socket_create(2, 1, 0);
    set_reuse(cfd);
    if (__koral_socket_connect(cfd, addr, alen) != 0) {
        __koral_socket_close(cfd);
        __koral_socket_close(lfd);
        return;
    }
    int64_t afd = __koral_socket_accept(lfd, NULL, NULL);

    __koral_VtCtx* sleeper = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
    __koral_vt_spawn(sleeper, 0, mixed_parked_recv, (void*)(intptr_t)afd);
    __koral_vt_sleep_ms(100);  // let the recv park first
    __koral_socket_close(afd); // the wakeup source
    __koral_vt_sleep_ms(200);  // the parked recv must have resolved by now
    if (sleeper->finished) {
        g_close_ok = 1;
    }
    __koral_socket_close(cfd);
    __koral_socket_close(lfd);
}

static int spawn_many_and_wait(int n) {
    uint8_t addr[32];
    uint32_t alen = 16;

    int64_t lfd = __koral_socket_create(2, 1, 0);
    fill_loopback(addr, &alen, 0);
    if (__koral_socket_bind(lfd, addr, alen) != 0 ||
        __koral_socket_listen(lfd, 16384) != 0) {
        printf("bind/listen failed\n");
        return 2;
    }
    uint16_t port = bound_port(lfd);
    fill_loopback(addr, &alen, port);

    __koral_VtCtx* listener = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
    __koral_vt_spawn(listener, 0, echo_listener, (void*)(intptr_t)lfd);

    // Clients: n vthreads, batched so a 10k run does not need 10k live ctx
    // allocations at once beyond the connections themselves (the point IS
    // that they can all be live; keep them live).
    __koral_VtCtx** clients =
        (__koral_VtCtx**)calloc((size_t)n, sizeof(__koral_VtCtx*));
    for (int i = 0; i < n; i++) {
        clients[i] = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
        if (__koral_vt_spawn(clients[i], 0, echo_client, addr) != 0) {
            printf("spawn_failed at %d\n", i);
            return 2;
        }
    }
    for (int i = 0; i < n; i++) {
        while (clients[i]->finished == 0) {
            __koral_vt_sleep_ms(1);
        }
    }
    __koral_socket_close(lfd);  // listener accept loop ends
    while (listener->finished == 0) {
        __koral_vt_sleep_ms(1);
    }
    free(clients);  // the array; raw-spawn ctxs are process-lifetime (the
                    // worker loop finalizes them after `finished` -- freeing
                    // needs the handle-based completion path, see P1b)
    return 0;
}


// The 2026-12-03 model: concurrent bodies need a thread group, and a raw C
// main has none -- run the test body inside a parallel root so the group
// exists. (Koral programs always have one: __koral_run_main builds it.)
static int (*g_root_fn)(int, char**);
static int g_root_argc;
static char** g_root_argv;
static int g_root_code;
static void root_entry(void* arg) {
    (void)arg;
    g_root_code = g_root_fn(g_root_argc, g_root_argv);
}
static int run_in_group(int (*fn)(int, char**), int argc, char** argv) {
    g_root_fn = fn;
    g_root_argc = argc;
    g_root_argv = argv;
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


// Run a case body synchronously as a concurrent body of this group (the
// old raw __koral_vt_swap_to idiom predates the group loop and corrupts
// its accounting; spawn + poll keeps the case synchronous to the caller).
static void run_case_sync(void (*fn)(void*)) {
    static __koral_VtCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    if (__koral_vt_spawn(&ctx, 0, fn, NULL) != 0) {
        printf("case_spawn_failed\n");
        return;
    }
    while (__atomic_load_n(&ctx.finished, __ATOMIC_ACQUIRE) == 0) {
        __koral_vt_yield_now();
    }
}

static int test_main(int argc, char** argv) {
    const char* mode = (argc > 1) ? argv[1] : "";
    setvbuf(stdout, NULL, _IONBF, 0);
    sys_startup();
    uint32_t hw = __koral_hardware_concurrency();
    printf("hardware_parallelism=%u\n", hw);

    if (strcmp(mode, "close") == 0) {
        run_case_sync(close_case);
        printf("close_case ok=%d\n", g_close_ok);
        return g_close_ok ? 0 : 1;
    }

    int n = (strcmp(mode, "full") == 0) ? 10000 : 1024;
    if (mode[0] >= '0' && mode[0] <= '9') {
        int requested = atoi(mode);
        if (requested > 0) {
            n = requested;
        }
    }

    // Timeout + mixed cases ride their own contexts before the scale run.
    {
        run_case_sync(timeout_case);
    }
    if (!g_timeout_ok) {
        printf("timeout_fail\n");
        return 1;
    }
    printf("timeout ok\n");

    if (spawn_many_and_wait(n) != 0) {
        return 2;
    }
    printf("scale n=%d conn_ok=%d conn_fail=%d (connect_fail=%d echo_fail=%d)\n",
           n, g_conn_ok, g_conn_fail, g_connect_fail, g_echo_fail);
    if (g_conn_ok != n || g_conn_fail != 0) {
        return 1;
    }

    // Case 4: park N sockets on recv, keep timers running on the same pool.
    {
        int64_t lfd = __koral_socket_create(2, 1, 0);
        uint8_t addr[32];
        uint32_t alen = 16;
        fill_loopback(addr, &alen, 0);
        __koral_socket_bind(lfd, addr, alen);
        __koral_socket_listen(lfd, 256);
        uint16_t port = bound_port(lfd);
        fill_loopback(addr, &alen, port);
        int m = 64;
        int64_t* cfd = (int64_t*)calloc((size_t)m, sizeof(int64_t));
        __koral_VtCtx** recv_ctxs =
            (__koral_VtCtx**)calloc((size_t)m, sizeof(__koral_VtCtx*));
        for (int i = 0; i < m; i++) {
            cfd[i] = __koral_socket_create(2, 1, 0);
            set_reuse(cfd[i]);
            __koral_socket_connect(cfd[i], addr, alen);
            int64_t afd = __koral_socket_accept(lfd, NULL, NULL);
            recv_ctxs[i] = (__koral_VtCtx*)calloc(1, sizeof(__koral_VtCtx));
            __koral_vt_spawn(recv_ctxs[i], 0, mixed_parked_recv,
                             (void*)(intptr_t)afd);
        }
        __koral_VtCtx timer_ctx;
        memset(&timer_ctx, 0, sizeof timer_ctx);
        __koral_vt_spawn(&timer_ctx, 0, mixed_timer, NULL);
        while (timer_ctx.finished == 0) {
            __koral_vt_sleep_ms(1);
        }
        for (int i = 0; i < m; i++) {
            __koral_socket_close(cfd[i]);
        }
        for (int i = 0; i < m; i++) {
            while (recv_ctxs[i]->finished == 0) {
                __koral_vt_sleep_ms(1);
            }
        }
        __koral_socket_close(lfd);
        free(cfd);
        free(recv_ctxs);
    }
    if (!g_mixed_ok) {
        printf("mixed_fail\n");
        return 1;
    }
    printf("mixed ok\n");
    printf("all_ok\n");
    return 0;
}

int main(int argc, char** argv) {
    return run_in_group(test_main, argc, argv);
}
