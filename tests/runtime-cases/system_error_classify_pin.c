#include "koral_runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <netdb.h>
#endif

static void expect_kind(int32_t actual, int32_t expected, const char* what) {
    if (actual != expected) {
        fprintf(stderr, "FAIL: %s: expected %d, got %d\n", what, expected, actual);
        abort();
    }
}

static void expect_i64(int64_t actual, int64_t expected, const char* what) {
    if (actual != expected) {
        fprintf(stderr, "FAIL: %s: expected %lld, got %lld\n",
                what, (long long)expected, (long long)actual);
        abort();
    }
}

int main(void) {
#ifdef ENOENT
    expect_kind(__koral_system_error_kind_errno(ENOENT),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "errno ENOENT");
#endif
#ifdef EACCES
    expect_kind(__koral_system_error_kind_errno(EACCES),
        KORAL_SYSTEM_ERROR_PERMISSION_DENIED, "errno EACCES");
#endif
#ifdef EEXIST
    expect_kind(__koral_system_error_kind_errno(EEXIST),
        KORAL_SYSTEM_ERROR_ALREADY_EXISTS, "errno EEXIST");
#endif
#ifdef EINVAL
    expect_kind(__koral_system_error_kind_errno(EINVAL),
        KORAL_SYSTEM_ERROR_INVALID_INPUT, "errno EINVAL");
#endif
#ifdef EINTR
    expect_kind(__koral_system_error_kind_errno(EINTR),
        KORAL_SYSTEM_ERROR_INTERRUPTED, "errno EINTR");
#endif
#ifdef ETIMEDOUT
    expect_kind(__koral_system_error_kind_errno(ETIMEDOUT),
        KORAL_SYSTEM_ERROR_TIMED_OUT, "errno ETIMEDOUT");
#endif
#ifdef EAGAIN
    expect_kind(__koral_system_error_kind_errno(EAGAIN),
        KORAL_SYSTEM_ERROR_WOULD_BLOCK, "errno EAGAIN");
#endif
#ifdef ECONNREFUSED
    expect_kind(__koral_system_error_kind_errno(ECONNREFUSED),
        KORAL_SYSTEM_ERROR_CONNECTION_REFUSED, "errno ECONNREFUSED");
#endif
#ifdef ECONNRESET
    expect_kind(__koral_system_error_kind_errno(ECONNRESET),
        KORAL_SYSTEM_ERROR_CONNECTION_RESET, "errno ECONNRESET");
#endif
#ifdef EPIPE
    expect_kind(__koral_system_error_kind_errno(EPIPE),
        KORAL_SYSTEM_ERROR_BROKEN_PIPE, "errno EPIPE");
#endif
#ifdef EADDRINUSE
    expect_kind(__koral_system_error_kind_errno(EADDRINUSE),
        KORAL_SYSTEM_ERROR_ADDRESS_IN_USE, "errno EADDRINUSE");
#endif
#ifdef ENOSYS
    expect_kind(__koral_system_error_kind_errno(ENOSYS),
        KORAL_SYSTEM_ERROR_UNSUPPORTED, "errno ENOSYS");
#endif
    expect_kind(__koral_system_error_kind_errno(INT32_MAX),
        KORAL_SYSTEM_ERROR_OTHER, "unknown errno");

#ifdef EAI_NONAME
    expect_kind(__koral_system_error_kind_resolver(EAI_NONAME),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "resolver EAI_NONAME");
#elif defined(WSAHOST_NOT_FOUND)
    expect_kind(__koral_system_error_kind_resolver(WSAHOST_NOT_FOUND),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "resolver WSAHOST_NOT_FOUND");
#endif
#ifdef EAI_NODATA
    expect_kind(__koral_system_error_kind_resolver(EAI_NODATA),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "resolver EAI_NODATA");
#elif defined(WSANO_DATA)
    expect_kind(__koral_system_error_kind_resolver(WSANO_DATA),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "resolver WSANO_DATA");
#endif
#ifdef EAI_AGAIN
    expect_kind(__koral_system_error_kind_resolver(EAI_AGAIN),
        KORAL_SYSTEM_ERROR_TIMED_OUT, "resolver EAI_AGAIN");
#elif defined(WSATRY_AGAIN)
    expect_kind(__koral_system_error_kind_resolver(WSATRY_AGAIN),
        KORAL_SYSTEM_ERROR_TIMED_OUT, "resolver WSATRY_AGAIN");
#endif

    errno = ENOENT;
    int64_t captured_errno = __koral_system_error_capture_errno();
    if (captured_errno != ENOENT) {
        fprintf(stderr, "FAIL: errno capture changed raw code\n");
        abort();
    }
    if (__koral_system_error_snapshot_text()[0] == '\0') {
        fprintf(stderr, "FAIL: errno capture lost system detail: %s\n",
                (const char*)__koral_system_error_snapshot_text());
        abort();
    }

    const char* custom_detail = "fresh custom failure";
    errno = EACCES;
    __koral_system_error_test_record_custom(custom_detail);
    if (__koral_system_error_latest_domain()
            != KORAL_SYSTEM_ERROR_DOMAIN_CUSTOM) {
        fprintf(stderr, "FAIL: custom record did not replace errno domain\n");
        abort();
    }
    expect_i64(
        __koral_system_error_capture_errno(), 0,
        "custom errno capture must have no ambient raw code");
    if (strcmp((const char*)__koral_system_error_snapshot_text(),
               custom_detail) != 0) {
        fprintf(stderr, "FAIL: custom detail was lost by errno capture\n");
        abort();
    }

    __koral_system_error_test_record_custom("stale custom detail");
    __koral_system_error_test_record_errno(ENOENT);
    if (__koral_system_error_latest_domain()
            != KORAL_SYSTEM_ERROR_DOMAIN_ERRNO) {
        fprintf(stderr, "FAIL: errno record did not replace custom domain\n");
        abort();
    }
    if (strcmp((const char*)__koral_last_error_text(),
               strerror(ENOENT)) != 0) {
        fprintf(stderr, "FAIL: last_error_message ignored recorded errno\n");
        abort();
    }

#if defined(_WIN32) || defined(_WIN64)
extern int32_t __koral_stat(const uint8_t* path, void* out);

    if (__koral_stat(NULL, NULL) == 0) {
        fprintf(stderr, "FAIL: null path unexpectedly succeeded\n");
        abort();
    }
    if (__koral_system_error_latest_domain()
            != KORAL_SYSTEM_ERROR_DOMAIN_WIN32) {
        fprintf(stderr, "FAIL: wrapper invalid-argument failure lost Win32 domain\n");
        abort();
    }
    expect_i64(
        __koral_system_error_capture_win32(), ERROR_INVALID_PARAMETER,
        "wrapper invalid-argument failure preserves Win32 domain");

    expect_kind(__koral_system_error_kind_win32(ERROR_FILE_NOT_FOUND),
        KORAL_SYSTEM_ERROR_NOT_FOUND, "Win32 ERROR_FILE_NOT_FOUND");
    expect_kind(__koral_system_error_kind_win32(ERROR_ACCESS_DENIED),
        KORAL_SYSTEM_ERROR_PERMISSION_DENIED, "Win32 ERROR_ACCESS_DENIED");
    expect_kind(__koral_system_error_kind_win32(ERROR_LOCK_VIOLATION),
        KORAL_SYSTEM_ERROR_WOULD_BLOCK, "Win32 ERROR_LOCK_VIOLATION");
    expect_kind(__koral_system_error_kind_win32(ERROR_BROKEN_PIPE),
        KORAL_SYSTEM_ERROR_BROKEN_PIPE, "Win32 ERROR_BROKEN_PIPE");
    expect_kind(__koral_system_error_kind_win32(ERROR_NOT_SUPPORTED),
        KORAL_SYSTEM_ERROR_UNSUPPORTED, "Win32 ERROR_NOT_SUPPORTED");
    expect_kind(__koral_system_error_kind_win32(ERROR_MORE_DATA),
        KORAL_SYSTEM_ERROR_OTHER, "Win32 ERROR_MORE_DATA stays raw");

    expect_kind(__koral_system_error_kind_winsock(WSAECONNREFUSED),
        KORAL_SYSTEM_ERROR_CONNECTION_REFUSED, "Winsock WSAECONNREFUSED");
    expect_kind(__koral_system_error_kind_winsock(WSAECONNRESET),
        KORAL_SYSTEM_ERROR_CONNECTION_RESET, "Winsock WSAECONNRESET");
    expect_kind(__koral_system_error_kind_winsock(WSAEWOULDBLOCK),
        KORAL_SYSTEM_ERROR_WOULD_BLOCK, "Winsock WSAEWOULDBLOCK");
    expect_kind(__koral_system_error_kind_winsock(WSAEADDRINUSE),
        KORAL_SYSTEM_ERROR_ADDRESS_IN_USE, "Winsock WSAEADDRINUSE");

    SetLastError(ERROR_ACCESS_DENIED);
    int64_t captured_win32 = __koral_system_error_capture_win32();
    if (captured_win32 != ERROR_ACCESS_DENIED) {
        fprintf(stderr, "FAIL: Win32 capture raw code\n");
        abort();
    }
    if (__koral_system_error_snapshot_text()[0] == '\0') {
        fprintf(stderr, "FAIL: Win32 capture lost system detail\n");
        abort();
    }

    WSASetLastError(WSAECONNRESET);
    int64_t captured_winsock = __koral_system_error_capture_winsock();
    if (captured_winsock != WSAECONNRESET) {
        fprintf(stderr, "FAIL: Winsock capture raw code\n");
        abort();
    }
    if (__koral_system_error_snapshot_text()[0] == '\0') {
        fprintf(stderr, "FAIL: Winsock capture lost system detail\n");
        abort();
    }

    errno = EACCES;
    SetLastError(ERROR_ACCESS_DENIED);
    __koral_system_error_test_record_custom("custom before win32");
    expect_i64(
        __koral_system_error_capture_win32(), 0,
        "custom Win32 capture must have no ambient raw code");

    SetLastError(ERROR_ACCESS_DENIED);
    __koral_system_error_test_record_custom("custom before winsock");
    WSASetLastError(WSAEACCES);
    expect_i64(
        __koral_system_error_capture_winsock(), 0,
        "custom Winsock capture must have no ambient raw code");

    const uint32_t wide_raw = UINT32_C(0xF0000001);
    __koral_system_error_test_record_win32(wide_raw);
    if (__koral_system_error_latest_domain()
            != KORAL_SYSTEM_ERROR_DOMAIN_WIN32) {
        fprintf(stderr, "FAIL: Win32 record was not selected as latest domain\n");
        abort();
    }
    expect_i64(
        __koral_system_error_capture_win32(),
        (int64_t)(uint64_t)wide_raw,
        "Win32 capture preserves full unsigned raw code");
    int32_t wide_win32_kind_input =
        (uint64_t)wide_raw > (uint64_t)INT32_MAX
            ? 0
            : (int32_t)wide_raw;
    expect_kind(
        __koral_system_error_kind_win32(wide_win32_kind_input),
        KORAL_SYSTEM_ERROR_OTHER,
        "high Win32 raw code classifies as Other");

    __koral_system_error_test_record_winsock(wide_raw);
    expect_i64(
        __koral_system_error_capture_winsock(),
        (int64_t)(uint64_t)wide_raw,
        "Winsock capture preserves full unsigned raw code");

    __koral_system_error_test_record_custom("stale custom");
    __koral_system_error_test_record_win32(ERROR_BROKEN_PIPE);
    expect_i64(
        __koral_system_error_capture_win32(), ERROR_BROKEN_PIPE,
        "Win32 record replaces custom snapshot");

    __koral_system_error_test_record_winsock(WSAECONNRESET);
    __koral_system_error_test_record_errno(ENOENT);
    expect_i64(
        __koral_system_error_capture_errno(), ENOENT,
        "errno record replaces Winsock snapshot");
#endif

    puts("system_error_classify_ok");
    return 0;
}
