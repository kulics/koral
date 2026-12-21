#include "internal.h"

// ============================================================================
// Socket module: Cross-platform socket operations (__koral_socket_*)
// ============================================================================

#if defined(_WIN32) || defined(_WIN64)

// winsock2.h and ws2tcpip.h already included at top of file

// Koral portable sockaddr format:
// - IPv4: 16 bytes  [0..1]=family(le), [2..3]=port(be), [4..7]=addr, rest=0
// - IPv6: 28 bytes  [0..1]=family(le), [2..3]=port(be), [4..7]=flow(be),
//                    [8..23]=addr, [24..27]=scope(be)
static int __koral_decode_sockaddr_portable(const uint8_t* addr, uint32_t addr_len,
                                           struct sockaddr_storage* out, socklen_t* out_len) {
    if (!addr || addr_len < 2 || !out || !out_len) {
        __koral_winsock_record_error(WSAEINVAL);
        return -1;
    }

    uint16_t family = (uint16_t)addr[0] | ((uint16_t)addr[1] << 8);
    memset(out, 0, sizeof(*out));

    if (family == (uint16_t)AF_INET) {
        if (addr_len < 8) {
            __koral_winsock_record_error(WSAEINVAL);
            return -1;
        }
        struct sockaddr_in* sa = (struct sockaddr_in*)out;
#if defined(__APPLE__)
        sa->sin_len = (uint8_t)sizeof(struct sockaddr_in);
#endif
        sa->sin_family = AF_INET;
        uint16_t port_host = ((uint16_t)addr[2] << 8) | (uint16_t)addr[3];
        sa->sin_port = htons(port_host);
        memcpy(&sa->sin_addr, addr + 4, 4);
        *out_len = (socklen_t)sizeof(struct sockaddr_in);
        return 0;
    }

    if (family == (uint16_t)AF_INET6) {
        if (addr_len < 24) {
            __koral_winsock_record_error(WSAEINVAL);
            return -1;
        }
        struct sockaddr_in6* sa6 = (struct sockaddr_in6*)out;
#if defined(__APPLE__)
        sa6->sin6_len = (uint8_t)sizeof(struct sockaddr_in6);
#endif
        sa6->sin6_family = AF_INET6;
        uint16_t port_host = ((uint16_t)addr[2] << 8) | (uint16_t)addr[3];
        sa6->sin6_port = htons(port_host);
        memcpy(&sa6->sin6_addr, addr + 8, 16);
        if (addr_len >= 28) {
            uint32_t scope_be = ((uint32_t)addr[24] << 24)
                              | ((uint32_t)addr[25] << 16)
                              | ((uint32_t)addr[26] << 8)
                              | (uint32_t)addr[27];
            sa6->sin6_scope_id = ntohl(scope_be);
        }
        *out_len = (socklen_t)sizeof(struct sockaddr_in6);
        return 0;
    }

    __koral_winsock_record_error(WSAEAFNOSUPPORT);
    return -1;
}

static int __koral_encode_sockaddr_portable(const struct sockaddr* sa, socklen_t sa_len,
                                           uint8_t* out, uint32_t* out_len) {
    if (!sa || !out_len) {
        __koral_winsock_record_error(WSAEINVAL);
        return -1;
    }

    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)sa;
        uint32_t required = 16;
        if (*out_len < required || sa_len < (socklen_t)sizeof(struct sockaddr_in) || !out) {
            __koral_winsock_record_error(WSAEINVAL);
            return -1;
        }
        memset(out, 0, required);
        out[0] = (uint8_t)(AF_INET & 0xff);
        out[1] = (uint8_t)((AF_INET >> 8) & 0xff);
        uint16_t port_host = ntohs(in->sin_port);
        out[2] = (uint8_t)((port_host >> 8) & 0xff);
        out[3] = (uint8_t)(port_host & 0xff);
        memcpy(out + 4, &in->sin_addr, 4);
        *out_len = required;
        return 0;
    }

    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)sa;
        uint32_t required = 28;
        if (*out_len < required || sa_len < (socklen_t)sizeof(struct sockaddr_in6) || !out) {
            __koral_winsock_record_error(WSAEINVAL);
            return -1;
        }
        memset(out, 0, required);
        out[0] = (uint8_t)(AF_INET6 & 0xff);
        out[1] = (uint8_t)((AF_INET6 >> 8) & 0xff);
        uint16_t port_host = ntohs(in6->sin6_port);
        out[2] = (uint8_t)((port_host >> 8) & 0xff);
        out[3] = (uint8_t)(port_host & 0xff);
        memcpy(out + 8, &in6->sin6_addr, 16);
        uint32_t scope_be = htonl(in6->sin6_scope_id);
        out[24] = (uint8_t)((scope_be >> 24) & 0xff);
        out[25] = (uint8_t)((scope_be >> 16) & 0xff);
        out[26] = (uint8_t)((scope_be >> 8) & 0xff);
        out[27] = (uint8_t)(scope_be & 0xff);
        *out_len = required;
        return 0;
    }

    __koral_winsock_record_error(WSAEAFNOSUPPORT);
    return -1;
}

// Auto-init Winsock on first socket call
static INIT_ONCE koral_wsa_init_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK koral_wsa_init_func(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    return TRUE;
}

static void koral_ensure_wsa(void) {
    InitOnceExecuteOnce(&koral_wsa_init_once, koral_wsa_init_func, NULL, NULL);
}

static SOCKET koral_win_socket_create(
    int32_t domain, int32_t type, int32_t protocol
) {
    koral_ensure_wsa();
    SOCKET socket_handle = WSASocketW(
        domain, type, protocol, NULL, 0,
        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket_handle == INVALID_SOCKET) {
        __koral_winsock_record_error(WSAGetLastError());
        return INVALID_SOCKET;
    }
    return socket_handle;
}

static int koral_win_socket_noninheritable(SOCKET socket_handle) {
    if (!SetHandleInformation(
            (HANDLE)socket_handle, HANDLE_FLAG_INHERIT, 0)) {
        __koral_win_record_error(GetLastError());
        return 0;
    }
    return 1;
}

int64_t __koral_raw_socket_create(int32_t domain, int32_t type, int32_t protocol) {
    SOCKET s = koral_win_socket_create(domain, type, protocol);
    if (s == INVALID_SOCKET) return -1;
    return (int64_t)s;
}

