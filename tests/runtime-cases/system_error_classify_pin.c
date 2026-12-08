#include "koral_runtime.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32) || defined(_WIN64)
#include <winsock2.h>
#include <windows.h>
#endif

static void expect_kind(int32_t actual, int32_t expected, const char* what) {
    if (actual != expected) {
        fprintf(stderr, "FAIL: %s: expected %d, got %d\n", what, expected, actual);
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

#if defined(_WIN32) || defined(_WIN64)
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
#endif

    puts("system_error_classify_ok");
    return 0;
}