int32_t __koral_raw_socket_close(int64_t fd) {
    if (closesocket((SOCKET)fd) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_bind(int64_t fd, uint8_t* addr, uint32_t addr_len) {
    if (bind((SOCKET)fd, (const struct sockaddr*)addr, (int)addr_len) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_listen(int64_t fd, int32_t backlog) {
    if (listen((SOCKET)fd, backlog) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int64_t __koral_raw_socket_accept(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    int alen = addr_len_out ? (int)*addr_len_out : 0;
    SOCKET s = accept((SOCKET)fd, (struct sockaddr*)addr_out, addr_len_out ? &alen : NULL);
    if (s == INVALID_SOCKET) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (!koral_win_socket_noninheritable(s)) {
        closesocket(s);
        return -1;
    }
    if (addr_len_out) *addr_len_out = (uint32_t)alen;
    return (int64_t)s;
}

int32_t __koral_raw_socket_connect(int64_t fd, uint8_t* addr, uint32_t addr_len) {
    if (connect((SOCKET)fd, (const struct sockaddr*)addr, (int)addr_len) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

// Unix-domain stream sockets (Win10+ AF_UNIX): create/bind/connect/accept
// over a filesystem path. The path is NOT unlinked on bind -- an existing
// file is a bind error, the caller owns the socket file's lifecycle.
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
struct koral_sockaddr_un {
    ADDRESS_FAMILY sun_family;
    char sun_path[108];
};

int64_t __koral_raw_socket_create_unix(void) {
    SOCKET s = koral_win_socket_create(AF_UNIX, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return -1;
    return (int64_t)s;
}

static int32_t __koral_sockaddr_un(struct koral_sockaddr_un* out, int* out_len,
                                   const uint8_t* path, uint64_t path_len) {
    if (!out || !out_len || !path || path_len == 0 || path_len >= sizeof(out->sun_path)) {
        __koral_winsock_record_error(WSAENAMETOOLONG);
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->sun_family = AF_UNIX;
    memcpy(out->sun_path, path, (size_t)path_len);
    out->sun_path[path_len] = '\0';
    *out_len = (int)(offsetof(struct koral_sockaddr_un, sun_path) + (size_t)path_len + 1);
    return 0;
}

int32_t __koral_socket_bind_unix(int64_t fd, uint8_t* path, uint64_t path_len) {
    struct koral_sockaddr_un addr;
    int len = 0;
    if (__koral_sockaddr_un(&addr, &len, path, path_len) != 0) return -1;
    if (bind((SOCKET)fd, (const struct sockaddr*)&addr, len) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_raw_socket_connect_unix(int64_t fd, uint8_t* path, uint64_t path_len) {
    struct koral_sockaddr_un addr;
    int len = 0;
    if (__koral_sockaddr_un(&addr, &len, path, path_len) != 0) return -1;
    if (connect((SOCKET)fd, (const struct sockaddr*)&addr, len) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int64_t __koral_raw_socket_accept_unix(int64_t fd) {
    SOCKET s = accept((SOCKET)fd, NULL, NULL);
    if (s == INVALID_SOCKET) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (!koral_win_socket_noninheritable(s)) {
        closesocket(s);
        return -1;
    }
    return (int64_t)s;
}

int64_t __koral_raw_socket_send(int64_t fd, uint8_t* buf, uint64_t len, int32_t flags) {
    int n = send((SOCKET)fd, (const char*)buf, (int)len, flags);
    if (n == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return (int64_t)n;
}

int64_t __koral_raw_socket_recv(int64_t fd, uint8_t* buf, uint64_t len, int32_t flags) {
    int n = recv((SOCKET)fd, (char*)buf, (int)len, flags);
    if (n == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return (int64_t)n;
}

int64_t __koral_raw_socket_sendto(int64_t fd, uint8_t* buf, uint64_t len,
                            int32_t flags, uint8_t* addr, uint32_t addr_len) {
    int n = sendto((SOCKET)fd, (const char*)buf, (int)len, flags,
                   (const struct sockaddr*)addr, (int)addr_len);
    if (n == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return (int64_t)n;
}

int64_t __koral_raw_socket_recvfrom(int64_t fd, uint8_t* buf, uint64_t len,
                              int32_t flags, uint8_t* addr_out, uint32_t* addr_len_out) {
    int alen = addr_len_out ? (int)*addr_len_out : 0;
    int n = recvfrom((SOCKET)fd, (char*)buf, (int)len, flags,
                     (struct sockaddr*)addr_out, addr_len_out ? &alen : NULL);
    if (n == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (addr_len_out) *addr_len_out = (uint32_t)alen;
    return (int64_t)n;
}

int32_t __koral_socket_shutdown(int64_t fd, int32_t how) {
    if (shutdown((SOCKET)fd, how) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_setsockopt(int64_t fd, int32_t level, int32_t optname,
                                uint8_t* optval, uint32_t optlen) {
    if (setsockopt((SOCKET)fd, level, optname, (const char*)optval, (int)optlen) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_getsockopt(int64_t fd, int32_t level, int32_t optname,
                                uint8_t* optval, uint32_t* optlen) {
    int olen = optlen ? (int)*optlen : 0;
    if (getsockopt((SOCKET)fd, level, optname, (char*)optval, &olen) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (optlen) *optlen = (uint32_t)olen;
    return 0;
}


// --- TCP keepalive knobs (typed face) ---
// The switch is portable; the timing knobs ride the TCP_KEEPIDLE /
// TCP_KEEPINTVL / TCP_KEEPCNT socket options (Windows 10 1709+), which the
// pre-Win10 SIO_KEEPALIVE_VALS-only era made unavailable. The platform unit
// is SECONDS on every side; the API unit is milliseconds, converted here
// (a request rounds up to the next whole second, so an idle time is never
// silently shortened).
#ifndef TCP_KEEPIDLE
#define TCP_KEEPIDLE 3
#endif
#ifndef TCP_KEEPINTVL
#define TCP_KEEPINTVL 17
#endif
#ifndef TCP_KEEPCNT
#define TCP_KEEPCNT 16
#endif

static int koral_keepalive_seconds(int64_t ms) {
    if (ms <= 0) return 1;
    int64_t s = (ms + 999) / 1000;
    return (s > 0x7FFFFFFF) ? 0x7FFFFFFF : (int)s;
}

int32_t __koral_socket_set_keepalive(int64_t fd, int32_t on) {
    DWORD v = on ? 1 : 0;
    if (setsockopt(
            (SOCKET)fd, SOL_SOCKET, SO_KEEPALIVE,
            (const char*)&v, sizeof(v)) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_get_keepalive(int64_t fd, int32_t* out_on) {
    DWORD v = 0;
    int l = (int)sizeof(v);
    if (getsockopt(
            (SOCKET)fd, SOL_SOCKET, SO_KEEPALIVE,
            (char*)&v, &l) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    *out_on = v ? 1 : 0;
    return 0;
}

int32_t __koral_socket_set_keepalive_idle_ms(int64_t fd, int64_t ms) {
    DWORD v = (DWORD)koral_keepalive_seconds(ms);
    if (setsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPIDLE,
            (const char*)&v, sizeof(v)) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_get_keepalive_idle_ms(int64_t fd, int64_t* out_ms) {
    DWORD v = 0;
    int l = (int)sizeof(v);
    if (getsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPIDLE,
            (char*)&v, &l) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    *out_ms = (int64_t)v * 1000;
    return 0;
}

int32_t __koral_socket_set_keepalive_interval_ms(int64_t fd, int64_t ms) {
    DWORD v = (DWORD)koral_keepalive_seconds(ms);
    if (setsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPINTVL,
            (const char*)&v, sizeof(v)) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_get_keepalive_interval_ms(int64_t fd, int64_t* out_ms) {
    DWORD v = 0;
    int l = (int)sizeof(v);
    if (getsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPINTVL,
            (char*)&v, &l) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    *out_ms = (int64_t)v * 1000;
    return 0;
}

int32_t __koral_socket_set_keepalive_count(int64_t fd, int32_t count) {
    DWORD v = (count <= 0) ? 1 : (DWORD)count;
    if (setsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPCNT,
            (const char*)&v, sizeof(v)) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return 0;
}

int32_t __koral_socket_get_keepalive_count(int64_t fd, int32_t* out_count) {
    DWORD v = 0;
    int l = (int)sizeof(v);
    if (getsockopt(
            (SOCKET)fd, IPPROTO_TCP, TCP_KEEPCNT,
            (char*)&v, &l) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    *out_count = (int32_t)v;
    return 0;
}
int32_t __koral_socket_getsockname(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    int alen = addr_len_out ? (int)*addr_len_out : 0;
    if (getsockname((SOCKET)fd, (struct sockaddr*)addr_out, &alen) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (addr_len_out) *addr_len_out = (uint32_t)alen;
    return 0;
}

int32_t __koral_socket_getpeername(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    int alen = addr_len_out ? (int)*addr_len_out : 0;
    if (getpeername((SOCKET)fd, (struct sockaddr*)addr_out, &alen) == SOCKET_ERROR) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    if (addr_len_out) *addr_len_out = (uint32_t)alen;
    return 0;
}

#else  // POSIX

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>

// Koral portable sockaddr format:
// - IPv4: 16 bytes  [0..1]=family(le), [2..3]=port(be), [4..7]=addr, rest=0
// - IPv6: 28 bytes  [0..1]=family(le), [2..3]=port(be), [4..7]=flow(be),
//                    [8..23]=addr, [24..27]=scope(be)
static int __koral_decode_sockaddr_portable(const uint8_t* addr, uint32_t addr_len,
                                           struct sockaddr_storage* out, socklen_t* out_len) {
    if (!addr || addr_len < 2 || !out || !out_len) {
        errno = EINVAL;
        return -1;
    }

    uint16_t family = (uint16_t)addr[0] | ((uint16_t)addr[1] << 8);
    memset(out, 0, sizeof(*out));

    if (family == (uint16_t)AF_INET) {
        if (addr_len < 8) {
            errno = EINVAL;
            return -1;
        }
        struct sockaddr_in* sa = (struct sockaddr_in*)out;
#if defined(__APPLE__)
        sa->sin_len = (uint8_t)sizeof(struct sockaddr_in);
#endif
        sa->sin_family = AF_INET;
        uint16_t port_host = ((uint16_t)addr[2] << 8) | (uint16_t)addr[3];
        sa->sin_port = htons(port_host);
        memcpy(&sa->sin_addr, addr + 4, 4);
        *out_len = (socklen_t)sizeof(struct sockaddr_in);
        return 0;
    }

    if (family == (uint16_t)AF_INET6) {
        if (addr_len < 24) {
            errno = EINVAL;
            return -1;
        }
        struct sockaddr_in6* sa6 = (struct sockaddr_in6*)out;
#if defined(__APPLE__)
        sa6->sin6_len = (uint8_t)sizeof(struct sockaddr_in6);
#endif
        sa6->sin6_family = AF_INET6;
        uint16_t port_host = ((uint16_t)addr[2] << 8) | (uint16_t)addr[3];
        sa6->sin6_port = htons(port_host);
        memcpy(&sa6->sin6_addr, addr + 8, 16);
        if (addr_len >= 28) {
            uint32_t scope_be = ((uint32_t)addr[24] << 24)
                              | ((uint32_t)addr[25] << 16)
                              | ((uint32_t)addr[26] << 8)
                              | (uint32_t)addr[27];
            sa6->sin6_scope_id = ntohl(scope_be);
        }
        *out_len = (socklen_t)sizeof(struct sockaddr_in6);
        return 0;
    }

    errno = EAFNOSUPPORT;
    return -1;
}

static int __koral_encode_sockaddr_portable(const struct sockaddr* sa, socklen_t sa_len,
                                           uint8_t* out, uint32_t* out_len) {
    if (!sa || !out_len) {
        errno = EINVAL;
        return -1;
    }

    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in* in = (const struct sockaddr_in*)sa;
        uint32_t required = 16;
        if (*out_len < required || sa_len < (socklen_t)sizeof(struct sockaddr_in) || !out) {
            errno = EINVAL;
            return -1;
        }
        memset(out, 0, required);
        out[0] = (uint8_t)(AF_INET & 0xff);
        out[1] = (uint8_t)((AF_INET >> 8) & 0xff);
        uint16_t port_host = ntohs(in->sin_port);
        out[2] = (uint8_t)((port_host >> 8) & 0xff);
        out[3] = (uint8_t)(port_host & 0xff);
        memcpy(out + 4, &in->sin_addr, 4);
        *out_len = required;
        return 0;
    }

    if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)sa;
        uint32_t required = 28;
        if (*out_len < required || sa_len < (socklen_t)sizeof(struct sockaddr_in6) || !out) {
            errno = EINVAL;
            return -1;
        }
        memset(out, 0, required);
        out[0] = (uint8_t)(AF_INET6 & 0xff);
        out[1] = (uint8_t)((AF_INET6 >> 8) & 0xff);
        uint16_t port_host = ntohs(in6->sin6_port);
        out[2] = (uint8_t)((port_host >> 8) & 0xff);
        out[3] = (uint8_t)(port_host & 0xff);
        memcpy(out + 8, &in6->sin6_addr, 16);
        uint32_t scope_be = htonl(in6->sin6_scope_id);
        out[24] = (uint8_t)((scope_be >> 24) & 0xff);
        out[25] = (uint8_t)((scope_be >> 16) & 0xff);
        out[26] = (uint8_t)((scope_be >> 8) & 0xff);
        out[27] = (uint8_t)(scope_be & 0xff);
        *out_len = required;
        return 0;
    }

    errno = EAFNOSUPPORT;
    return -1;
}

int64_t __koral_raw_socket_create(int32_t domain, int32_t type, int32_t protocol) {
    int s = socket(domain, type, protocol);
    if (s < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    return (int64_t)s;
}

int32_t __koral_raw_socket_close(int64_t fd) {
    int rc = close((int)fd);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_bind(int64_t fd, uint8_t* addr, uint32_t addr_len) {
    struct sockaddr_storage native_addr;
    socklen_t native_len = 0;
    if (__koral_decode_sockaddr_portable(addr, addr_len, &native_addr, &native_len) != 0) {
        return -1;
    }
    int rc = bind(
        (int)fd, (const struct sockaddr*)&native_addr, native_len);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_listen(int64_t fd, int32_t backlog) {
    int rc = listen((int)fd, backlog);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int64_t __koral_raw_socket_accept(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    struct sockaddr_storage native_addr;
    socklen_t alen = (socklen_t)sizeof(native_addr);
    int s = accept((int)fd, (struct sockaddr*)&native_addr, &alen);
    if (s < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (addr_out && addr_len_out) {
        uint32_t cap = *addr_len_out;
        if (__koral_encode_sockaddr_portable((const struct sockaddr*)&native_addr, alen, addr_out, &cap) != 0) {
            close(s);
            return -1;
        }
        *addr_len_out = cap;
    }
    return (int64_t)s;
}

int32_t __koral_raw_socket_connect(int64_t fd, uint8_t* addr, uint32_t addr_len) {
    struct sockaddr_storage native_addr;
    socklen_t native_len = 0;
    if (__koral_decode_sockaddr_portable(addr, addr_len, &native_addr, &native_len) != 0) {
        return -1;
    }
    int rc = connect(
        (int)fd, (const struct sockaddr*)&native_addr, native_len);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

// Unix-domain stream sockets: create/bind/connect/accept over a filesystem
// path. The path is NOT unlinked on bind -- an existing file is a bind error,
// the caller owns the socket file's lifecycle.
int64_t __koral_raw_socket_create_unix(void) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s < 0) __koral_errno_record_error(errno);
    return (int64_t)s;
}

static int32_t __koral_sockaddr_un(struct sockaddr_un* out, socklen_t* out_len,
                                   const uint8_t* path, uint64_t path_len) {
    if (!out || !out_len || !path || path_len == 0 || path_len >= sizeof(out->sun_path)) {
        errno = ENAMETOOLONG;
        __koral_errno_record_error(errno);
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->sun_family = AF_UNIX;
    memcpy(out->sun_path, path, (size_t)path_len);
    out->sun_path[path_len] = '\0';
    *out_len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + (size_t)path_len + 1);
    return 0;
}

int32_t __koral_socket_bind_unix(int64_t fd, uint8_t* path, uint64_t path_len) {
    struct sockaddr_un addr;
    socklen_t len = 0;
    if (__koral_sockaddr_un(&addr, &len, path, path_len) != 0) return -1;
    int rc = bind((int)fd, (const struct sockaddr*)&addr, len);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_raw_socket_connect_unix(int64_t fd, uint8_t* path, uint64_t path_len) {
    struct sockaddr_un addr;
    socklen_t len = 0;
    if (__koral_sockaddr_un(&addr, &len, path, path_len) != 0) return -1;
    int rc = connect((int)fd, (const struct sockaddr*)&addr, len);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int64_t __koral_raw_socket_accept_unix(int64_t fd) {
    int s = accept((int)fd, NULL, NULL);
    if (s < 0) __koral_errno_record_error(errno);
    return (int64_t)s;
}

int64_t __koral_raw_socket_send(int64_t fd, uint8_t* buf, uint64_t len, int32_t flags) {
#if defined(MSG_NOSIGNAL)
    // EPIPE on a closed peer, never a SIGPIPE death (Go's runtime does the
    // same per-send).
    flags |= MSG_NOSIGNAL;
#endif
    ssize_t n = send((int)fd, buf, (size_t)len, flags);
    if (n < 0) __koral_errno_record_error(errno);
    return (int64_t)n;
}

int64_t __koral_raw_socket_recv(int64_t fd, uint8_t* buf, uint64_t len, int32_t flags) {
    ssize_t n = recv((int)fd, buf, (size_t)len, flags);
    if (n < 0) __koral_errno_record_error(errno);
    return (int64_t)n;
}

int64_t __koral_raw_socket_sendto(int64_t fd, uint8_t* buf, uint64_t len,
                            int32_t flags, uint8_t* addr, uint32_t addr_len) {
    struct sockaddr_storage native_addr;
    socklen_t native_len = 0;
    if (__koral_decode_sockaddr_portable(addr, addr_len, &native_addr, &native_len) != 0) {
        return -1;
    }
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
    ssize_t n = sendto((int)fd, buf, (size_t)len, flags,
                       (const struct sockaddr*)&native_addr, native_len);
    if (n < 0) __koral_errno_record_error(errno);
    return (int64_t)n;
}

int64_t __koral_raw_socket_recvfrom(int64_t fd, uint8_t* buf, uint64_t len,
                              int32_t flags, uint8_t* addr_out, uint32_t* addr_len_out) {
    struct sockaddr_storage native_addr;
    socklen_t alen = (socklen_t)sizeof(native_addr);
    ssize_t n = recvfrom((int)fd, buf, (size_t)len, flags,
                         (struct sockaddr*)&native_addr, &alen);
    if (n < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (n >= 0 && addr_out && addr_len_out) {
        uint32_t cap = *addr_len_out;
        if (__koral_encode_sockaddr_portable((const struct sockaddr*)&native_addr, alen, addr_out, &cap) != 0) {
            return -1;
        }
        *addr_len_out = cap;
    }
    return (int64_t)n;
}

int32_t __koral_socket_shutdown(int64_t fd, int32_t how) {
    if (shutdown((int)fd, how) == 0) {
        return 0;
    }
    if (errno == ENOTCONN) {
        return 0;
    }
    __koral_errno_record_error(errno);
    return -1;
}

int32_t __koral_socket_setsockopt(int64_t fd, int32_t level, int32_t optname,
                                uint8_t* optval, uint32_t optlen) {
    int rc = setsockopt(
        (int)fd, level, optname, optval, (socklen_t)optlen);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_getsockopt(int64_t fd, int32_t level, int32_t optname,
                                uint8_t* optval, uint32_t* optlen) {
    socklen_t olen = optlen ? (socklen_t)*optlen : 0;
    if (getsockopt((int)fd, level, optname, optval, &olen) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (optlen) *optlen = (uint32_t)olen;
    return 0;
}

// --- TCP keepalive knobs (typed face) ---
#if defined(__APPLE__)
#define KORAL_TCP_KEEPIDLE_OPT TCP_KEEPALIVE
#else
#define KORAL_TCP_KEEPIDLE_OPT TCP_KEEPIDLE
#endif

// The sockopt unit is SECONDS on both platform families; the API unit is
// milliseconds. A request rounds up to the next whole second, so an idle
// time is never silently shortened.
static int koral_keepalive_seconds(int64_t ms) {
    if (ms <= 0) return 1;
    int64_t s = (ms + 999) / 1000;
    return (s > 0x7FFFFFFF) ? 0x7FFFFFFF : (int)s;
}

int32_t __koral_socket_set_keepalive(int64_t fd, int32_t on) {
    int v = (int)on;
    int rc = setsockopt(
        (int)fd, SOL_SOCKET, SO_KEEPALIVE,
        (const char*)&v, sizeof(v));
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_get_keepalive(int64_t fd, int32_t* out_on) {
    int v = 0;
    socklen_t l = (socklen_t)sizeof(v);
    if (getsockopt((int)fd, SOL_SOCKET, SO_KEEPALIVE, (char*)&v, &l) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    *out_on = v ? 1 : 0;
    return 0;
}

int32_t __koral_socket_set_keepalive_idle_ms(int64_t fd, int64_t ms) {
    // The sockopt unit is SECONDS (a 30s idle must not become 30000s); the
    // API unit is milliseconds, rounded up to the next whole second.
    int v = koral_keepalive_seconds(ms);
    int rc = setsockopt(
        (int)fd, IPPROTO_TCP, KORAL_TCP_KEEPIDLE_OPT,
        (const char*)&v, sizeof(v));
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_get_keepalive_idle_ms(int64_t fd, int64_t* out_ms) {
    int v = 0;
    socklen_t l = (socklen_t)sizeof(v);
    if (getsockopt(
            (int)fd, IPPROTO_TCP, KORAL_TCP_KEEPIDLE_OPT,
            (char*)&v, &l) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    *out_ms = (int64_t)v * 1000;
    return 0;
}

int32_t __koral_socket_set_keepalive_interval_ms(int64_t fd, int64_t ms) {
    int v = koral_keepalive_seconds(ms);
    int rc = setsockopt(
        (int)fd, IPPROTO_TCP, TCP_KEEPINTVL,
        (const char*)&v, sizeof(v));
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_get_keepalive_interval_ms(int64_t fd, int64_t* out_ms) {
    int v = 0;
    socklen_t l = (socklen_t)sizeof(v);
    if (getsockopt(
            (int)fd, IPPROTO_TCP, TCP_KEEPINTVL,
            (char*)&v, &l) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    *out_ms = (int64_t)v * 1000;
    return 0;
}

int32_t __koral_socket_set_keepalive_count(int64_t fd, int32_t count) {
    int v = (int)count;
    int rc = setsockopt(
        (int)fd, IPPROTO_TCP, TCP_KEEPCNT,
        (const char*)&v, sizeof(v));
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_socket_get_keepalive_count(int64_t fd, int32_t* out_count) {
    int v = 0;
    socklen_t l = (socklen_t)sizeof(v);
    if (getsockopt(
            (int)fd, IPPROTO_TCP, TCP_KEEPCNT,
            (char*)&v, &l) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    *out_count = (int32_t)v;
    return 0;
}

int32_t __koral_socket_getsockname(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    if (!addr_out || !addr_len_out) {
        errno = EINVAL;
        __koral_errno_record_error(errno);
        return -1;
    }
    struct sockaddr_storage native_addr;
    socklen_t alen = (socklen_t)sizeof(native_addr);
    if (getsockname((int)fd, (struct sockaddr*)&native_addr, &alen) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    uint32_t cap = *addr_len_out;
    if (__koral_encode_sockaddr_portable((const struct sockaddr*)&native_addr, alen, addr_out, &cap) != 0) {
        return -1;
    }
    *addr_len_out = cap;
    return 0;
}

int32_t __koral_socket_getpeername(int64_t fd, uint8_t* addr_out, uint32_t* addr_len_out) {
    if (!addr_out || !addr_len_out) {
        errno = EINVAL;
        __koral_errno_record_error(errno);
        return -1;
    }
    struct sockaddr_storage native_addr;
    socklen_t alen = (socklen_t)sizeof(native_addr);
    if (getpeername((int)fd, (struct sockaddr*)&native_addr, &alen) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    uint32_t cap = *addr_len_out;
    if (__koral_encode_sockaddr_portable((const struct sockaddr*)&native_addr, alen, addr_out, &cap) != 0) {
        return -1;
    }
    *addr_len_out = cap;
    return 0;
}

#endif  // _WIN32 || _WIN64

// ============================================================================
// Group-owned pollers + park-aware I/O
// ============================================================================
// The process has no reactor thread. Each thread group creates a native
// poller on its first I/O wait, and the carrier polls it only while that
// group's runnable queues are empty. Registrations therefore follow the
// parked vthread's group; moving an object to another group re-registers it
// there on its next would-block operation. Descriptors remain pinned until all
// in-flight operations return, so close-and-reuse cannot steal a stale event.

#define KORAL_SOCK_READY 1
#define KORAL_SOCK_TIMEOUT 2
#define KORAL_SOCK_CLOSED 3
#define KORAL_IO_READ 1
#define KORAL_IO_WRITE 2

#if defined(_WIN32) || defined(_WIN64)
typedef WSAPOLLFD KoralPollFd;
#define KORAL_FDCAST(x) ((SOCKET)(x))
#define KORAL_POLL_READ (POLLRDNORM | POLLRDBAND)
#define KORAL_POLL_WRITE (POLLWRNORM)
#define KORAL_POLL_ANY (POLLERR | POLLHUP | POLLNVAL)
#define KORAL_EWOULDBLOCK(e) \
    ((e) == WSAEWOULDBLOCK || (e) == WSAEINPROGRESS || (e) == WSAEALREADY)
#define KORAL_EINTR(e) ((e) == WSAEINTR)
#define KORAL_ETIMEDOUT WSAETIMEDOUT
static void __koral_socket_record_error(int32_t code) {
    __koral_winsock_record_error((DWORD)code);
}

static int32_t koral_poll_wait(KoralPollFd* fds, uint32_t n, int32_t timeout_ms) {
    int32_t r = (int32_t)WSAPoll(fds, (ULONG)n, (int)timeout_ms);
    if (r < 0) {
        __koral_winsock_record_error(WSAGetLastError());
    }
    return r;
}
static int32_t __koral_sock_set_nonblock(int64_t fd) {
    u_long mode = 1;
    return (ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0) ? 0 : -1;
}
static int32_t __koral_sock_so_error(int64_t fd) {
    int soerr = 0;
    int elen = (int)sizeof(soerr);
    if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char*)&soerr, &elen) != 0) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
    return soerr;
}
#else
#include <poll.h>
typedef struct pollfd KoralPollFd;
#define KORAL_FDCAST(x) ((int)(x))
#define KORAL_POLL_READ POLLIN
#define KORAL_POLL_WRITE POLLOUT
#define KORAL_POLL_ANY (POLLERR | POLLHUP | POLLNVAL)
#define KORAL_EWOULDBLOCK(e) \
    ((e) == EWOULDBLOCK || (e) == EAGAIN || (e) == EINPROGRESS || (e) == EALREADY)
#define KORAL_EINTR(e) ((e) == EINTR)
#define KORAL_ETIMEDOUT ETIMEDOUT
static void __koral_socket_record_error(int32_t code) {
    errno = (int)code;
    __koral_errno_record_error(code);
}
static int32_t koral_poll_wait(KoralPollFd* fds, uint32_t n, int32_t timeout_ms) {
    int32_t result = (int32_t)poll(
        fds, (nfds_t)n, (int)timeout_ms);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}
static int32_t __koral_sock_set_nonblock(int64_t fd) {
    int fl = fcntl((int)fd, F_GETFL, 0);
    return (fl >= 0 && fcntl((int)fd, F_SETFL, fl | O_NONBLOCK) == 0) ? 0 : -1;
}
static int32_t __koral_sock_so_error(int64_t fd) {
    int soerr = 0;
    socklen_t elen = (socklen_t)sizeof(soerr);
    if (getsockopt((int)fd, SOL_SOCKET, SO_ERROR, &soerr, &elen) < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    return soerr;
}
#endif

// ---- common source registry -----------------------------------------------

typedef struct __koral_SockEntry __koral_SockEntry;
typedef struct KoralPollRegistration KoralPollRegistration;

enum {
    KORAL_IO_SOURCE_SOCKET = 1,
    KORAL_IO_SOURCE_PIPE = 2,
    KORAL_IO_SOURCE_FD = 3,
    KORAL_IO_SOURCE_PROCESS = 4,
};

typedef struct KoralIoWaitNode {
    struct KoralIoWaitNode* next;
    __koral_Waiter* waiter;
    KoralPollRegistration* registration;
    __koral_Group* group;
    uint32_t queued;
} KoralIoWaitNode;

typedef struct {
    KoralIoWaitNode* head;
    KoralIoWaitNode* tail;
} KoralIoWaitQueue;

struct KoralPollRegistration {
    struct KoralPollRegistration* next_source;
    struct KoralPollRegistration* next_group;
    __koral_SockEntry* source;
    __koral_Group* group;
    uint64_t generation;
    uint32_t desired;
    uint32_t backend_mask;
    uint32_t group_linked;
    KoralIoWaitQueue read_q;
    KoralIoWaitQueue write_q;
#if defined(_WIN32) || defined(_WIN64)
    HANDLE wait_handle;
    WSAEVENT socket_event;
    volatile LONG retired;
    volatile LONG lifetime_refs;
    volatile LONG wait_finished;
    struct __koral_Lock backend_sync;
#endif
};

struct __koral_SockEntry {
    struct __koral_SockEntry* next;
    int64_t fd;
    int32_t kind;
    uint32_t refs;
    uint64_t generation;
    uint32_t closed;
    uint32_t native_closed;
    uint32_t cleanup_running;
#if defined(_WIN32) || defined(_WIN64)
    HANDLE wait_handle;
#elif defined(__linux__)
    int pidfd;
#endif
    KoralPollRegistration* registrations;
};

static void __koral_io_record_wait_failure(
    __koral_SockEntry* source, int out_of_memory) {
#if defined(_WIN32) || defined(_WIN64)
    if (source && source->kind == KORAL_IO_SOURCE_SOCKET) {
        __koral_winsock_record_error(
            out_of_memory ? WSAENOBUFS : WSAEBADF);
        return;
    }
    __koral_win_record_error(
        out_of_memory ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_HANDLE);
#else
    __koral_errno_record_error(out_of_memory ? ENOMEM : EBADF);
#endif
}

typedef struct {
    __koral_Group* group;
    KoralPollRegistration* registrations;
    KoralWaitPair registrations_sync;
#if defined(_WIN32) || defined(_WIN64)
    HANDLE completion_port;
#elif defined(__linux__)
    int epoll_fd;
    int kick_fd;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
    int kqueue_fd;
#endif
} KoralGroupPoller;

#define KORAL_IO_TAB_SIZE 256
static __koral_SockEntry* g_iotab[KORAL_IO_TAB_SIZE];
static KoralWaitPair g_iotab_sync = KORAL_WP_STATIC_INIT;
static uint64_t g_io_generation = 0;

static uint32_t __koral_io_bucket(int64_t id, int32_t kind) {
    uint64_t key = (uint64_t)id ^
                   ((uint64_t)(uint32_t)kind * 0x9E3779B97F4A7C15ull);
    key ^= key >> 32;
    return (uint32_t)((key * 0xBF58476D1CE4E5B9ull) >> 24) &
           (KORAL_IO_TAB_SIZE - 1);
}

static void __koral_io_wq_push(KoralIoWaitQueue* q, KoralIoWaitNode* node) {
    node->next = NULL;
    if (q->tail != NULL) {
        q->tail->next = node;
    } else {
        q->head = node;
    }
    q->tail = node;
    node->queued = 1;
}

static KoralIoWaitNode* __koral_io_wq_pop(KoralIoWaitQueue* q) {
    KoralIoWaitNode* node = q->head;
    if (node == NULL) {
        return NULL;
    }
    q->head = node->next;
    if (q->head == NULL) {
        q->tail = NULL;
    }
    node->next = NULL;
    node->queued = 0;
    return node;
}

static void __koral_io_wq_remove(KoralIoWaitQueue* q,
                                 KoralIoWaitNode* node) {
    KoralIoWaitNode** slot = &q->head;
    while (*slot != NULL && *slot != node) {
        slot = &(*slot)->next;
    }
    if (*slot == node) {
        *slot = node->next;
        if (q->tail == node) {
            q->tail = NULL;
            for (KoralIoWaitNode* p = q->head; p != NULL; p = p->next) {
                q->tail = p;
            }
        }
        node->next = NULL;
        node->queued = 0;
    }
}

static __koral_SockEntry* __koral_io_find_locked(int64_t id, int32_t kind) {
    uint32_t bucket = __koral_io_bucket(id, kind);
    for (__koral_SockEntry* e = g_iotab[bucket]; e != NULL; e = e->next) {
        if (e->fd == id && e->kind == kind) {
            return e;
        }
    }
    return NULL;
}

static void __koral_io_unlink_locked(__koral_SockEntry* e) {
    __koral_SockEntry** slot =
        &g_iotab[__koral_io_bucket(e->fd, e->kind)];
    while (*slot != NULL && *slot != e) {
        slot = &(*slot)->next;
    }
    if (*slot == e) {
        *slot = e->next;
    }
}

static __koral_SockEntry* __koral_io_hold(int64_t id, int32_t kind) {
    if (id < 0) {
        errno = EBADF;
        return NULL;
    }
    __koral_wp_lock(&g_iotab_sync);
    __koral_SockEntry* e = __koral_io_find_locked(id, kind);
    if (e == NULL) {
        e = (__koral_SockEntry*)calloc(1, sizeof(*e));
        if (e == NULL) {
            __koral_wp_unlock(&g_iotab_sync);
            __koral_panic_print("oom", NULL);
        }
        e->fd = id;
        e->kind = kind;
        e->generation = ++g_io_generation;
#if defined(__linux__)
        e->pidfd = -1;
#endif
        uint32_t bucket = __koral_io_bucket(id, kind);
        e->next = g_iotab[bucket];
        g_iotab[bucket] = e;
    }
    if (e->closed) {
        __koral_wp_unlock(&g_iotab_sync);
        errno = EBADF;
        return NULL;
    }
    e->refs++;
    __koral_wp_unlock(&g_iotab_sync);
    return e;
}

static __koral_SockEntry* __koral_sock_hold(int64_t fd) {
    __koral_SockEntry* entry = __koral_io_hold(
        fd, KORAL_IO_SOURCE_SOCKET);
    if (entry == NULL) {
#if defined(_WIN32) || defined(_WIN64)
        __koral_winsock_record_error(WSAEBADF);
#else
        __koral_errno_record_error(EBADF);
#endif
    }
    return entry;
}

static void __koral_io_close_native(__koral_SockEntry* e) {
    switch (e->kind) {
        case KORAL_IO_SOURCE_SOCKET:
            (void)__koral_raw_socket_close(e->fd);
            break;
#if defined(_WIN32) || defined(_WIN64)
        case KORAL_IO_SOURCE_PIPE:
        case KORAL_IO_SOURCE_FD:
            (void)_close((int)e->fd);
            break;
        case KORAL_IO_SOURCE_PROCESS:
            if (e->wait_handle != NULL) {
                CloseHandle(e->wait_handle);
                e->wait_handle = NULL;
            }
            break;
#else
        case KORAL_IO_SOURCE_PIPE:
        case KORAL_IO_SOURCE_FD:
            (void)close((int)e->fd);
            break;
        case KORAL_IO_SOURCE_PROCESS:
#if defined(__linux__)
            if (e->pidfd >= 0) {
                close(e->pidfd);
                e->pidfd = -1;
            }
#endif
            break;
#endif
    }
}

static int32_t __koral_io_mark_native_close_locked(__koral_SockEntry* e) {
    if (e->native_closed) {
        return 0;
    }
    e->native_closed = 1;
    return 1;
}

static void __koral_io_drop(__koral_SockEntry* e) {
    int32_t dispose = 0;
    int32_t close_native = 0;
    __koral_wp_lock(&g_iotab_sync);
    if (--e->refs == 0 && e->closed && e->registrations == NULL) {
        __koral_io_unlink_locked(e);
        dispose = 1;
        close_native = __koral_io_mark_native_close_locked(e);
    }
    __koral_wp_unlock(&g_iotab_sync);
    if (close_native) {
        __koral_io_close_native(e);
    }
    if (dispose) {
        free(e);
    }
}

static void __koral_sock_drop(__koral_SockEntry* e) {
    __koral_io_drop(e);
}

// ---- registration + park ----------------------------------------------------

static KoralGroupPoller* __koral_poller_ensure(__koral_Group* group);
static int __koral_poller_activate(KoralPollRegistration* reg);
static void __koral_poller_remove(KoralPollRegistration* reg);

static KoralPollRegistration* __koral_io_registration_locked(
    __koral_SockEntry* source, __koral_Group* group) {
    for (KoralPollRegistration* reg = source->registrations;
         reg != NULL; reg = reg->next_source) {
#if defined(_WIN32) || defined(_WIN64)
        if (InterlockedCompareExchange(&reg->retired, 0, 0) != 0) {
            continue;
        }
#endif
#if defined(_WIN32) || defined(_WIN64)
        return reg;
#else
        if (reg->group == group) {
            return reg;
        }
#endif
    }
    KoralPollRegistration* reg =
        (KoralPollRegistration*)calloc(1, sizeof(*reg));
    if (reg == NULL) {
        __koral_panic_print("oom", NULL);
    }
    reg->source = source;
    reg->group = group;
#if defined(_WIN32) || defined(_WIN64)
    reg->lifetime_refs = 1;
    __koral_lock_init(&reg->backend_sync);
#endif
    reg->generation = ++g_io_generation;
    reg->next_source = source->registrations;
    source->registrations = reg;
    return reg;
}

static uint32_t __koral_io_registration_desired(
    KoralPollRegistration* reg) {
    uint32_t desired = 0;
    if (reg->read_q.head != NULL) desired |= KORAL_IO_READ;
    if (reg->write_q.head != NULL) desired |= KORAL_IO_WRITE;
    return desired;
}

static void __koral_io_registration_free_now(
    KoralPollRegistration* reg) {
    __koral_SockEntry* source = reg->source;
#if !defined(_WIN32) && !defined(_WIN64)
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &reg->group->poller, __ATOMIC_ACQUIRE);
    if (poller != NULL) {
        __koral_wp_lock(&poller->registrations_sync);
        if (reg->group_linked) {
            KoralPollRegistration** group_slot = &poller->registrations;
            while (*group_slot != NULL && *group_slot != reg) {
                group_slot = &(*group_slot)->next_group;
            }
            if (*group_slot == reg) {
                *group_slot = reg->next_group;
            }
            reg->group_linked = 0;
        }
        __koral_wp_unlock(&poller->registrations_sync);
    }
#endif
    __koral_wp_lock(&g_iotab_sync);
    KoralPollRegistration** slot = &source->registrations;
    while (*slot != NULL && *slot != reg) {
        slot = &(*slot)->next_source;
    }
    if (*slot == reg) {
        *slot = reg->next_source;
    }
    int32_t dispose_source =
        source->closed && source->refs == 0 &&
        source->registrations == NULL;
    int32_t close_native = 0;
    if (dispose_source) {
        __koral_io_unlink_locked(source);
        close_native = __koral_io_mark_native_close_locked(source);
    }
    __koral_wp_unlock(&g_iotab_sync);
    free(reg);
    if (close_native) {
        __koral_io_close_native(source);
    }
    if (dispose_source) {
        free(source);
    }
}

#if defined(_WIN32) || defined(_WIN64)
static void __koral_win_registration_ref(KoralPollRegistration* reg) {
    (void)InterlockedIncrement(&reg->lifetime_refs);
}

static int __koral_win_registration_try_ref(KoralPollRegistration* reg) {
    for (;;) {
        LONG refs = InterlockedCompareExchange(
            &reg->lifetime_refs, 0, 0);
        if (refs == 0) {
            return 0;
        }
        if (InterlockedCompareExchange(
                &reg->lifetime_refs, refs + 1, refs) == refs) {
            return 1;
        }
    }
}

static void __koral_win_registration_unref(KoralPollRegistration* reg) {
    if (InterlockedDecrement(&reg->lifetime_refs) == 0) {
        __koral_io_registration_free_now(reg);
    }
}

static void __koral_win_registration_retire(KoralPollRegistration* reg) {
    if (InterlockedCompareExchange(&reg->retired, 1, 0) == 0) {
        __koral_win_registration_unref(reg);
    }
}
#endif

static void __koral_io_registration_release(KoralPollRegistration* reg) {
    __koral_wp_lock(&g_iotab_sync);
    reg->desired = __koral_io_registration_desired(reg);
    if (reg->desired != 0) {
        __koral_wp_unlock(&g_iotab_sync);
        (void)__koral_poller_activate(reg);
        return;
    }
#if defined(_WIN32) || defined(_WIN64)
    if (!reg->source->closed) {
        // Reuse the wait registration while this group still owns the source.
        // Rebuilding WSAEVENT/RegisterWait for every accept/connect/recv is
        // quadratic churn at 10k sockets; close or group teardown performs the
        // actual unregister exactly once.
        __koral_wp_unlock(&g_iotab_sync);
        return;
    }
#endif
    __koral_wp_unlock(&g_iotab_sync);
    __koral_poller_remove(reg);
#if !defined(_WIN32) && !defined(_WIN64)
    __koral_io_registration_free_now(reg);
#endif
}

#if defined(_WIN32) || defined(_WIN64)
static void __koral_io_close_idle_registrations(
    __koral_SockEntry* source) {
    for (;;) {
        __koral_wp_lock(&g_iotab_sync);
        if (source->refs != 1 || !source->closed) {
            __koral_wp_unlock(&g_iotab_sync);
            return;
        }
        KoralPollRegistration* reg = source->registrations;
        while (reg != NULL &&
               (reg->read_q.head != NULL || reg->write_q.head != NULL ||
                InterlockedCompareExchange(&reg->retired, 0, 0) != 0)) {
            reg = reg->next_source;
        }
        if (reg == NULL) {
            int32_t close_native =
                __koral_io_mark_native_close_locked(source);
            source->cleanup_running = 0;
            source->refs--;
            int32_t dispose =
                source->refs == 0 && source->registrations == NULL;
            // Retired registrations can still outlive the native handle.
            // Unlink before close so Winsock handle reuse cannot find this entry.
            if (close_native || dispose) {
                __koral_io_unlink_locked(source);
            }
            __koral_wp_unlock(&g_iotab_sync);
            if (close_native) {
                __koral_io_close_native(source);
            }
            if (dispose) {
                free(source);
            }
            return;
        }
        __koral_win_registration_ref(reg);
        __koral_wp_unlock(&g_iotab_sync);
        __koral_io_registration_release(reg);
        __koral_win_registration_unref(reg);
    }
}
#endif

typedef struct {
    __koral_SockEntry* source;
    KoralPollRegistration* registration;
    KoralIoWaitNode node;
    uint32_t interest;
} KoralIoWaitPrep;

// Foreign/ad-hoc callers have no sibling group to schedule, so their carrier
// may block directly. Koral programs run in a group (including main); this is
// strictly the C embedding fallback for a bound carrier.
static int32_t __koral_io_bound_wait(__koral_SockEntry* const* sources,
                                     const uint32_t* interests,
                                     uint32_t count, int64_t timeout_ms) {
    if (count == 1 &&
        sources[0]->kind == KORAL_IO_SOURCE_PROCESS) {
        int32_t wait_ms = timeout_ms < 0
                              ? -1
                              : (timeout_ms > 0x7FFFFFFFLL
                                     ? 0x7FFFFFFF
                                     : (int32_t)timeout_ms);
#if defined(_WIN32) || defined(_WIN64)
        DWORD result = WaitForSingleObject(
            sources[0]->wait_handle,
            wait_ms < 0 ? INFINITE : (DWORD)wait_ms);
        if (result == WAIT_OBJECT_0) return KORAL_SOCK_READY;
        if (result == WAIT_TIMEOUT) return KORAL_SOCK_TIMEOUT;
        __koral_win_record_error(GetLastError());
        return -1;
#elif defined(__linux__)
        struct pollfd process_fd;
        process_fd.fd = sources[0]->pidfd;
        process_fd.events = POLLIN;
        process_fd.revents = 0;
        int ready = poll(&process_fd, 1, wait_ms);
        if (ready > 0) return KORAL_SOCK_READY;
        if (ready == 0) return KORAL_SOCK_TIMEOUT;
        __koral_errno_record_error(errno);
        return -1;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
        int queue = kqueue();
        if (queue < 0) {
            __koral_errno_record_error(errno);
            return -1;
        }
        struct kevent change;
        EV_SET(&change, (uintptr_t)sources[0]->fd, EVFILT_PROC,
               EV_ADD | EV_ENABLE, NOTE_EXIT, 0, NULL);
        struct kevent event;
        struct timespec duration;
        struct timespec* timeout = NULL;
        if (wait_ms >= 0) {
            duration.tv_sec = wait_ms / 1000;
            duration.tv_nsec = (long)(wait_ms % 1000) * 1000000L;
            timeout = &duration;
        }
        int ready = kevent(queue, &change, 1, &event, 1, timeout);
        int error = ready < 0 ? errno : 0;
        close(queue);
        if (ready > 0) return KORAL_SOCK_READY;
        if (ready == 0) return KORAL_SOCK_TIMEOUT;
        __koral_errno_record_error(error);
        return -1;
#endif
    }
    KoralPollFd* fds = (KoralPollFd*)calloc(count, sizeof(KoralPollFd));
    if (fds == NULL) {
        __koral_io_record_wait_failure(sources[0], 1);
        return -1;
    }
    for (uint32_t i = 0; i < count; i++) {
        fds[i].fd = KORAL_FDCAST(sources[i]->fd);
        fds[i].events = (interests[i] & KORAL_IO_WRITE)
                            ? KORAL_POLL_WRITE
                            : KORAL_POLL_READ;
    }
    int32_t wait_ms = timeout_ms < 0
                          ? -1
                          : (timeout_ms > 0x7FFFFFFFLL
                                 ? 0x7FFFFFFF
                                 : (int32_t)timeout_ms);
    int32_t ready = koral_poll_wait(fds, count, wait_ms);
    free(fds);
    if (ready == 0) {
        return KORAL_SOCK_TIMEOUT;
    }
    return ready > 0 ? KORAL_SOCK_READY : -1;
}

// Register one waiter with one or more sources. A shared waiter wins exactly
// once across all source queues, then the owner removes its still-queued
// siblings before freeing the waiter.
static int32_t __koral_io_wait_sources(__koral_SockEntry* const* sources,
                                       const uint32_t* interests,
                                       uint32_t count, int64_t timeout_ms) {
    if (count == 0) {
        return KORAL_SOCK_READY;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Group* group = (__koral_Group*)self->home;
    if (group == NULL) {
        return __koral_io_bound_wait(sources, interests, count, timeout_ms);
    }

    KoralIoWaitPrep* prep =
        (KoralIoWaitPrep*)calloc(count, sizeof(KoralIoWaitPrep));
    if (prep == NULL) {
        __koral_io_record_wait_failure(sources[0], 1);
        return -1;
    }
#if defined(_WIN32) || defined(_WIN64)
    if (__koral_poller_ensure(group) == NULL) {
        free(prep);
        return -1;
    }
#endif
    __koral_Waiter* waiter = __koral_waiter_new(self, timeout_ms >= 0);
    int32_t backend_failed = 0;
    for (uint32_t i = 0; i < count; i++) {
        prep[i].source = sources[i];
        prep[i].interest = interests[i];
        prep[i].node.group = group;
        prep[i].node.waiter = waiter;
        __koral_wp_lock(&g_iotab_sync);
        if (sources[i]->closed) {
            __koral_wp_unlock(&g_iotab_sync);
            __koral_io_record_wait_failure(sources[i], 0);
            backend_failed = KORAL_SOCK_CLOSED;
            break;
        }
        KoralPollRegistration* reg =
            __koral_io_registration_locked(sources[i], group);
        prep[i].registration = reg;
        prep[i].node.registration = reg;
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_registration_ref(reg);
#endif
        waiter->refs++;
        __koral_io_wq_push((interests[i] & KORAL_IO_WRITE)
                               ? &reg->write_q
                               : &reg->read_q,
                           &prep[i].node);
        reg->desired = __koral_io_registration_desired(reg);
        __koral_wp_unlock(&g_iotab_sync);
        if (__koral_poller_activate(reg) != 0) {
            backend_failed = -1;
            break;
        }
#if defined(_WIN32) || defined(_WIN64)
        // Registering a WSAEVENT is edge-oriented relative to the operation
        // that preceded it. Re-probe after activation so a socket that became
        // ready between the failed send/recv and WSAEventSelect cannot strand
        // the waiter until an unrelated event arrives.
        if (sources[i]->kind == KORAL_IO_SOURCE_SOCKET) {
            KoralPollFd probe;
            memset(&probe, 0, sizeof(probe));
            probe.fd = KORAL_FDCAST(sources[i]->fd);
            if (interests[i] & KORAL_IO_READ) probe.events |= KORAL_POLL_READ;
            if (interests[i] & KORAL_IO_WRITE) probe.events |= KORAL_POLL_WRITE;
            int32_t ready = koral_poll_wait(&probe, 1, 0);
            if (ready > 0) {
                (void)__koral_waiter_claim_locked(waiter, KORAL_SOCK_READY);
            } else if (ready < 0 && !KORAL_EINTR(errno)) {
                backend_failed = -1;
            }
        }
#endif
    }

    if (backend_failed == 0 && timeout_ms >= 0) {
        __koral_timer_push(waiter, __koral_now_ms() + (uint64_t)timeout_ms);
    }
    if (backend_failed != 0) {
        if (backend_failed == KORAL_SOCK_CLOSED) {
            (void)__koral_waiter_claim_locked(
                waiter, KORAL_SOCK_CLOSED);
        } else {
            (void)__koral_waiter_claim_locked(
                waiter, KORAL_SOCK_CLOSED);
        }
    }

    if (backend_failed == 0) {
        __koral_waiter_wait_claimed(waiter);
    }
    uint32_t outcome =
        __atomic_load_n(&waiter->outcome, __ATOMIC_ACQUIRE);

    for (uint32_t i = 0; i < count; i++) {
        KoralPollRegistration* reg = prep[i].registration;
        if (reg == NULL) {
            continue;
        }
        __koral_wp_lock(&g_iotab_sync);
        if (prep[i].node.queued) {
            __koral_io_wq_remove((prep[i].interest & KORAL_IO_WRITE)
                                     ? &reg->write_q
                                     : &reg->read_q,
                                 &prep[i].node);
            __koral_waiter_unref(waiter);
        }
        reg->desired = __koral_io_registration_desired(reg);
        __koral_wp_unlock(&g_iotab_sync);
    }
    for (uint32_t i = 0; i < count; i++) {
        KoralPollRegistration* reg = prep[i].registration;
        if (reg == NULL) {
            continue;
        }
        int already_released = 0;
        for (uint32_t j = 0; j < i; j++) {
            if (prep[j].registration == reg) {
                already_released = 1;
                break;
            }
        }
        if (!already_released) {
            __koral_io_registration_release(reg);
        }
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_registration_unref(reg);
#endif
    }
    __koral_waiter_unref(waiter);
    free(prep);

    if (backend_failed == -1) {
        return -1;
    }
    if (outcome == 1) return KORAL_SOCK_READY;
    if (outcome == 2) return KORAL_SOCK_TIMEOUT;
    __koral_io_record_wait_failure(sources[0], 0);
    return KORAL_SOCK_CLOSED;
}

static int32_t __koral_sock_park(__koral_SockEntry* e, int32_t want_write,
                                 int64_t timeout_ms) {
    __koral_SockEntry* source = e;
    uint32_t interest = want_write ? KORAL_IO_WRITE : KORAL_IO_READ;
    return __koral_io_wait_sources(&source, &interest, 1, timeout_ms);
}

static int32_t __koral_io_close_source(int64_t id, int32_t kind) {
    __koral_wp_lock(&g_iotab_sync);
    __koral_SockEntry* source = __koral_io_find_locked(id, kind);
    if (source == NULL) {
        __koral_wp_unlock(&g_iotab_sync);
        if (kind == KORAL_IO_SOURCE_SOCKET) {
            return __koral_raw_socket_close(id);
        }
        if (kind == KORAL_IO_SOURCE_PROCESS) {
            return 0;
        }
#if defined(_WIN32) || defined(_WIN64)
        return _close((int)id);
#else
        return close((int)id);
#endif
    }
    __atomic_store_n(&source->closed, 1u, __ATOMIC_RELEASE);
    for (KoralPollRegistration* reg = source->registrations;
         reg != NULL; reg = reg->next_source) {
        for (int32_t dir = 0; dir < 2; dir++) {
            KoralIoWaitQueue* q = dir ? &reg->write_q : &reg->read_q;
            for (;;) {
                KoralIoWaitNode* node = __koral_io_wq_pop(q);
                if (node == NULL) {
                    break;
                }
                __koral_Waiter* waiter = node->waiter;
                __koral_VtCtx* vt = waiter->vt;
                int32_t claimed = __koral_waiter_claim_locked(
                    waiter, KORAL_SOCK_CLOSED);
                __koral_waiter_unref(waiter);
                if (claimed) {
                    __koral_vt_unpark_io(vt);
                }
            }
        }
    }
    int32_t dispose =
        source->refs == 0 && source->registrations == NULL;
    int32_t retire_idle =
        source->refs == 0 && source->registrations != NULL &&
        source->cleanup_running == 0;
    if (retire_idle) {
        source->cleanup_running = 1;
#if defined(_WIN32) || defined(_WIN64)
        source->refs++;
#endif
    }
    if (dispose) {
        __koral_io_unlink_locked(source);
    }
    __koral_wp_unlock(&g_iotab_sync);
#if defined(_WIN32) || defined(_WIN64)
    if (kind == KORAL_IO_SOURCE_PIPE) {
        intptr_t raw = _get_osfhandle((int)id);
        if (raw != -1) {
            (void)CancelIoEx((HANDLE)raw, NULL);
        }
    }
    if (retire_idle) {
        __koral_io_close_idle_registrations(source);
        return 0;
    }
#endif
    if (dispose) {
        (void)__koral_io_mark_native_close_locked(source);
        __koral_io_close_native(source);
        free(source);
    }
    return 0;
}

static void __koral_sock_reactor_ensure(void) {
    // Kept as a call-site compatibility shim: pollers are created by the
    // group on first registration, never by a service thread.
}

static int __koral_pipe_set_nonblock(int32_t fd) {
#if defined(_WIN32) || defined(_WIN64)
    (void)fd;
    return 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0
               ? 0
               : -1;
#endif
}

#if defined(_WIN32) || defined(_WIN64)
static int64_t __koral_win_pipe_io(int32_t fd, uint8_t* buffer,
                                   uint64_t count, int32_t writing,
                                   int64_t timeout_ms) {
    if (count > 0xFFFFFFFFULL) {
        count = 0xFFFFFFFFULL;
    }
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_PIPE);
    if (source == NULL) {
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_record_error(ERROR_INVALID_HANDLE);
#endif
        return -1;
    }
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) {
        __koral_win_record_error(ERROR_INVALID_HANDLE);
        __koral_io_drop(source);
        return -1;
    }
    HANDLE handle = (HANDLE)raw;
    if (!writing && GetFileType(handle) == FILE_TYPE_PIPE) {
        uint64_t deadline = timeout_ms < 0
            ? UINT64_MAX
            : __koral_now_ms() + (uint64_t)timeout_ms;
        for (;;) {
            DWORD available = 0;
            DWORD pipe_bytes_left = 0;
            BOOL peeked = PeekNamedPipe(
                handle, NULL, 0, NULL, &available, &pipe_bytes_left);
            if (!peeked) {
                DWORD error = GetLastError();
                __koral_io_drop(source);
                if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA ||
                    error == ERROR_PIPE_NOT_CONNECTED) {
                    return 0;
                }
                __koral_win_record_error(error);
                return -1;
            }
            if (available != 0) {
                DWORD wanted = (DWORD)(count < available ? count : available);
                DWORD transferred = 0;
                BOOL completed =
                    ReadFile(handle, buffer, wanted, &transferred, NULL);
                __koral_io_drop(source);
                if (completed) {
                    return (int64_t)transferred;
                }
                DWORD error = GetLastError();
                if (error == ERROR_BROKEN_PIPE ||
                    error == ERROR_HANDLE_EOF) {
                    return 0;
                }
                __koral_win_record_error(error);
                return -1;
            }

            uint64_t now = __koral_now_ms();
            if (deadline != UINT64_MAX && now >= deadline) {
                __koral_io_drop(source);
                errno = KORAL_ETIMEDOUT;
                return -2;
            }
            uint64_t remaining = deadline == UINT64_MAX
                ? 5
                : deadline - now;
            int64_t poll_ms = (int64_t)(remaining < 5 ? remaining : 5);
            HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
            if (event == NULL) {
                __koral_win_record_error(GetLastError());
                __koral_io_drop(source);
                return -1;
            }
            int32_t wait = __koral_win_wait_handle(event, poll_ms);
            CloseHandle(event);
            if (wait == KORAL_SOCK_READY) {
                continue;
            }
            if (wait == KORAL_SOCK_TIMEOUT) {
                continue;
            }
            __koral_io_drop(source);
            return -1;
        }
    }
    HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (event == NULL) {
        __koral_win_record_error(GetLastError());
        __koral_io_drop(source);
        return -1;
    }
    OVERLAPPED overlapped;
    memset(&overlapped, 0, sizeof(overlapped));
    overlapped.hEvent = event;
    DWORD transferred = 0;
    BOOL completed = writing
        ? WriteFile(handle, buffer, (DWORD)count, &transferred, &overlapped)
        : ReadFile(handle, buffer, (DWORD)count, &transferred, &overlapped);
    if (!completed && GetLastError() != ERROR_IO_PENDING) {
        DWORD error = GetLastError();
        CloseHandle(event);
        __koral_io_drop(source);
        if (!writing && (error == ERROR_BROKEN_PIPE ||
                         error == ERROR_HANDLE_EOF)) {
            return 0;
        }
        __koral_win_record_error(error);
        return -1;
    }
    if (!completed) {
        int32_t wait = __koral_win_wait_handle(event, timeout_ms);
        if (wait != KORAL_SOCK_READY) {
            (void)CancelIoEx(handle, &overlapped);
            // Cancellation completion is another IOCP-backed wait; never use
            // GetOverlappedResult(bWait=TRUE) on a group's carrier.
            if (__koral_win_wait_handle(event, -1) != KORAL_SOCK_READY) {
                CloseHandle(event);
                __koral_io_drop(source);
                __koral_win_record_error(ERROR_INVALID_HANDLE);
                return -1;
            }
            BOOL cancelled_completed = GetOverlappedResult(
                handle, &overlapped, &transferred, FALSE);
            CloseHandle(event);
            __koral_io_drop(source);
            if (cancelled_completed) {
                return (int64_t)transferred;
            }
            if (wait == KORAL_SOCK_TIMEOUT) {
                errno = KORAL_ETIMEDOUT;
                return -2;
            }
            errno = EBADF;
            return -1;
        }
        if (!GetOverlappedResult(
                handle, &overlapped, &transferred, FALSE)) {
            DWORD error = GetLastError();
            CloseHandle(event);
            int32_t closed =
                __atomic_load_n(&source->closed, __ATOMIC_ACQUIRE);
            __koral_io_drop(source);
            if (!writing && (error == ERROR_BROKEN_PIPE ||
                             error == ERROR_HANDLE_EOF)) {
                return 0;
            }
            if (closed) {
                __koral_win_record_error(ERROR_INVALID_HANDLE);
            } else {
                __koral_win_record_error(error);
            }
            return -1;
        }
    }
    CloseHandle(event);
    __koral_io_drop(source);
    return (int64_t)transferred;
}
#endif

int64_t __koral_io_pipe_read_timed(
    int32_t fd, uint8_t* buf, uint64_t count, int64_t timeout_ms) {
    if (count == 0) return 0;
#if defined(_WIN32) || defined(_WIN64)
    return __koral_win_pipe_io(fd, buf, count, 0, timeout_ms);
#else
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_PIPE);
    if (source == NULL) {
        __koral_errno_record_error(EBADF);
        return -1;
    }
    if (__koral_pipe_set_nonblock(fd) != 0) {
        int error = errno;
        __koral_io_drop(source);
        __koral_errno_record_error(error);
        return -1;
    }
    int64_t result = -1;
    for (;;) {
        ssize_t read_result = read(fd, buf, (size_t)count);
        if (read_result >= 0) {
            result = (int64_t)read_result;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            break;
        }
        int32_t wait = __koral_sock_park(source, 0, timeout_ms);
        if (wait == KORAL_SOCK_TIMEOUT) {
            errno = KORAL_ETIMEDOUT;
            result = -2;
            break;
        }
        if (wait != KORAL_SOCK_READY) {
            errno = EBADF;
            break;
        }
    }
    int pipe_result_errno = result < 0 ? errno : 0;
    __koral_io_drop(source);
    if (result < 0) __koral_errno_record_error(pipe_result_errno);
    return result;
#endif
}

int64_t __koral_io_pipe_read(int32_t fd, uint8_t* buf,
                                    uint64_t count) {
    return __koral_io_pipe_read_timed(fd, buf, count, -1);
}

int64_t __koral_io_pipe_write(int32_t fd, const uint8_t* buf,
                                     uint64_t count) {
    if (count == 0) return 0;
#if defined(_WIN32) || defined(_WIN64)
    return __koral_win_pipe_io(fd, (uint8_t*)buf, count, 1, -1);
#else
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_PIPE);
    if (source == NULL) {
        __koral_errno_record_error(EBADF);
        return -1;
    }
    if (__koral_pipe_set_nonblock(fd) != 0) {
        int error = errno;
        __koral_io_drop(source);
        __koral_errno_record_error(error);
        return -1;
    }
    int64_t result = -1;
    for (;;) {
        ssize_t write_result = write(fd, buf, (size_t)count);
        if (write_result >= 0) {
            result = (int64_t)write_result;
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            break;
        }
        if (__koral_sock_park(
                source, 1, -1) != KORAL_SOCK_READY) {
            errno = EBADF;
            break;
        }
    }
    int pipe_result_errno = result < 0 ? errno : 0;
    __koral_io_drop(source);
    if (result < 0) __koral_errno_record_error(pipe_result_errno);
    return result;
#endif
}

int32_t __koral_io_pipe_close(int32_t fd) {
    return __koral_io_close_source(
        (int64_t)fd, KORAL_IO_SOURCE_PIPE);
}

static __koral_SockEntry* __koral_process_poll_source(uint32_t pid) {
    __koral_SockEntry* source =
        __koral_io_hold((int64_t)pid, KORAL_IO_SOURCE_PROCESS);
    if (source == NULL) {
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_record_error(ERROR_INVALID_HANDLE);
#else
        __koral_errno_record_error(EBADF);
#endif
        return NULL;
    }
#if defined(_WIN32) || defined(_WIN64)
    __koral_wp_lock(&g_iotab_sync);
    if (source->wait_handle == NULL) {
        HANDLE handle = __koral_process_handle_duplicate((DWORD)pid);
        if (handle == NULL) {
            handle = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
        }
        if (handle == NULL) {
            DWORD error = GetLastError();
            __koral_wp_unlock(&g_iotab_sync);
            __koral_win_record_error(error);
            __koral_io_drop(source);
            return NULL;
        }
        source->wait_handle = handle;
    }
    __koral_wp_unlock(&g_iotab_sync);
#elif defined(__linux__)
    __koral_wp_lock(&g_iotab_sync);
    if (source->pidfd < 0) {
        __koral_wp_unlock(&g_iotab_sync);
#ifdef SYS_pidfd_open
        int pidfd = (int)syscall(SYS_pidfd_open, (pid_t)pid, 0);
#else
        int pidfd = -1;
        errno = ENOSYS;
#endif
        if (pidfd < 0) {
            __koral_errno_record_error(errno);
            __koral_io_drop(source);
            return NULL;
        }
        __koral_wp_lock(&g_iotab_sync);
        if (source->pidfd < 0) {
            source->pidfd = pidfd;
        } else {
            close(pidfd);
        }
    }
    __koral_wp_unlock(&g_iotab_sync);
#endif
    return source;
}

static int32_t __koral_process_poll_now(uint32_t pid) {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE handle = __koral_process_handle_duplicate((DWORD)pid);
    int opened_here = handle != NULL;
    if (handle == NULL) {
        handle = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
        opened_here = handle != NULL;
    }
    if (handle == NULL) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    DWORD result = WaitForSingleObject(handle, 0);
    if (opened_here) {
        CloseHandle(handle);
    }
    if (result == WAIT_OBJECT_0) return 1;
    if (result == WAIT_TIMEOUT) return 0;
    __koral_win_record_error(GetLastError());
    return -1;
#else
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    for (;;) {
        int rc = waitid(
            P_PID, (id_t)pid, &info, WEXITED | WNOWAIT | WNOHANG);
        if (rc == 0) {
            return info.si_pid != 0 ? 1 : 0;
        }
        if (errno == EINTR) continue;
        if (errno == ECHILD) return 1;
        __koral_errno_record_error(errno);
        return -1;
    }
#endif
}

int32_t __koral_process_wait(uint32_t pid, int64_t timeout_ms) {
    for (;;) {
        int32_t probe = __koral_process_poll_now(pid);
        if (probe != 0) {
            return probe;
        }
        __koral_SockEntry* source = __koral_process_poll_source(pid);
        if (source == NULL) {
#if defined(__linux__)
            if (errno == ESRCH) {
                __koral_clear_error_snapshots();
                return 1;
            }
#endif
            return -1;
        }
        uint32_t interest = KORAL_IO_READ;
        int32_t waited = __koral_io_wait_sources(
            &source, &interest, 1, timeout_ms);
        int wait_errno = errno;
        __koral_io_drop(source);
        if (waited == KORAL_SOCK_READY) {
            continue;
        }
        // A short-lived child can exit between the poll_now probe and a
        // backend registration. On macOS, adding EVFILT_PROC after NOTE_EXIT
        // has already become observable returns ESRCH. Re-probe without
        // consuming the wait record so the caller can still perform the
        // locked wait4/waitpid. The same final probe also resolves an exit
        // that races the timeout boundary.
        probe = __koral_process_poll_now(pid);
        if (probe == 1) {
            return 1;
        }
        // Darwin/BSD can report ESRCH from EVFILT_PROC during the exit
        // transition while waitid(WNOWAIT) still reports the child as
        // running. Re-entering the registration loop observes the exit once
        // the kernel finishes publishing it. The cooperative yield keeps the
        // carrier moving while the short transition settles.
        if (probe == 0 && wait_errno == ESRCH &&
            waited != KORAL_SOCK_TIMEOUT) {
            __koral_thread_yield();
            continue;
        }
        if (waited == KORAL_SOCK_TIMEOUT) return 0;
#if !defined(_WIN32) && !defined(_WIN64)
        __koral_errno_record_error(wait_errno);
#endif
#if defined(_WIN32) || defined(_WIN64)
        if (__koral_system_error_latest_domain()
                == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_win_record_error(ERROR_INVALID_HANDLE);
        }
#endif
        return -1;
    }
}

int32_t __koral_process_release_poll_source(uint32_t pid) {
    return __koral_io_close_source(
        (int64_t)pid, KORAL_IO_SOURCE_PROCESS);
}

#if defined(__linux__)
int64_t __koral_eventfd_create(uint64_t initial, int32_t flags) {
    int fd = eventfd(initial, flags | EFD_NONBLOCK | EFD_CLOEXEC);
    return fd >= 0 ? (int64_t)fd : -1;
}

int64_t __koral_eventfd_read(int64_t fd, uint64_t* value) {
    if (value == NULL) {
        errno = EINVAL;
        return -1;
    }
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_FD);
    if (source == NULL) return -1;
    int64_t result = -1;
    for (;;) {
        ssize_t n = read((int)fd, value, sizeof(*value));
        if (n == (ssize_t)sizeof(*value)) {
            result = (int64_t)n;
            break;
        }
        if (n >= 0) {
            errno = EIO;
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN) break;
        int32_t wait = __koral_sock_park(source, 0, -1);
        if (wait != KORAL_SOCK_READY) {
            errno = EBADF;
            break;
        }
    }
    __koral_io_drop(source);
    return result;
}

int64_t __koral_eventfd_write(int64_t fd, uint64_t value) {
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_FD);
    if (source == NULL) return -1;
    int64_t result = -1;
    for (;;) {
        ssize_t n = write((int)fd, &value, sizeof(value));
        if (n == (ssize_t)sizeof(value)) {
            result = (int64_t)n;
            break;
        }
        if (n >= 0) {
            errno = EIO;
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN) break;
        int32_t wait = __koral_sock_park(source, 1, -1);
        if (wait != KORAL_SOCK_READY) {
            errno = EBADF;
            break;
        }
    }
    __koral_io_drop(source);
    return result;
}

int32_t __koral_eventfd_close(int64_t fd) {
    return __koral_io_close_source(fd, KORAL_IO_SOURCE_FD);
}

int64_t __koral_inotify_init(int32_t flags) {
    int fd = inotify_init1(flags | IN_NONBLOCK | IN_CLOEXEC);
    return fd >= 0 ? (int64_t)fd : -1;
}

int32_t __koral_inotify_add_watch(
    int64_t fd, const uint8_t* path, uint32_t mask) {
    return inotify_add_watch((int)fd, (const char*)path, mask);
}

int32_t __koral_inotify_rm_watch(int64_t fd, int32_t watch) {
    return inotify_rm_watch((int)fd, watch);
}

int64_t __koral_inotify_read(
    int64_t fd, uint8_t* buffer, uint64_t capacity) {
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_FD);
    if (source == NULL) return -1;
    int64_t result = -1;
    for (;;) {
        ssize_t n = read((int)fd, buffer, (size_t)capacity);
        if (n >= 0) {
            result = (int64_t)n;
            break;
        }
        if (errno == EINTR) continue;
        if (errno != EWOULDBLOCK && errno != EAGAIN) break;
        int32_t wait = __koral_sock_park(source, 0, -1);
        if (wait != KORAL_SOCK_READY) {
            errno = EBADF;
            break;
        }
    }
    __koral_io_drop(source);
    return result;
}

int32_t __koral_inotify_close(int64_t fd) {
    return __koral_io_close_source(fd, KORAL_IO_SOURCE_FD);
}

int64_t __koral_pidfd_open(uint32_t pid, int32_t flags) {
#ifdef SYS_pidfd_open
    int fd = (int)syscall(SYS_pidfd_open, (pid_t)pid, flags);
    return fd >= 0 ? (int64_t)fd : -1;
#else
    (void)pid; (void)flags;
    errno = ENOSYS;
    return -1;
#endif
}

int32_t __koral_pidfd_wait(int64_t fd, int64_t timeout_ms) {
    __koral_SockEntry* source =
        __koral_io_hold(fd, KORAL_IO_SOURCE_FD);
    if (source == NULL) return -1;
    struct pollfd probe;
    probe.fd = (int)fd;
    probe.events = POLLIN;
    probe.revents = 0;
    int32_t result = poll(&probe, 1, 0);
    if (result > 0) {
        __koral_io_drop(source);
        return 1;
    }
    if (result < 0) {
        __koral_io_drop(source);
        return -1;
    }
    int32_t wait = __koral_sock_park(source, 0, timeout_ms);
    __koral_io_drop(source);
    return wait == KORAL_SOCK_READY ? 1
         : wait == KORAL_SOCK_TIMEOUT ? 0 : -1;
}

int32_t __koral_pidfd_close(int64_t fd) {
    return __koral_io_close_source(fd, KORAL_IO_SOURCE_FD);
}
#else
int64_t __koral_eventfd_create(uint64_t initial, int32_t flags) {
    (void)initial; (void)flags; errno = ENOSYS; return -1;
}
int64_t __koral_eventfd_read(int64_t fd, uint64_t* value) {
    (void)fd; (void)value; errno = ENOSYS; return -1;
}
int64_t __koral_eventfd_write(int64_t fd, uint64_t value) {
    (void)fd; (void)value; errno = ENOSYS; return -1;
}
int32_t __koral_eventfd_close(int64_t fd) {
    (void)fd; errno = ENOSYS; return -1;
}
int64_t __koral_inotify_init(int32_t flags) {
    (void)flags; errno = ENOSYS; return -1;
}
int32_t __koral_inotify_add_watch(
    int64_t fd, const uint8_t* path, uint32_t mask) {
    (void)fd; (void)path; (void)mask; errno = ENOSYS; return -1;
}
int32_t __koral_inotify_rm_watch(int64_t fd, int32_t watch) {
    (void)fd; (void)watch; errno = ENOSYS; return -1;
}
int64_t __koral_inotify_read(
    int64_t fd, uint8_t* buffer, uint64_t capacity) {
    (void)fd; (void)buffer; (void)capacity; errno = ENOSYS; return -1;
}
int32_t __koral_inotify_close(int64_t fd) {
    (void)fd; errno = ENOSYS; return -1;
}
int64_t __koral_pidfd_open(uint32_t pid, int32_t flags) {
    (void)pid; (void)flags; errno = ENOSYS; return -1;
}
int32_t __koral_pidfd_wait(int64_t fd, int64_t timeout_ms) {
    (void)fd; (void)timeout_ms; errno = ENOSYS; return -1;
}
int32_t __koral_pidfd_close(int64_t fd) {
    (void)fd; errno = ENOSYS; return -1;
}
#endif

static void __koral_io_deliver(KoralPollRegistration* reg, uint32_t events);

static void __koral_io_deliver_queue(KoralIoWaitQueue* q) {
    KoralIoWaitNode* node = NULL;
    for (;;) {
        node = __koral_io_wq_pop(q);
        if (node == NULL) {
            return;
        }
        __koral_Waiter* waiter = node->waiter;
        __koral_VtCtx* vt = waiter->vt;
        int32_t claimed =
            __koral_waiter_claim_locked(waiter, KORAL_SOCK_READY);
        __koral_waiter_unref(waiter);
        if (claimed) {
            __koral_vt_unpark_io(vt);
            return;
        }
    }
}

static void __koral_io_deliver(KoralPollRegistration* reg, uint32_t events) {
    if (reg == NULL) {
        return;
    }
    __koral_wp_lock(&g_iotab_sync);
    if (events & KORAL_IO_READ) {
        __koral_io_deliver_queue(&reg->read_q);
    }
    if (events & KORAL_IO_WRITE) {
        __koral_io_deliver_queue(&reg->write_q);
    }
    __koral_wp_unlock(&g_iotab_sync);
}

static KoralGroupPoller* __koral_poller_ensure(__koral_Group* group) {
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(&group->poller, __ATOMIC_ACQUIRE);
    if (poller != NULL) {
        return poller;
    }
    if (__atomic_load_n(&group->poller_failed, __ATOMIC_ACQUIRE) != 0) {
        return NULL;
    }
    poller = (KoralGroupPoller*)calloc(1, sizeof(*poller));
    if (poller == NULL) {
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
#else
        __koral_errno_record_error(ENOMEM);
#endif
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
    poller->group = group;
    __koral_wp_init(&poller->registrations_sync);
#if defined(_WIN32) || defined(_WIN64)
    poller->completion_port =
        CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
    if (poller->completion_port == NULL) {
        __koral_win_record_error(GetLastError());
        free(poller);
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
#elif defined(__linux__)
    poller->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    poller->kick_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (poller->epoll_fd < 0 || poller->kick_fd < 0) {
        int saved = errno;
        if (poller->epoll_fd >= 0) close(poller->epoll_fd);
        if (poller->kick_fd >= 0) close(poller->kick_fd);
        free(poller);
        __koral_errno_record_error(saved);
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
    struct epoll_event kick;
    memset(&kick, 0, sizeof(kick));
    kick.events = EPOLLIN;
    kick.data.ptr = NULL;
    if (epoll_ctl(poller->epoll_fd, EPOLL_CTL_ADD,
                  poller->kick_fd, &kick) != 0) {
        int saved = errno;
        close(poller->epoll_fd);
        close(poller->kick_fd);
        free(poller);
        __koral_errno_record_error(saved);
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
    poller->kqueue_fd = kqueue();
    if (poller->kqueue_fd < 0) {
        int saved = errno;
        free(poller);
        __koral_errno_record_error(saved);
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
    struct kevent kick;
    EV_SET(&kick, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(poller->kqueue_fd, &kick, 1, NULL, 0, NULL) != 0) {
        int saved = errno;
        close(poller->kqueue_fd);
        free(poller);
        __koral_errno_record_error(saved);
        __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
        return NULL;
    }
#else
    __koral_errno_record_error(ENOSYS);
    free(poller);
    __atomic_store_n(&group->poller_failed, 1u, __ATOMIC_RELEASE);
    return NULL;
#endif
    void* expected = NULL;
    if (!__atomic_compare_exchange_n(&group->poller, &expected, poller, 0,
                                     __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
#if defined(_WIN32) || defined(_WIN64)
        CloseHandle(poller->completion_port);
#elif defined(__linux__)
        close(poller->epoll_fd);
        close(poller->kick_fd);
#else
        close(poller->kqueue_fd);
#endif
        free(poller);
        return (KoralGroupPoller*)expected;
    }
    return poller;
}

static void __koral_poller_link_registration(KoralGroupPoller* poller,
                                             KoralPollRegistration* reg) {
    __koral_wp_lock(&poller->registrations_sync);
    if (reg->group_linked) {
        __koral_wp_unlock(&poller->registrations_sync);
        return;
    }
    reg->next_group = poller->registrations;
    poller->registrations = reg;
    reg->group_linked = 1;
    __koral_wp_unlock(&poller->registrations_sync);
}

#if defined(_WIN32) || defined(_WIN64)
typedef struct {
    uint32_t completion_kind;
    __koral_Group* group;
    __koral_Waiter* waiter;
    HANDLE wait_handle;
    volatile LONG state;  // 0 active, 1 posted, 2 cancelled, 3 consumed
    volatile LONG refs;   // owner + wait registration + queued completion
} KoralWinAsyncWait;

typedef struct {
    uint32_t completion_kind;
    __koral_VtCtx* vt;
} KoralWinIoCompletion;

static void __koral_win_async_wait_release(KoralWinAsyncWait* wait) {
    if (InterlockedDecrement(&wait->refs) == 0) {
        free(wait);
    }
}

static void __koral_win_async_wait_complete(KoralWinAsyncWait* wait) {
    if (InterlockedCompareExchange(&wait->state, 3, 1) == 1) {
        __koral_Waiter* waiter = wait->waiter;
        __koral_VtCtx* vt = waiter->vt;
        int32_t claimed =
            __koral_waiter_claim_locked(waiter, KORAL_SOCK_READY);
        __koral_waiter_unref(waiter);
        if (claimed) {
            __koral_vt_unpark_io(vt);
        }
    }
    __koral_win_async_wait_release(wait);  // queued-completion ref
}

static VOID CALLBACK __koral_win_async_wait_callback(
    PVOID context, BOOLEAN timed_out) {
    KoralWinAsyncWait* wait = (KoralWinAsyncWait*)context;
    if (!timed_out &&
        InterlockedCompareExchange(&wait->state, 1, 0) == 0) {
        InterlockedIncrement(&wait->refs);  // queued-completion ref
        KoralGroupPoller* poller =
            (KoralGroupPoller*)__atomic_load_n(
                &wait->group->poller, __ATOMIC_ACQUIRE);
        if (poller == NULL ||
            !PostQueuedCompletionStatus(
                poller->completion_port, 0,
                (ULONG_PTR)wait, NULL)) {
            InterlockedCompareExchange(&wait->state, 2, 1);
            __koral_waiter_unref(wait->waiter);
            __koral_win_async_wait_release(wait);
        }
    }
    __koral_win_async_wait_release(wait);  // wait-registration ref
}

static void __koral_win_io_dispatch_queue(KoralIoWaitQueue* q) {
    __koral_VtCtx* vt = NULL;
    __koral_Group* group = NULL;
    __koral_wp_lock(&g_iotab_sync);
    for (;;) {
        KoralIoWaitNode* node = __koral_io_wq_pop(q);
        if (node == NULL) {
            break;
        }
        __koral_Waiter* waiter = node->waiter;
        int32_t claimed =
            __koral_waiter_claim_locked(waiter, KORAL_SOCK_READY);
        __koral_waiter_unref(waiter);
        if (claimed) {
            vt = waiter->vt;
            group = node->group;
            break;
        }
    }
    __koral_wp_unlock(&g_iotab_sync);
    if (vt == NULL) {
        return;
    }

    KoralWinIoCompletion* completion =
        (KoralWinIoCompletion*)calloc(1, sizeof(*completion));
    if (completion != NULL) {
        completion->completion_kind = 3;
        completion->vt = vt;
        KoralGroupPoller* poller =
            (KoralGroupPoller*)__atomic_load_n(
                &group->poller, __ATOMIC_ACQUIRE);
        if (poller != NULL &&
            PostQueuedCompletionStatus(
                poller->completion_port, 0,
                (ULONG_PTR)completion, NULL)) {
            return;
        }
        free(completion);
    }
    __koral_vt_unpark_io(vt);
}

static VOID CALLBACK __koral_win_poller_wait_callback(
    PVOID context, BOOLEAN timed_out) {
    (void)timed_out;
    KoralPollRegistration* reg = (KoralPollRegistration*)context;
    uint32_t events = 0;
    if (reg->source->kind == KORAL_IO_SOURCE_SOCKET) {
        WSANETWORKEVENTS network_events;
        memset(&network_events, 0, sizeof(network_events));
        if (WSAEnumNetworkEvents((SOCKET)reg->source->fd,
                                 reg->socket_event, &network_events) != 0) {
            events = reg->desired;
        } else {
            uint32_t network = network_events.lNetworkEvents;
            if (network & (FD_READ | FD_ACCEPT | FD_CLOSE)) {
                events |= KORAL_IO_READ;
            }
            if (network & (FD_WRITE | FD_CONNECT | FD_CLOSE)) {
                events |= KORAL_IO_WRITE;
            }
        }
    } else {
        events = KORAL_IO_READ;
    }
    if (events & KORAL_IO_READ) {
        __koral_win_io_dispatch_queue(&reg->read_q);
    }
    if (events & KORAL_IO_WRITE) {
        __koral_win_io_dispatch_queue(&reg->write_q);
    }
    if (reg->source->kind == KORAL_IO_SOURCE_PROCESS) {
        InterlockedExchange(&reg->wait_finished, 1);
    }
}

#endif

static int __koral_poller_activate(KoralPollRegistration* reg) {
#if !defined(_WIN32) && !defined(_WIN64)
    KoralGroupPoller* poller = __koral_poller_ensure(reg->group);
    if (poller == NULL) {
        if (__koral_system_error_latest_domain()
                == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_io_record_wait_failure(reg->source, 1);
        }
        return -1;
    }
    __koral_poller_link_registration(poller, reg);
#endif
#if defined(_WIN32) || defined(_WIN64)
    __koral_lock_acquire(&reg->backend_sync);
#endif
    uint32_t old_mask = reg->backend_mask;
    uint32_t new_mask = reg->desired;
    if (old_mask == new_mask) {
#if defined(_WIN32) || defined(_WIN64)
        __koral_lock_release(&reg->backend_sync);
#endif
        return 0;
    }
#if defined(_WIN32) || defined(_WIN64)
    if (old_mask != 0 && reg->wait_handle != NULL) {
        int32_t wait_finished =
            reg->source->kind == KORAL_IO_SOURCE_PROCESS &&
            InterlockedCompareExchange(
                &reg->wait_finished, 0, 0) != 0;
        if (!wait_finished) {
            (void)UnregisterWaitEx(reg->wait_handle, INVALID_HANDLE_VALUE);
        }
        reg->wait_handle = NULL;
    }
    if (old_mask != 0 && reg->socket_event != NULL) {
        (void)WSAEventSelect((SOCKET)reg->source->fd, reg->socket_event, 0);
        WSACloseEvent(reg->socket_event);
        reg->socket_event = NULL;
    }
    if (new_mask != 0) {
        InterlockedExchange(&reg->wait_finished, 0);
        HANDLE wait_source = NULL;
        if (reg->source->kind == KORAL_IO_SOURCE_SOCKET) {
            reg->socket_event = WSACreateEvent();
            if (reg->socket_event == WSA_INVALID_EVENT) {
                __koral_winsock_record_error(WSAGetLastError());
                reg->socket_event = NULL;
                goto activate_fail;
            }
            long network = FD_CLOSE;
            if (new_mask & KORAL_IO_READ) {
                network |= FD_READ | FD_ACCEPT;
            }
            if (new_mask & KORAL_IO_WRITE) {
                network |= FD_WRITE | FD_CONNECT;
            }
            if (WSAEventSelect((SOCKET)reg->source->fd,
                               reg->socket_event, network) != 0) {
                DWORD error = WSAGetLastError();
                WSACloseEvent(reg->socket_event);
                reg->socket_event = NULL;
                __koral_winsock_record_error(error);
                goto activate_fail;
            }
            wait_source = (HANDLE)reg->socket_event;
        } else if (reg->source->kind == KORAL_IO_SOURCE_PROCESS) {
            wait_source = reg->source->wait_handle;
        }
        if (wait_source == NULL ||
            !RegisterWaitForSingleObject(
                &reg->wait_handle, wait_source,
                __koral_win_poller_wait_callback, reg,
                INFINITE,
                reg->source->kind == KORAL_IO_SOURCE_PROCESS
                    ? WT_EXECUTEONLYONCE
                    : WT_EXECUTEDEFAULT)) {
            DWORD error = GetLastError();
            if (reg->socket_event != NULL) {
                (void)WSAEventSelect((SOCKET)reg->source->fd,
                                     reg->socket_event, 0);
                WSACloseEvent(reg->socket_event);
                reg->socket_event = NULL;
            }
            __koral_win_record_error(
                error == 0 ? ERROR_INVALID_HANDLE : error);
            goto activate_fail;
        }
    }
#elif defined(__linux__)
    struct epoll_event event;
    memset(&event, 0, sizeof(event));
    event.data.ptr = reg;
    if (new_mask & KORAL_IO_READ) event.events |= EPOLLIN | EPOLLRDHUP;
    if (new_mask & KORAL_IO_WRITE) event.events |= EPOLLOUT;
    event.events |= EPOLLERR | EPOLLHUP;
    int fd = (int)reg->source->fd;
    if (reg->source->kind == KORAL_IO_SOURCE_PROCESS) {
        fd = reg->source->pidfd;
    }
    int operation = old_mask == 0 ? EPOLL_CTL_ADD
                   : new_mask == 0 ? EPOLL_CTL_DEL : EPOLL_CTL_MOD;
    if (new_mask == 0) {
        if (epoll_ctl(poller->epoll_fd, operation, fd, NULL) != 0 &&
            errno != ENOENT && errno != EBADF) {
            __koral_errno_record_error(errno);
            return -1;
        }
    } else if (epoll_ctl(poller->epoll_fd, operation, fd, &event) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
    struct kevent changes[2];
    int change_count = 0;
    if (reg->source->kind == KORAL_IO_SOURCE_PROCESS) {
        if (new_mask == 0) {
            EV_SET(&changes[change_count++], (uintptr_t)reg->source->fd,
                   EVFILT_PROC, EV_DELETE, 0, 0, reg);
        } else {
            EV_SET(&changes[change_count++], (uintptr_t)reg->source->fd,
                   EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
                   NOTE_EXIT, 0, reg);
        }
    } else {
        if ((old_mask ^ new_mask) & KORAL_IO_READ) {
            EV_SET(&changes[change_count++], (uintptr_t)reg->source->fd,
                   EVFILT_READ,
                   (new_mask & KORAL_IO_READ) ? EV_ADD | EV_ENABLE | EV_CLEAR
                                             : EV_DELETE,
                   0, 0, reg);
        }
        if ((old_mask ^ new_mask) & KORAL_IO_WRITE) {
            EV_SET(&changes[change_count++], (uintptr_t)reg->source->fd,
                   EVFILT_WRITE,
                   (new_mask & KORAL_IO_WRITE) ? EV_ADD | EV_ENABLE | EV_CLEAR
                                              : EV_DELETE,
                   0, 0, reg);
        }
    }
    if (change_count > 0 &&
        kevent(poller->kqueue_fd, changes, change_count,
               NULL, 0, NULL) != 0 &&
        !(new_mask == 0 && errno == ENOENT)) {
        __koral_errno_record_error(errno);
        return -1;
    }
#endif
    reg->backend_mask = new_mask;
#if defined(_WIN32) || defined(_WIN64)
    __koral_lock_release(&reg->backend_sync);
    return 0;
activate_fail:
    __koral_lock_release(&reg->backend_sync);
    return -1;
#else
    return 0;
#endif
}

static void __koral_poller_remove(KoralPollRegistration* reg) {
#if defined(_WIN32) || defined(_WIN64)
    reg->desired = 0;
    (void)__koral_poller_activate(reg);
    __koral_win_registration_retire(reg);
    return;
#else
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &reg->group->poller, __ATOMIC_ACQUIRE);
    if (poller != NULL) {
        reg->desired = 0;
        (void)__koral_poller_activate(reg);
    }
    if (poller != NULL) {
        __koral_wp_lock(&poller->registrations_sync);
        if (reg->group_linked) {
            KoralPollRegistration** slot = &poller->registrations;
            while (*slot != NULL && *slot != reg) {
                slot = &(*slot)->next_group;
            }
            if (*slot == reg) {
                *slot = reg->next_group;
            }
            reg->group_linked = 0;
        }
        __koral_wp_unlock(&poller->registrations_sync);
    }
#endif
}

void __koral_group_poller_kick(__koral_Group* group) {
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &group->poller, __ATOMIC_ACQUIRE);
    if (poller == NULL) {
        return;
    }
#if defined(_WIN32) || defined(_WIN64)
    (void)PostQueuedCompletionStatus(
        poller->completion_port, 0, 0, NULL);
#elif defined(__linux__)
    uint64_t one = 1;
    (void)write(poller->kick_fd, &one, sizeof(one));
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
    struct kevent kick;
    EV_SET(&kick, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    (void)kevent(poller->kqueue_fd, &kick, 1, NULL, 0, NULL);
#endif
}

#if defined(_WIN32) || defined(_WIN64)
int32_t __koral_win_wait_handle(HANDLE handle, int64_t timeout_ms) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Group* group = (__koral_Group*)self->home;
    if (group == NULL) {
        DWORD timeout = timeout_ms < 0
                            ? INFINITE
                            : (timeout_ms > 0x7FFFFFFFLL
                                   ? 0x7FFFFFFF
                                   : (DWORD)timeout_ms);
        DWORD result = WaitForSingleObject(handle, timeout);
        if (result == WAIT_OBJECT_0) return KORAL_SOCK_READY;
        if (result == WAIT_TIMEOUT) return KORAL_SOCK_TIMEOUT;
        __koral_win_record_error(GetLastError());
        return -1;
    }
    if (__koral_poller_ensure(group) == NULL) {
        if (__koral_system_error_latest_domain()
                == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_win_record_error(ERROR_GEN_FAILURE);
        }
        return -1;
    }
    KoralWinAsyncWait* wait =
        (KoralWinAsyncWait*)calloc(1, sizeof(*wait));
    if (wait == NULL) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return -1;
    }
    wait->completion_kind = 2;
    wait->group = group;
    wait->waiter = __koral_waiter_new(self, timeout_ms >= 0);
    wait->waiter->refs++;  // the one-shot wait registration
    wait->refs = 2;        // owner + wait registration
    if (!RegisterWaitForSingleObject(
            &wait->wait_handle, handle,
            __koral_win_async_wait_callback, wait,
            INFINITE, WT_EXECUTEONLYONCE)) {
        __koral_win_record_error(GetLastError());
        __koral_waiter_unref(wait->waiter);  // registration
        __koral_waiter_unref(wait->waiter);  // owner
        free(wait);
        return -1;
    }
    if (timeout_ms >= 0) {
        __koral_timer_push(
            wait->waiter, __koral_now_ms() + (uint64_t)timeout_ms);
    }
    __koral_waiter_wait_claimed(wait->waiter);
    (void)UnregisterWaitEx(wait->wait_handle, INVALID_HANDLE_VALUE);
    if (InterlockedCompareExchange(&wait->state, 2, 0) == 0) {
        __koral_waiter_unref(wait->waiter);
        __koral_win_async_wait_release(wait);  // cancelled registration
    }
    uint32_t outcome =
        __atomic_load_n(&wait->waiter->outcome, __ATOMIC_ACQUIRE);
    __koral_waiter_unref(wait->waiter);  // owner
    __koral_win_async_wait_release(wait);
    if (outcome == 1) return KORAL_SOCK_READY;
    if (outcome == 2) return KORAL_SOCK_TIMEOUT;
    __koral_win_record_error(ERROR_INVALID_HANDLE);
    return KORAL_SOCK_CLOSED;
}
#endif

static int32_t __koral_group_poller_wait_once(
    __koral_Group* group, int32_t timeout_ms) {
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &group->poller, __ATOMIC_ACQUIRE);
    if (poller == NULL) {
        return 0;
    }
#if defined(_WIN32) || defined(_WIN64)
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* overlapped = NULL;
        if (GetQueuedCompletionStatus(
                poller->completion_port, &bytes, &key,
                &overlapped,
                timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms)) {
            if (key != 0) {
                uint32_t kind = *(uint32_t*)(uintptr_t)key;
                if (kind == 2) {
                    __koral_win_async_wait_complete(
                        (KoralWinAsyncWait*)(uintptr_t)key);
                } else if (kind == 3) {
                    KoralWinIoCompletion* completion =
                        (KoralWinIoCompletion*)(uintptr_t)key;
                    __koral_vt_unpark_io(completion->vt);
                    free(completion);
                }
            }
            return 1;
        }
        DWORD error = GetLastError();
        if (error == WAIT_TIMEOUT) {
            return 0;
        }
        if (error != ERROR_OPERATION_ABORTED) {
            __koral_win_record_error(error);
            return -1;
        }
    }
#elif defined(__linux__)
    struct epoll_event events[64];
    int n = epoll_wait(poller->epoll_fd, events, 64, timeout_ms);
    if (n < 0) {
        if (errno != EINTR) {
            __koral_record_error_text("epoll_wait failed");
        }
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (events[i].data.ptr == NULL) {
            uint64_t value = 0;
            while (read(poller->kick_fd, &value, sizeof(value)) > 0) {
            }
            continue;
        }
        uint32_t ready = 0;
        if (events[i].events & (EPOLLIN | EPOLLHUP |
                                EPOLLERR | EPOLLRDHUP)) {
            ready |= KORAL_IO_READ;
        }
        if (events[i].events & (EPOLLOUT | EPOLLHUP | EPOLLERR)) {
            ready |= KORAL_IO_WRITE;
        }
        __koral_io_deliver(
            (KoralPollRegistration*)events[i].data.ptr, ready);
    }
    return n;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
    struct kevent events[64];
    struct timespec immediate;
    immediate.tv_sec = 0;
    immediate.tv_nsec = 0;
    struct timespec* wait =
        timeout_ms == 0 ? &immediate : NULL;
    if (timeout_ms > 0) {
        immediate.tv_sec = timeout_ms / 1000;
        immediate.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        wait = &immediate;
    }
    int n = kevent(poller->kqueue_fd, NULL, 0, events, 64, wait);
    if (n < 0) {
        if (errno != EINTR) {
            __koral_record_error_text("kevent failed");
        }
        return -1;
    }
    for (int i = 0; i < n; i++) {
        if (events[i].filter == EVFILT_USER) {
            continue;
        }
        uint32_t ready = 0;
        if (events[i].filter == EVFILT_READ ||
            events[i].filter == EVFILT_PROC ||
            events[i].flags & EV_EOF) {
            ready |= KORAL_IO_READ;
        }
        if (events[i].filter == EVFILT_WRITE ||
            events[i].flags & EV_EOF) {
            ready |= KORAL_IO_WRITE;
        }
        __koral_io_deliver(
            (KoralPollRegistration*)events[i].udata, ready);
    }
    return n;
#endif
}

void __koral_group_poller_wait(__koral_Group* group) {
#if defined(_WIN32) || defined(_WIN64)
    // A posted IOCP wake can fail under transient completion-port quota
    // pressure. A bounded re-check makes that a delayed dispatch rather than
    // pinning the group until an unrelated socket/process event happens.
    (void)__koral_group_poller_wait_once(group, 100);
#else
    (void)__koral_group_poller_wait_once(group, -1);
#endif
}

void __koral_group_poller_poll(__koral_Group* group) {
    (void)__koral_group_poller_wait_once(group, 0);
}

void __koral_group_poller_destroy(__koral_Group* group) {
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &group->poller, __ATOMIC_ACQUIRE);
    if (poller == NULL) {
        return;
    }
    __koral_wp_lock(&poller->registrations_sync);
#if !defined(_WIN32) && !defined(_WIN64)
    KoralPollRegistration* reg = poller->registrations;
    for (KoralPollRegistration* linked = reg;
         linked != NULL; linked = linked->next_group) {
        linked->group_linked = 0;
    }
#endif
    poller->registrations = NULL;
    (void)__atomic_exchange_n(
        &group->poller, NULL, __ATOMIC_ACQ_REL);
    __koral_wp_unlock(&poller->registrations_sync);
#if !defined(_WIN32) && !defined(_WIN64)
    while (reg != NULL) {
        KoralPollRegistration* next = reg->next_group;
        reg->backend_mask = 0;
        reg->group_linked = 0;
        __koral_SockEntry* source = reg->source;
        __koral_wp_lock(&g_iotab_sync);
        KoralPollRegistration** slot = &source->registrations;
        while (*slot != NULL && *slot != reg) {
            slot = &(*slot)->next_source;
        }
        if (*slot == reg) {
            *slot = reg->next_source;
        }
        int32_t dispose_source =
            source->closed && source->refs == 0 &&
            source->registrations == NULL;
        if (dispose_source) {
            __koral_io_unlink_locked(source);
        }
        __koral_wp_unlock(&g_iotab_sync);
        free(reg);
        if (dispose_source) {
            (void)__koral_io_mark_native_close_locked(source);
            __koral_io_close_native(source);
            free(source);
        }
        reg = next;
    }
#endif
#if defined(_WIN32) || defined(_WIN64)
    CloseHandle(poller->completion_port);
#elif defined(__linux__)
    close(poller->epoll_fd);
    close(poller->kick_fd);
#else
    close(poller->kqueue_fd);
#endif
    free(poller);
}

// ---- park-aware public surface (FFI names; contracts unchanged) --------------

int64_t __koral_socket_create(int32_t domain, int32_t type, int32_t protocol) {
    int64_t fd = __koral_raw_socket_create(domain, type, protocol);
    if (fd >= 0) {
        (void)__koral_sock_set_nonblock(fd);
    }
    return fd;
}

int64_t __koral_socket_create_unix(void) {
    int64_t fd = __koral_raw_socket_create_unix();
    if (fd >= 0) {
        (void)__koral_sock_set_nonblock(fd);
    }
    return fd;
}

// Registry-aware close: parked ops wake with "closed" and the real close
// syscall is deferred to the last in-flight reference (see the section
// header for the fd-reuse fence).
int32_t __koral_socket_close(int64_t fd) {
    return __koral_io_close_source(fd, KORAL_IO_SOURCE_SOCKET);
}

int64_t __koral_socket_accept(int64_t fd, uint8_t* addr_out,
                              uint32_t* addr_len_out) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t s;
    for (;;) {
        s = __koral_raw_socket_accept(fd, addr_out, addr_len_out);
        if (s >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        if (__koral_sock_park(e, 0, -1) != KORAL_SOCK_READY) {
            s = -1;
            break;
        }
    }
    if (s >= 0) {
        __koral_clear_error_snapshots();
        (void)__koral_sock_set_nonblock(s);
    }
    __koral_sock_drop(e);
    return s;
}

int64_t __koral_socket_accept_unix(int64_t fd) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t s;
    for (;;) {
        s = __koral_raw_socket_accept_unix(fd);
        if (s >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        if (__koral_sock_park(e, 0, -1) != KORAL_SOCK_READY) {
            s = -1;
            break;
        }
    }
    if (s >= 0) {
        __koral_clear_error_snapshots();
        (void)__koral_sock_set_nonblock(s);
    }
    __koral_sock_drop(e);
    return s;
}

int32_t __koral_socket_connect(int64_t fd, uint8_t* addr, uint32_t addr_len) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int32_t r = -1;
    if (__koral_raw_socket_connect(fd, addr, addr_len) == 0) {
        r = 0;
    } else if (KORAL_EINTR(errno) || KORAL_EWOULDBLOCK(errno)) {
        __koral_sock_reactor_ensure();
        for (;;) {
            if (__koral_sock_park(e, 1 /* write */, -1) != KORAL_SOCK_READY) {
                break;
            }
            int32_t soerr = __koral_sock_so_error(fd);
            if (soerr < 0) {
                break;
            }
            if (soerr != 0) {
                __koral_socket_record_error(soerr);
                break;
            }
            // Write readiness on a connecting socket means the attempt
            // completed; SO_ERROR == 0 says it succeeded.
            r = 0;
            break;
        }
    }
    if (r == 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return r;
}

int32_t __koral_socket_connect_unix(int64_t fd, uint8_t* path, uint64_t path_len) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int32_t r = -1;
    if (__koral_raw_socket_connect_unix(fd, path, path_len) == 0) {
        r = 0;
    } else if (KORAL_EINTR(errno) || KORAL_EWOULDBLOCK(errno)) {
        __koral_sock_reactor_ensure();
        for (;;) {
            if (__koral_sock_park(e, 1 /* write */, -1) != KORAL_SOCK_READY) {
                break;
            }
            int32_t soerr = __koral_sock_so_error(fd);
            if (soerr < 0) {
                break;
            }
            if (soerr != 0) {
                __koral_socket_record_error(soerr);
                break;
            }
            r = 0;
            break;
        }
    }
    if (r == 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return r;
}

// 0 = connected, 1 = timed out, -1 = error (errno set) -- contract unchanged.
int32_t __koral_socket_connect_timeout(int64_t fd, uint8_t* addr,
                                       uint32_t addr_len, int64_t timeout_ms) {
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int32_t r = -1;
    if (__koral_raw_socket_connect(fd, addr, addr_len) == 0) {
        r = 0;
    } else if (KORAL_EINTR(errno) || KORAL_EWOULDBLOCK(errno)) {
        __koral_sock_reactor_ensure();
        int32_t st = __koral_sock_park(e, 1 /* write */, timeout_ms);
        if (st == KORAL_SOCK_TIMEOUT) {
            __koral_socket_record_error(KORAL_ETIMEDOUT);
            r = 1;
        } else if (st == KORAL_SOCK_READY) {
            int32_t soerr = __koral_sock_so_error(fd);
            if (soerr == 0) {
                r = 0;
            } else if (soerr > 0) {
                __koral_socket_record_error(soerr);
            }
        }
    }
    if (r == 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return r;
}

// Read the SO_RCVTIMEO / SO_SNDTIMEO wait budget in milliseconds; 0/default
// means -1 (wait indefinitely). In nonblocking + reactor mode, the kernel
// timeout does not fire on its own (recv immediately returns EWOULDBLOCK and the
// runtime parks), so the timeout can be enforced only in the park-wait layer
// (fixed 2026-12-04: "set timeout has no effect").
static int64_t koral_sock_timeout_ms(int64_t fd, int optname) {
#ifdef _WIN32
    DWORD ms = 0;
    int len = (int)sizeof(ms);
    if (getsockopt((SOCKET)fd, SOL_SOCKET, optname, (char*)&ms, &len) != 0) {
        return -1;
    }
    return ms == 0 ? -1 : (int64_t)ms;
#else
    struct timeval tv;
    socklen_t len = sizeof(tv);
    if (getsockopt((int)fd, SOL_SOCKET, optname, &tv, &len) != 0) {
        return -1;
    }
    int64_t ms = (int64_t)tv.tv_sec * 1000 + (int64_t)(tv.tv_usec / 1000);
    return ms == 0 ? -1 : ms;
#endif
}

int64_t __koral_socket_send(int64_t fd, uint8_t* buf, uint64_t len,
                            int32_t flags) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t write_budget_ms = koral_sock_timeout_ms(fd, SO_SNDTIMEO);
    int64_t n;
    for (;;) {
        n = __koral_raw_socket_send(fd, buf, len, flags);
        if (n >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        {
            int32_t pr = __koral_sock_park(e, 1 /* write */, write_budget_ms);
            if (pr != KORAL_SOCK_READY) {
                if (pr == KORAL_SOCK_TIMEOUT) {
                    __koral_socket_record_error(KORAL_ETIMEDOUT);
                }
                n = -1;
                break;
            }
        }
    }
    if (n >= 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return n;
}

int64_t __koral_socket_sendto(int64_t fd, uint8_t* buf, uint64_t len,
                              int32_t flags, uint8_t* addr, uint32_t addr_len) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t write_budget_ms = koral_sock_timeout_ms(fd, SO_SNDTIMEO);
    int64_t n;
    for (;;) {
        n = __koral_raw_socket_sendto(fd, buf, len, flags, addr, addr_len);
        if (n >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        {
            int32_t pr = __koral_sock_park(e, 1 /* write */, write_budget_ms);
            if (pr != KORAL_SOCK_READY) {
                if (pr == KORAL_SOCK_TIMEOUT) {
                    __koral_socket_record_error(KORAL_ETIMEDOUT);
                }
                n = -1;
                break;
            }
        }
    }
    if (n >= 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return n;
}

int64_t __koral_socket_recv(int64_t fd, uint8_t* buf, uint64_t len,
                            int32_t flags) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t read_budget_ms = koral_sock_timeout_ms(fd, SO_RCVTIMEO);
    int64_t n;
    for (;;) {
        n = __koral_raw_socket_recv(fd, buf, len, flags);
        if (n >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        {
            int32_t pr = __koral_sock_park(e, 0 /* read */, read_budget_ms);
            if (pr != KORAL_SOCK_READY) {
                if (pr == KORAL_SOCK_TIMEOUT) {
                    __koral_socket_record_error(KORAL_ETIMEDOUT);
                }
                n = -1;
                break;
            }
        }
    }
    if (n >= 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return n;
}

int64_t __koral_socket_recvfrom(int64_t fd, uint8_t* buf, uint64_t len,
                                int32_t flags, uint8_t* addr,
                                uint32_t* addr_len) {
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int64_t read_budget_ms = koral_sock_timeout_ms(fd, SO_RCVTIMEO);
    int64_t n;
    for (;;) {
        n = __koral_raw_socket_recvfrom(fd, buf, len, flags, addr, addr_len);
        if (n >= 0) {
            break;
        }
        if (KORAL_EINTR(errno)) {
            continue;
        }
        if (!KORAL_EWOULDBLOCK(errno)) {
            break;
        }
        __koral_sock_reactor_ensure();
        {
            int32_t pr = __koral_sock_park(e, 0 /* read */, read_budget_ms);
            if (pr != KORAL_SOCK_READY) {
                if (pr == KORAL_SOCK_TIMEOUT) {
                    __koral_socket_record_error(KORAL_ETIMEDOUT);
                }
                n = -1;
                break;
            }
        }
    }
    if (n >= 0) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return n;
}

// 1 = ready, 0 = timeout, -1 = error (errno set) -- contract unchanged.
// timeout_ms < 0 = probe only (the old select(0) semantics).
int32_t __koral_socket_wait_readable(int64_t fd, int64_t timeout_ms) {
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    __koral_SockEntry* e = __koral_sock_hold(fd);
    if (e == NULL) {
        return -1;
    }
    int32_t r = -1;
    for (;;) {
        // Level-triggered probe: without it an already-readable fd would park
        // waiting for an edge that never comes.
        KoralPollFd p;
        memset(&p, 0, sizeof p);
        p.fd = KORAL_FDCAST(fd);
        p.events = KORAL_POLL_READ;
        int32_t pr = koral_poll_wait(&p, 1, 0);
        if (pr > 0) {
            r = 1;
            break;
        }
        if (pr < 0 && KORAL_EINTR(errno)) {
            continue;
        }
        if (pr < 0) {
            break;
        }
        if (timeout_ms == 0) {
            __koral_socket_record_error(KORAL_ETIMEDOUT);
            r = 0;
            break;
        }
        __koral_sock_reactor_ensure();
        int32_t st = __koral_sock_park(e, 0 /* read */, timeout_ms);
        if (st == KORAL_SOCK_TIMEOUT) {
            __koral_socket_record_error(KORAL_ETIMEDOUT);
            r = 0;
            break;
        }
        if (st != KORAL_SOCK_READY) {
            break;
        }
    }
    if (r == 1) __koral_clear_error_snapshots();
    __koral_sock_drop(e);
    return r;
}

// ============================================================================
// Address resolution (shared across platforms)
// ============================================================================

#ifdef _WIN32
// winsock2.h and ws2tcpip.h already included at top of file
#else
#include <netdb.h>
#endif

int32_t __koral_system_error_kind_resolver(int32_t code) {
#if defined(_WIN32) || defined(_WIN64)
    if (code == WSAHOST_NOT_FOUND || code == WSANO_DATA) {
        return KORAL_SYSTEM_ERROR_NOT_FOUND;
    }
    if (code == WSATRY_AGAIN) {
        return KORAL_SYSTEM_ERROR_TIMED_OUT;
    }
    if (code == WSAEAFNOSUPPORT || code == WSAEPROTONOSUPPORT
        || code == WSAESOCKTNOSUPPORT) {
        return KORAL_SYSTEM_ERROR_UNSUPPORTED;
    }
#else
#ifdef EAI_NONAME
    if (code == EAI_NONAME) return KORAL_SYSTEM_ERROR_NOT_FOUND;
#endif
#ifdef EAI_NODATA
    if (code == EAI_NODATA) return KORAL_SYSTEM_ERROR_NOT_FOUND;
#endif
#ifdef EAI_AGAIN
    if (code == EAI_AGAIN) return KORAL_SYSTEM_ERROR_TIMED_OUT;
#endif
#ifdef EAI_FAMILY
    if (code == EAI_FAMILY) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef EAI_SOCKTYPE
    if (code == EAI_SOCKTYPE) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef EAI_PROTOCOL
    if (code == EAI_PROTOCOL) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef EAI_SERVICE
    if (code == EAI_SERVICE) return KORAL_SYSTEM_ERROR_INVALID_INPUT;
#endif
#ifdef EAI_BADFLAGS
    if (code == EAI_BADFLAGS) return KORAL_SYSTEM_ERROR_INVALID_INPUT;
#endif
#endif
    return KORAL_SYSTEM_ERROR_OTHER;
}

// Resolve `host` to socket addresses with `port` stamped in, writing up to
// `max` packed records to `out`. Each record is 132 bytes: a 128-byte
// sockaddr storage followed by a 4-byte little-endian address length.
// Returns the number of records written (AF_INET/AF_INET6 only), or -1 on
// resolution failure. `host` is a NUL-terminated UTF-8 name or literal.
int32_t __koral_getaddrinfo(uint8_t* host, int32_t port, uint8_t* out, int32_t max) {
#ifdef _WIN32
    koral_ensure_wsa();
#endif
    if (host == NULL || out == NULL || max <= 0 || port < 0 || port > 65535) {
        return -1;
    }
    char service[16];
    snprintf(service, sizeof(service), "%d", (int)port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = NULL;
    // P3 long-tail compensation: DNS resolution is arbitrarily long (network
    // lookups block in libc), so fence the carrier off with a compensation
    // worker -- the pool keeps running meanwhile.
    int gai_rc = getaddrinfo((const char*)host, service, &hints, &res);
    if (gai_rc != 0) {
        const char* detail =
#if defined(_WIN32) || defined(_WIN64)
            gai_strerrorA(gai_rc);
#else
            gai_strerror(gai_rc);
#endif
        __koral_system_error_record_resolver((int32_t)gai_rc, detail);
        return -1;
    }
    int32_t n = 0;
    for (struct addrinfo* p = res; p != NULL && n < max; p = p->ai_next) {
        if (p->ai_family != AF_INET && p->ai_family != AF_INET6) {
            continue;
        }
        if (p->ai_addrlen == 0) {
            continue;
        }
        uint8_t* rec = out + (size_t)n * 132;
        memset(rec, 0, 132);
        // The Koral side parses the PORTABLE sockaddr form (family le, port
        // be, ...): the native form differs per platform (BSD puts a length
        // byte first), so go through the shared encoder. `plen` carries the
        // record's available capacity in, the encoded length out.
        uint32_t plen = 128;
        if (__koral_encode_sockaddr_portable(p->ai_addr, (socklen_t)p->ai_addrlen,
                                             rec, &plen) != 0) {
            continue;
        }
        if (plen > 128) {
            continue;
        }
        rec[128] = (uint8_t)(plen & 0xff);
        rec[129] = (uint8_t)((plen >> 8) & 0xff);
        rec[130] = (uint8_t)((plen >> 16) & 0xff);
        rec[131] = (uint8_t)((plen >> 24) & 0xff);
        n++;
    }
    freeaddrinfo(res);
    return n;
}

