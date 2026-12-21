#include "internal.h"

struct KoralTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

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

int __koral_nanosleep(struct KoralTimespec *req, struct KoralTimespec *rem) {
    if (!req) return -1;
    // Park on the scheduler timer: sleeping never blocks a worker.
    uint64_t ms = (uint64_t)req->tv_sec * 1000u + (uint64_t)(req->tv_nsec / 1000000);
    if (req->tv_nsec % 1000000 != 0) {
        ms += 1;  // round partial milliseconds up, never short-sleep
    }
    if (ms > 0) {
        __koral_vt_sleep_ms(ms);
    }
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}

#else
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <sys/un.h>

int __koral_nanosleep(struct KoralTimespec *req, struct KoralTimespec *rem) {
    if (!req) { errno = EINVAL; return -1; }
    // Park on the scheduler timer: sleeping never blocks a worker.
    uint64_t ms = (uint64_t)req->tv_sec * 1000u + (uint64_t)(req->tv_nsec / 1000000);
    if (req->tv_nsec % 1000000 != 0) {
        ms += 1;  // round partial milliseconds up, never short-sleep
    }
    if (ms > 0) {
        __koral_vt_sleep_ms(ms);
    }
    if (rem) {
        rem->tv_sec = 0;
        rem->tv_nsec = 0;
    }
    return 0;
}

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/syscall.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
      defined(__OpenBSD__) || defined(__DragonFly__)
#include <sys/event.h>
#endif

#endif

// ============================================================================
// Path helpers
// ============================================================================

// Translate to the separator the OS wants. Called at every syscall boundary;
// userland keeps the canonical '/' form (see Path.normalize in std/os/path.koral).
static void normalize_path_internal(const char* src, char* dst, size_t size) {
    size_t i = 0;
    while (src[i] && i < size - 1) {
#ifdef _WIN32
        dst[i] = (src[i] == '/') ? '\\' : src[i];
#else
        dst[i] = (src[i] == '\\') ? '/' : src[i];
#endif
        i++;
    }
    dst[i] = '\0';
}

// Error snapshots are mutually exclusive per thread. Each recorder replaces
// every earlier domain so detail and code always describe the same failure.
static _Thread_local char s_custom_error_text[256];
static _Thread_local int32_t s_errno_last_error = 0;
static _Thread_local char s_errno_last_error_text[256];
static _Thread_local int32_t s_resolver_last_error = 0;
static _Thread_local char s_system_error_snapshot_text[512];

#ifdef _WIN32
static _Thread_local DWORD s_win32_last_error = 0;
static _Thread_local char s_win32_last_error_detail[512];
static _Thread_local DWORD s_winsock_last_error = 0;
static _Thread_local char s_winsock_last_error_detail[512];
#endif

void __koral_clear_error_snapshots(void) {
    s_custom_error_text[0] = '\0';
    s_errno_last_error = 0;
    s_errno_last_error_text[0] = '\0';
    s_resolver_last_error = 0;
#ifdef _WIN32
    s_win32_last_error = 0;
    s_win32_last_error_detail[0] = '\0';
    s_winsock_last_error = 0;
    s_winsock_last_error_detail[0] = '\0';
#endif
}

static void __koral_prepare_error_snapshot(void) {
    __koral_clear_error_snapshots();
    s_system_error_snapshot_text[0] = '\0';
}

int32_t __koral_system_error_latest_domain(void) {
    if (s_custom_error_text[0] != '\0') {
        return KORAL_SYSTEM_ERROR_DOMAIN_CUSTOM;
    }
    if (s_errno_last_error != 0) {
        return KORAL_SYSTEM_ERROR_DOMAIN_ERRNO;
    }
#ifdef _WIN32
    if (s_win32_last_error != 0) {
        return KORAL_SYSTEM_ERROR_DOMAIN_WIN32;
    }
    if (s_winsock_last_error != 0) {
        return KORAL_SYSTEM_ERROR_DOMAIN_WINSOCK;
    }
#endif
    if (s_resolver_last_error != 0) {
        return KORAL_SYSTEM_ERROR_DOMAIN_RESOLVER;
    }
    return KORAL_SYSTEM_ERROR_DOMAIN_NONE;
}

#ifdef _WIN32
// The Win32 side of `last_error_message()`: a failing Win32 call records its
// code HERE, before any later Win32 call can clobber the thread's last-error
// slot; `__koral_last_error_text` (error-helpers section) renders it as text.

static void __koral_win_render_error(
    DWORD code, char* out, size_t out_size) {
    wchar_t wtext[256];
    DWORD n = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, code, 0, wtext, (DWORD)(sizeof(wtext) / sizeof(wtext[0])), NULL);
    while (n > 0 && (wtext[n - 1] == L'\r' || wtext[n - 1] == L'\n')) {
        wtext[--n] = L'\0';
    }
    if (n > 0 && WideCharToMultiByte(
            CP_UTF8, 0, wtext, -1, out, (int)out_size, NULL, NULL) > 0) {
        out[out_size - 1] = '\0';
        return;
    }
    snprintf(
        out, out_size, "Windows system error %lu",
        (unsigned long)code);
}

void __koral_win_record_error(DWORD code) {
    __koral_prepare_error_snapshot();
    if (code == 0) return;
    s_win32_last_error = code;
    __koral_win_render_error(
        code, s_win32_last_error_detail,
        sizeof(s_win32_last_error_detail));
}

DWORD __koral_win32_snapshot_code(void) {
    return s_win32_last_error;
}

// Socket calls cannot use the Win32 last-error slot: WSAGetLastError owns a
// separate namespace. Keep its value in TLS so reactor cleanup and socket
// close calls cannot make a Winsock code look like a CRT errno.
void __koral_winsock_record_error(DWORD code) {
    __koral_prepare_error_snapshot();
    if (code == 0) return;
    s_winsock_last_error = code;
    errno = (int)code;
    __koral_win_render_error(
        code, s_winsock_last_error_detail,
        sizeof(s_winsock_last_error_detail));
}

// Koral strings are UTF-8; the ANSI Win32/CRT entry points interpret bytes in
// the system codepage, so any non-ASCII path (CJK user profile, CJK project
// name) silently resolves to the wrong file. Every path-bearing call below goes
// through these and then uses the W-suffixed API. Callers free the result.
wchar_t* __koral_utf8_to_wide(const char* s) {
    if (!s) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) {
        __koral_win_record_error(GetLastError());
        return NULL;
    }
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (!w) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) {
        __koral_win_record_error(GetLastError());
        free(w);
        return NULL;
    }
    return w;
}

char* __koral_wide_to_utf8(const wchar_t* w) {
    if (!w) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) {
        __koral_win_record_error(GetLastError());
        return NULL;
    }
    char* s = (char*)malloc((size_t)n);
    if (!s) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) <= 0) {
        __koral_win_record_error(GetLastError());
        free(s);
        return NULL;
    }
    return s;
}
#endif

void __koral_record_error_text(const char* msg) {
    __koral_prepare_error_snapshot();
    size_t i = 0;
    for (; msg && msg[i] && i + 1 < sizeof(s_custom_error_text); i++) {
        s_custom_error_text[i] = msg[i];
    }
    s_custom_error_text[i] = '\0';
}

void __koral_errno_record_error(int code) {
    __koral_prepare_error_snapshot();
    s_errno_last_error = (int32_t)code;
    const char* text = strerror(code);
    size_t i = 0;
    for (; text[i] && i + 1 < sizeof(s_errno_last_error_text); i++) {
        s_errno_last_error_text[i] = text[i];
    }
    s_errno_last_error_text[i] = '\0';
}

#ifdef _WIN32
int32_t __koral_errno_snapshot_code(void) {
    return s_errno_last_error;
}
#endif

#ifdef KORAL_SYSTEM_ERROR_TEST
void __koral_system_error_test_record_custom(const char* detail) {
    __koral_record_error_text(detail);
}

void __koral_system_error_test_record_errno(int32_t code) {
    __koral_errno_record_error((int)code);
}

#ifdef _WIN32
void __koral_system_error_test_record_win32(uint32_t code) {
    __koral_win_record_error((DWORD)code);
}

void __koral_system_error_test_record_winsock(uint32_t code) {
    __koral_winsock_record_error((DWORD)code);
}
#endif
#endif

int __koral_path_exists(const char* path) {
    char normalized[4096];
    normalize_path_internal(path, normalized, sizeof(normalized));
#ifdef _WIN32
    wchar_t* wpath = __koral_utf8_to_wide(normalized);
    if (!wpath) return 0;
    struct _stat st;
    int rc = _wstat(wpath, &st);
    free(wpath);
    return rc == 0 ? 1 : 0;
#else
    struct stat st;
    return stat(normalized, &st) == 0 ? 1 : 0;
#endif
}

// ============================================================================
// Directory helpers
// ============================================================================

#ifdef _WIN32
struct CDirHandle {
    HANDLE handle;
    WIN32_FIND_DATAW data;
    bool first;
};

struct CDirEntry {
    // UTF-8, converted from the wide name the OS reports. MAX_PATH wide
    // characters can expand to 3x that in UTF-8.
    char name[MAX_PATH * 3];
    DWORD attributes;
};
#else
struct CDirHandle {
    DIR* dir;
};

struct CDirEntry {
    struct dirent entry;
};
#endif

typedef struct CDirHandle CDirHandle;
typedef struct CDirEntry CDirEntry;

CDirHandle* __koral_opendir(const char* path) {
    char normalized[4096];
    normalize_path_internal(path, normalized, sizeof(normalized));
#ifdef _WIN32
    CDirHandle* dir = (CDirHandle*)malloc(sizeof(CDirHandle));
    if (!dir) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    wchar_t* wnormalized = __koral_utf8_to_wide(normalized);
    if (!wnormalized) {
        free(dir);
        return NULL;
    }

    wchar_t pattern[4096 + 3];
    _snwprintf_s(pattern, _countof(pattern), _TRUNCATE, L"%s\\*", wnormalized);
    free(wnormalized);

    dir->handle = FindFirstFileW(pattern, &dir->data);
    if (dir->handle == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(GetLastError());
        free(dir);
        return NULL;
    }
    dir->first = true;
    return dir;
#else
    DIR* raw = opendir(normalized);
    if (!raw) {
        __koral_errno_record_error(errno);
        return NULL;
    }
    CDirHandle* dir = (CDirHandle*)malloc(sizeof(CDirHandle));
    if (!dir) {
        __koral_errno_record_error(errno == 0 ? ENOMEM : errno);
        closedir(raw);
        return NULL;
    }
    dir->dir = raw;
    return dir;
#endif
}

// Fill a CDirEntry's UTF-8 name from the wide name the OS reported.
#ifdef _WIN32
static void __koral_fill_entry_name(CDirEntry* entry, const WIN32_FIND_DATAW* data) {
    char* utf8 = __koral_wide_to_utf8(data->cFileName);
    if (utf8) {
        strncpy(entry->name, utf8, sizeof(entry->name) - 1);
        entry->name[sizeof(entry->name) - 1] = '\0';
        free(utf8);
    } else {
        entry->name[0] = '\0';
    }
    entry->attributes = data->dwFileAttributes;
}
#endif

CDirEntry* __koral_readdir(CDirHandle* dir) {
#ifdef _WIN32
    static CDirEntry entry;
    if (dir->first) {
        dir->first = false;
        __koral_fill_entry_name(&entry, &dir->data);
        return &entry;
    }
    if (FindNextFileW(dir->handle, &dir->data)) {
        __koral_fill_entry_name(&entry, &dir->data);
        return &entry;
    }
    return NULL;
#else
    static CDirEntry entry;
    struct dirent* e = readdir(dir->dir);
    if (!e) return NULL;
    memcpy(&entry.entry, e, sizeof(struct dirent));
    return &entry;
#endif
}

int __koral_closedir(CDirHandle* dir) {
#ifdef _WIN32
    FindClose(dir->handle);
    free(dir);
    return 0;
#else
    int res = closedir(dir->dir);
    free(dir);
    return res;
#endif
}

const char* __koral_dirent_name(CDirEntry* entry) {
#ifdef _WIN32
    return entry->name;
#else
    return entry->entry.d_name;
#endif
}

int __koral_mkdir(const char* path, unsigned int mode) {
    char normalized[4096];
    normalize_path_internal(path, normalized, sizeof(normalized));
#ifdef _WIN32
    (void)mode;
    wchar_t* wpath = __koral_utf8_to_wide(normalized);
    if (!wpath) return -1;
    int rc = _wmkdir(wpath);
    int err = rc == 0 ? 0 : errno;
    free(wpath);
    if (rc != 0) __koral_errno_record_error(err);
    return rc;
#else
    int rc = mkdir(normalized, mode);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
#endif
}

int __koral_rmdir(const char* path) {
    char normalized[4096];
    normalize_path_internal(path, normalized, sizeof(normalized));
#ifdef _WIN32
    wchar_t* wpath = __koral_utf8_to_wide(normalized);
    if (!wpath) return -1;
    int rc = _wrmdir(wpath);
    int err = rc == 0 ? 0 : errno;
    free(wpath);
    if (rc != 0) __koral_errno_record_error(err);
    return rc;
#else
    int rc = rmdir(normalized);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
#endif
}

char* __koral_getcwd(char* buf, size_t size) {
#ifdef _WIN32
    // _wgetcwd reports the platform spelling in UTF-16; hand back UTF-8 so the
    // rest of the runtime sees the same encoding as every other path.
    wchar_t wbuf[4096];
    if (!_wgetcwd(wbuf, (int)(sizeof(wbuf) / sizeof(wbuf[0])))) {
        __koral_errno_record_error(errno);
        return NULL;
    }
    char* utf8 = __koral_wide_to_utf8(wbuf);
    if (!utf8) return NULL;
    size_t n = strlen(utf8);
    if (n + 1 > size) {
        free(utf8);
        __koral_win_record_error(ERROR_INSUFFICIENT_BUFFER);
        return NULL;
    }
    memcpy(buf, utf8, n + 1);
    free(utf8);
    return buf;
#else
    char* result = getcwd(buf, size);
    if (!result) __koral_errno_record_error(errno);
    return result;
#endif
}

// ============================================================================
// Environment helpers
// ============================================================================
// The raw env face is BYTE-FAITHFUL on every platform (env_raw / env_all_raw /
// set_env raw spellings). POSIX env entries are arbitrary bytes and pass
// through untouched. Windows env entries are UTF-16 code units and can hold a
// lone surrogate, so the byte layer there is WTF-8: UTF-8 extended with the
// 3-byte encodings of unpaired surrogates. Those encodings are invalid UTF-8
// on purpose -- the strict face rejects them exactly like raw invalid bytes on
// POSIX -- but they round-trip the UTF-16 block unchanged, which is the
// fidelity the raw face promises.

#ifdef _WIN32

// WTF-8 decode: byte string -> UTF-16 code units. Malformed input (invalid
// leading/continuation bytes, overlongs, > U+10FFFF) returns NULL; a
// surrogate code point decodes as itself -- that is the WTF-8 half of the
// contract, and what makes a lone-surrogate env entry round-trip. An encoded
// astral code point becomes a surrogate pair.
static wchar_t* koral_wtf8_to_wide(const char* s) {
    if (!s) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    size_t len = strlen(s);
    wchar_t* out = (wchar_t*)malloc((len + 1) * sizeof(wchar_t));
    if (!out) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    size_t i = 0, j = 0;
    while (i < len) {
        unsigned char b0 = (unsigned char)s[i];
        uint32_t cp;
        int extra;
        if (b0 < 0x80) { cp = b0; extra = 0; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; extra = 1; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; extra = 2; }
        else if ((b0 & 0xF8) == 0xF0) { cp = b0 & 0x07; extra = 3; }
        else {
            free(out);
            __koral_win_record_error(ERROR_NO_UNICODE_TRANSLATION);
            return NULL;
        }
        if (extra > 0 && i + (size_t)extra >= len) {
            free(out);
            __koral_win_record_error(ERROR_NO_UNICODE_TRANSLATION);
            return NULL;
        }
        for (int k = 1; k <= extra; k++) {
            unsigned char bk = (unsigned char)s[i + k];
            if ((bk & 0xC0) != 0x80) {
                free(out);
                __koral_win_record_error(ERROR_NO_UNICODE_TRANSLATION);
                return NULL;
            }
            cp = (cp << 6) | (bk & 0x3F);
        }
        if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
            (extra == 3 && cp < 0x10000) || cp > 0x10FFFF) {
            free(out);
            __koral_win_record_error(ERROR_NO_UNICODE_TRANSLATION);
            return NULL;
        }
        i += (size_t)extra + 1;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out[j++] = (wchar_t)(0xD800 + (cp >> 10));
            out[j++] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        } else {
            out[j++] = (wchar_t)cp;
        }
    }
    out[j] = L'\0';
    return out;
}

// WTF-8 encode: UTF-16 code units -> byte string, keeping lone surrogates as
// their 3-byte encodings (the raw face must not lose them).
static char* koral_wtf8_from_wide(const wchar_t* w) {
    if (!w) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    size_t wlen = wcslen(w);
    // Each code unit expands to at most 3 bytes.
    char* out = (char*)malloc(wlen * 3 + 1);
    if (!out) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    size_t j = 0;
    for (size_t i = 0; i < wlen; i++) {
        uint32_t cp = (uint32_t)w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < wlen &&
            w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            uint32_t trail = (uint32_t)w[i + 1];
            cp = 0x10000 + ((cp - 0xD800) << 10) + (trail - 0xDC00);
            i++;
        }
        if (cp < 0x80) {
            out[j++] = (char)cp;
        } else if (cp < 0x800) {
            out[j++] = (char)(0xC0 | (cp >> 6));
            out[j++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            // BMP -- including a LONE surrogate, which is the point.
            out[j++] = (char)(0xE0 | (cp >> 12));
            out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[j++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[j++] = (char)(0xF0 | (cp >> 18));
            out[j++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[j++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[j] = '\0';
    return out;
}

#endif

int __koral_setenv(const char* name, const char* value) {
#ifdef _WIN32
    // Wide entry point: the value's bytes are WTF-8, so a non-UTF-8 value
    // (a lone-surrogate env entry) survives the round trip byte for byte.
    wchar_t* wname = koral_wtf8_to_wide(name);
    if (!wname) return -1;
    wchar_t* wvalue = koral_wtf8_to_wide(value);
    if (!wvalue) {
        free(wname);
        return -1;
    }
    BOOL ok = SetEnvironmentVariableW(wname, wvalue);
    DWORD error = ok ? 0 : GetLastError();
    free(wname);
    free(wvalue);
    if (!ok) __koral_win_record_error(error);
    return ok ? 0 : -1;
#else
    int rc = setenv(name, value, 1);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
#endif
}

// ============================================================================
// Error helpers
// ============================================================================

int* __koral_errno_ptr(void) {
#ifdef _WIN32
    return _errno();
#else
    return &errno;
#endif
}

const char* __koral_strerror(int errnum) {
    return strerror(errnum);
}

// Pure classification pins for the proposed SystemError face. These do not
// read last-error state or change the existing one-shot rendering contract;
// callers choose the source domain and pass a code they already captured.
int32_t __koral_system_error_kind_errno(int32_t code) {
#ifdef ENOENT
    if (code == ENOENT) return KORAL_SYSTEM_ERROR_NOT_FOUND;
#endif
#ifdef EACCES
    if (code == EACCES) return KORAL_SYSTEM_ERROR_PERMISSION_DENIED;
#endif
#ifdef EPERM
    if (code == EPERM) return KORAL_SYSTEM_ERROR_PERMISSION_DENIED;
#endif
#ifdef EEXIST
    if (code == EEXIST) return KORAL_SYSTEM_ERROR_ALREADY_EXISTS;
#endif
#ifdef EINVAL
    if (code == EINVAL) return KORAL_SYSTEM_ERROR_INVALID_INPUT;
#endif
#ifdef ENAMETOOLONG
    if (code == ENAMETOOLONG) return KORAL_SYSTEM_ERROR_INVALID_INPUT;
#endif
#ifdef EISDIR
    if (code == EISDIR) return KORAL_SYSTEM_ERROR_INVALID_INPUT;
#endif
#ifdef EINTR
    if (code == EINTR) return KORAL_SYSTEM_ERROR_INTERRUPTED;
#endif
#ifdef ETIMEDOUT
    if (code == ETIMEDOUT) return KORAL_SYSTEM_ERROR_TIMED_OUT;
#endif
#ifdef EAGAIN
    if (code == EAGAIN) return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
#endif
#ifdef EWOULDBLOCK
    if (code == EWOULDBLOCK) return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
#endif
#ifdef EINPROGRESS
    if (code == EINPROGRESS) return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
#endif
#ifdef EALREADY
    if (code == EALREADY) return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
#endif
#ifdef ECONNREFUSED
    if (code == ECONNREFUSED) return KORAL_SYSTEM_ERROR_CONNECTION_REFUSED;
#endif
#ifdef ECONNRESET
    if (code == ECONNRESET) return KORAL_SYSTEM_ERROR_CONNECTION_RESET;
#endif
#ifdef ECONNABORTED
    if (code == ECONNABORTED) return KORAL_SYSTEM_ERROR_CONNECTION_RESET;
#endif
#ifdef EPIPE
    if (code == EPIPE) return KORAL_SYSTEM_ERROR_BROKEN_PIPE;
#endif
#ifdef ENOTCONN
    if (code == ENOTCONN) return KORAL_SYSTEM_ERROR_BROKEN_PIPE;
#endif
#ifdef ESHUTDOWN
    if (code == ESHUTDOWN) return KORAL_SYSTEM_ERROR_BROKEN_PIPE;
#endif
#ifdef EADDRINUSE
    if (code == EADDRINUSE) return KORAL_SYSTEM_ERROR_ADDRESS_IN_USE;
#endif
#ifdef EOPNOTSUPP
    if (code == EOPNOTSUPP) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef ENOTSUP
    if (code == ENOTSUP) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef ENOSYS
    if (code == ENOSYS) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
#ifdef EAFNOSUPPORT
    if (code == EAFNOSUPPORT) return KORAL_SYSTEM_ERROR_UNSUPPORTED;
#endif
    return KORAL_SYSTEM_ERROR_OTHER;
}

#if defined(_WIN32) || defined(_WIN64)
int32_t __koral_system_error_kind_win32(int32_t code) {
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
        || code == ERROR_BAD_NETPATH || code == ERROR_BAD_NET_NAME) {
        return KORAL_SYSTEM_ERROR_NOT_FOUND;
    }
    if (code == ERROR_ACCESS_DENIED || code == ERROR_PRIVILEGE_NOT_HELD
        || code == ERROR_SHARING_VIOLATION) {
        return KORAL_SYSTEM_ERROR_PERMISSION_DENIED;
    }
    if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) {
        return KORAL_SYSTEM_ERROR_ALREADY_EXISTS;
    }
    if (code == ERROR_INVALID_PARAMETER || code == ERROR_INVALID_FUNCTION
        || code == ERROR_INVALID_NAME || code == ERROR_INVALID_HANDLE) {
        return KORAL_SYSTEM_ERROR_INVALID_INPUT;
    }
    if (code == ERROR_OPERATION_ABORTED) {
        return KORAL_SYSTEM_ERROR_INTERRUPTED;
    }
    if (code == WAIT_TIMEOUT || code == ERROR_SEM_TIMEOUT || code == ERROR_TIMEOUT) {
        return KORAL_SYSTEM_ERROR_TIMED_OUT;
    }
    if (code == ERROR_IO_PENDING || code == ERROR_LOCK_VIOLATION
        || code == ERROR_LOCK_FAILED) {
        return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
    }
    if (code == ERROR_BROKEN_PIPE || code == ERROR_NO_DATA
        || code == ERROR_PIPE_NOT_CONNECTED) {
        return KORAL_SYSTEM_ERROR_BROKEN_PIPE;
    }
    if (code == ERROR_ADDRESS_ALREADY_ASSOCIATED) {
        return KORAL_SYSTEM_ERROR_ADDRESS_IN_USE;
    }
    if (code == ERROR_NOT_SUPPORTED || code == ERROR_CALL_NOT_IMPLEMENTED) {
        return KORAL_SYSTEM_ERROR_UNSUPPORTED;
    }
    return KORAL_SYSTEM_ERROR_OTHER;
}

int32_t __koral_system_error_kind_winsock(int32_t code) {
    if (code == WSAEACCES) return KORAL_SYSTEM_ERROR_PERMISSION_DENIED;
    if (code == WSAEADDRINUSE) return KORAL_SYSTEM_ERROR_ADDRESS_IN_USE;
    if (code == WSAEINVAL || code == WSAEFAULT || code == WSAEADDRNOTAVAIL) {
        return KORAL_SYSTEM_ERROR_INVALID_INPUT;
    }
    if (code == WSAEINTR) return KORAL_SYSTEM_ERROR_INTERRUPTED;
    if (code == WSAETIMEDOUT) return KORAL_SYSTEM_ERROR_TIMED_OUT;
    if (code == WSAEWOULDBLOCK || code == WSAEINPROGRESS || code == WSAEALREADY) {
        return KORAL_SYSTEM_ERROR_WOULD_BLOCK;
    }
    if (code == WSAECONNREFUSED) return KORAL_SYSTEM_ERROR_CONNECTION_REFUSED;
    if (code == WSAECONNRESET || code == WSAECONNABORTED || code == WSAENOTCONN) {
        return KORAL_SYSTEM_ERROR_CONNECTION_RESET;
    }
    if (code == WSAESHUTDOWN) return KORAL_SYSTEM_ERROR_BROKEN_PIPE;
    if (code == WSAEOPNOTSUPP || code == WSAEAFNOSUPPORT
        || code == WSAEPROTONOSUPPORT || code == WSAESOCKTNOSUPPORT) {
        return KORAL_SYSTEM_ERROR_UNSUPPORTED;
    }
    return KORAL_SYSTEM_ERROR_OTHER;
}
#endif

static void __koral_system_error_set_snapshot_text(const char* text) {
    size_t i = 0;
    if (text) {
        for (; text[i] && i + 1 < sizeof(s_system_error_snapshot_text); i++) {
            s_system_error_snapshot_text[i] = text[i];
        }
    }
    s_system_error_snapshot_text[i] = '\0';
}

int64_t __koral_system_error_capture_errno(void) {
    int has_custom = s_custom_error_text[0] != '\0';
    int32_t code = has_custom
        ? 0
        : (s_errno_last_error != 0
            ? s_errno_last_error
            : (int32_t)errno);
    if (has_custom) {
        __koral_system_error_set_snapshot_text(s_custom_error_text);
    } else if (s_errno_last_error_text[0] != '\0') {
        __koral_system_error_set_snapshot_text(s_errno_last_error_text);
    } else {
        __koral_system_error_set_snapshot_text(strerror((int)code));
    }
    __koral_clear_error_snapshots();
    return (int64_t)code;
}

int64_t __koral_system_error_capture_resolver(void) {
    int has_custom = s_custom_error_text[0] != '\0';
    int64_t code = has_custom ? 0 : (int64_t)s_resolver_last_error;
    if (has_custom) {
        __koral_system_error_set_snapshot_text(s_custom_error_text);
    }
    __koral_clear_error_snapshots();
    return code;
}

void __koral_system_error_record_resolver(
    int32_t code, const char* detail) {
    __koral_prepare_error_snapshot();
    s_resolver_last_error = code;
    __koral_system_error_set_snapshot_text(detail);
}

#if defined(_WIN32) || defined(_WIN64)
static void __koral_system_error_set_win32_text(DWORD code) {
    wchar_t wtext[256];
    DWORD n = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        NULL, code, 0, wtext, (DWORD)(sizeof(wtext) / sizeof(wtext[0])), NULL);
    while (n > 0 && (wtext[n - 1] == L'\r' || wtext[n - 1] == L'\n')) {
        wtext[--n] = L'\0';
    }
    if (n == 0) {
        snprintf(
            s_system_error_snapshot_text,
            sizeof(s_system_error_snapshot_text),
            "Windows system error %lu",
            (unsigned long)code);
        return;
    }
    s_system_error_snapshot_text[0] = '\0';
    WideCharToMultiByte(
        CP_UTF8, 0, wtext, -1, s_system_error_snapshot_text,
        (int)sizeof(s_system_error_snapshot_text), NULL, NULL);
    s_system_error_snapshot_text[sizeof(s_system_error_snapshot_text) - 1] = '\0';
}

int64_t __koral_system_error_capture_win32(void) {
    int has_custom = s_custom_error_text[0] != '\0';
    DWORD code = has_custom ? 0 : s_win32_last_error;
    if (code == 0 && !has_custom) code = GetLastError();
    if (has_custom) {
        __koral_system_error_set_snapshot_text(s_custom_error_text);
    } else {
        if (s_win32_last_error_detail[0] != '\0') {
            __koral_system_error_set_snapshot_text(
                s_win32_last_error_detail);
        } else {
            __koral_system_error_set_win32_text(code);
        }
    }
    __koral_clear_error_snapshots();
    return (int64_t)(uint64_t)code;
}

int64_t __koral_system_error_capture_winsock(void) {
    int has_custom = s_custom_error_text[0] != '\0';
    DWORD code = has_custom ? 0 : s_winsock_last_error;
    if (code == 0 && !has_custom) code = (DWORD)WSAGetLastError();
    if (code == 0 && !has_custom && errno != 0) {
        code = (DWORD)(unsigned int)errno;
    }
    if (has_custom) {
        __koral_system_error_set_snapshot_text(s_custom_error_text);
    } else {
        if (s_winsock_last_error_detail[0] != '\0') {
            __koral_system_error_set_snapshot_text(
                s_winsock_last_error_detail);
        } else {
            __koral_system_error_set_win32_text(code);
        }
    }
    __koral_clear_error_snapshots();
    return (int64_t)(uint64_t)code;
}
#endif

uint8_t* __koral_system_error_snapshot_text(void) {
    return (uint8_t*)s_system_error_snapshot_text;
}

// The `last_error_message()` surface. Windows: prefer the recorded Win32 error
// rendered as text (the spawn/fs paths record it at the failing call); fall
// back to `strerror(errno)` for CRT failures. POSIX: errno is the only source.
// The record is one-shot -- after a read it clears, so a later read cannot
// repeat a stale Win32 story over a fresh errno.
#ifdef _WIN32
uint8_t* __koral_last_error_text(void) {
    static _Thread_local char output[512];
    const char* detail = NULL;
    if (s_custom_error_text[0] != '\0') {
        detail = s_custom_error_text;
    } else if (s_errno_last_error != 0) {
        detail = s_errno_last_error_text[0] != '\0'
            ? s_errno_last_error_text
            : strerror((int)s_errno_last_error);
    } else if (s_win32_last_error != 0) {
        detail = s_win32_last_error_detail;
    } else if (s_winsock_last_error != 0) {
        detail = s_winsock_last_error_detail;
    }
    if (detail != NULL) {
        size_t i = 0;
        for (; detail[i] && i + 1 < sizeof(output); i++) {
            output[i] = detail[i];
        }
        output[i] = '\0';
        __koral_clear_error_snapshots();
        return (uint8_t*)output;
    }
    return (uint8_t*)strerror(errno);
}
#else
uint8_t* __koral_last_error_text(void) {
    // Same contract as the Win32 side: a recorded custom message (socket
    // timeouts and other refusal surfaces without a natural errno) wins and
    // is cleared once read; otherwise render the C errno.
    static _Thread_local char output[256];
    const char* detail = NULL;
    if (s_custom_error_text[0] != '\0') {
        detail = s_custom_error_text;
    } else if (s_errno_last_error != 0) {
        detail = s_errno_last_error_text[0] != '\0'
            ? s_errno_last_error_text
            : strerror((int)s_errno_last_error);
    }
    if (detail != NULL) {
        size_t i = 0;
        for (; detail[i] && i + 1 < sizeof(output); i++) {
            output[i] = detail[i];
        }
        output[i] = '\0';
        __koral_clear_error_snapshots();
        return (uint8_t*)output;
    }
    return (uint8_t*)strerror(errno);
}
#endif

// ============================================================================
// File helpers (stdlib wrappers)
// ============================================================================

int32_t __koral_remove(const uint8_t* path) {
    int32_t rc = (int32_t)remove((const char*)path);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
}

int32_t __koral_rename(const uint8_t* old_path, const uint8_t* new_path) {
    int32_t rc = (int32_t)rename((const char*)old_path, (const char*)new_path);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
}

uint8_t* __koral_getenv(const uint8_t* name) {
#ifdef _WIN32
    // Wide lookup with a WTF-8 hand-back: the raw bytes of a lone-surrogate
    // value survive, and a strict UTF-8 read of them fails exactly like a raw
    // invalid byte string on POSIX. The result lives in a per-thread buffer
    // until that thread's next lookup (the POSIX shape points into environ
    // and is equally only valid until the next mutation).
    wchar_t* wname = koral_wtf8_to_wide((const char*)name);
    if (!wname) return NULL;
    DWORD need = GetEnvironmentVariableW(wname, NULL, 0);
    if (need == 0) {
        free(wname);
        return NULL;
    }
    wchar_t* wvalue = (wchar_t*)malloc((size_t)need * sizeof(wchar_t));
    if (!wvalue) {
        free(wname);
        return NULL;
    }
    DWORD got = GetEnvironmentVariableW(wname, wvalue, need);
    free(wname);
    if (got == 0 || got >= need) {
        free(wvalue);
        return NULL;
    }
    char* value = koral_wtf8_from_wide(wvalue);
    free(wvalue);
    if (!value) return NULL;
    static _Thread_local char* tls_env_value = NULL;
    free(tls_env_value);
    tls_env_value = value;
    return (uint8_t*)tls_env_value;
#else
    return (uint8_t*)getenv((const char*)name);
#endif
}

int32_t __koral_system(const uint8_t* command) {
    return (int32_t)system((const char*)command);
}

// ============================================================================
// Time helpers
// ============================================================================

void __koral_monotonic_now(int64_t* out_secs, int64_t* out_nanos) {
#if defined(_WIN32) || defined(_WIN64)
    LARGE_INTEGER freq, counter;
    if (QueryPerformanceFrequency(&freq) && QueryPerformanceCounter(&counter) && freq.QuadPart > 0) {
        *out_secs = counter.QuadPart / freq.QuadPart;
        *out_nanos = (int64_t)((counter.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
    } else {
        *out_secs = 0;
        *out_nanos = 0;
    }
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        *out_secs = (int64_t)ts.tv_sec;
        *out_nanos = (int64_t)ts.tv_nsec;
    } else {
        *out_secs = 0;
        *out_nanos = 0;
    }
#endif
}

void __koral_wallclock_now(int64_t* out_secs, int64_t* out_nanos) {
#if defined(_WIN32) || defined(_WIN64)
    // Windows FILETIME epoch: 1601-01-01, Unix epoch: 1970-01-01
    // Difference: 11644473600 seconds = 116444736000000000 * 100ns
    static const int64_t EPOCH_DIFF = 116444736000000000LL;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    int64_t ticks = ((int64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    ticks -= EPOCH_DIFF;
    *out_secs = ticks / 10000000LL;
    *out_nanos = (ticks % 10000000LL) * 100LL;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        *out_secs = (int64_t)ts.tv_sec;
        *out_nanos = (int64_t)ts.tv_nsec;
    } else {
        *out_secs = 0;
        *out_nanos = 0;
    }
#endif
}

void __koral_local_timezone_offset(int32_t* out_offset_secs) {
#if defined(_WIN32) || defined(_WIN64)
    TIME_ZONE_INFORMATION tzi;
    DWORD result = GetTimeZoneInformation(&tzi);
    if (result == TIME_ZONE_ID_INVALID) {
        *out_offset_secs = 0;
    } else {
        // Bias is in minutes, west-positive. We want east-positive seconds.
        int32_t bias = (int32_t)tzi.Bias;
        if (result == TIME_ZONE_ID_DAYLIGHT) {
            bias += (int32_t)tzi.DaylightBias;
        } else if (result == TIME_ZONE_ID_STANDARD) {
            bias += (int32_t)tzi.StandardBias;
        }
        *out_offset_secs = -bias * 60;
    }
#else
    time_t now = time(NULL);
    struct tm local;
    if (localtime_r(&now, &local) != NULL) {
        *out_offset_secs = (int32_t)local.tm_gmtoff;
    } else {
        *out_offset_secs = 0;
    }
#endif
}

int32_t __koral_local_timezone_name(char* buf, int32_t buf_size) {
    if (buf_size <= 0) return 0;
    buf[0] = '\0';

#if defined(_WIN32) || defined(_WIN64)
    TIME_ZONE_INFORMATION tzi;
    DWORD result = GetTimeZoneInformation(&tzi);
    if (result != TIME_ZONE_ID_INVALID) {
        // Convert wide string to narrow (ASCII subset)
        const WCHAR* src = (result == TIME_ZONE_ID_DAYLIGHT) ? tzi.DaylightName : tzi.StandardName;
        int i = 0;
        while (src[i] && i < buf_size - 1) {
            buf[i] = (char)(src[i] & 0x7F);
            i++;
        }
        buf[i] = '\0';
        return i;
    }
    return 0;
#else
    // Priority 1: $TZ environment variable
    const char* tz_env = getenv("TZ");
    if (tz_env && tz_env[0] != '\0') {
        // Skip leading ':' if present (POSIX convention)
        const char* name = tz_env;
        if (name[0] == ':') name++;
        // Check if it looks like an IANA name (contains '/')
        if (strchr(name, '/') != NULL) {
            int len = (int)strlen(name);
            if (len >= buf_size) len = buf_size - 1;
            memcpy(buf, name, len);
            buf[len] = '\0';
            return len;
        }
    }

    // Priority 2: readlink("/etc/localtime")
    char link_buf[256];
    ssize_t link_len = readlink("/etc/localtime", link_buf, sizeof(link_buf) - 1);
    if (link_len > 0) {
        link_buf[link_len] = '\0';
        // Look for "zoneinfo/" in the path
        const char* marker = strstr(link_buf, "zoneinfo/");
        if (marker) {
            const char* iana_name = marker + 9; // strlen("zoneinfo/") == 9
            int len = (int)strlen(iana_name);
            if (len >= buf_size) len = buf_size - 1;
            memcpy(buf, iana_name, len);
            buf[len] = '\0';
            return len;
        }
    }

    return 0;
#endif
}

// ============================================================================
// TZif parser (thread-safe, no global state modification)
// ============================================================================

#if !defined(_WIN32) && !defined(_WIN64)

// Zoneinfo search paths (same order as Go stdlib)
static const char* __koral_zoneinfo_dirs[] = {
    "/usr/share/zoneinfo/",
    "/usr/share/lib/zoneinfo/",
    "/usr/lib/locale/TZ/",
    "/etc/zoneinfo/",
    NULL
};

// Read a big-endian int32 from buffer
static int32_t tzif_read_be32(const uint8_t* p) {
    return (int32_t)(((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 8) | (uint32_t)p[3]);
}

// Read a big-endian int64 from buffer
static int64_t tzif_read_be64(const uint8_t* p) {
    return (int64_t)(((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
                     ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
                     ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
                     ((uint64_t)p[6] << 8) | (uint64_t)p[7]);
}

// Query UTC offset at a given unix_secs from a TZif file.
// Returns 1 on success, 0 on failure.
static int tzif_query_offset(const char* filepath, int64_t unix_secs, int32_t* out_offset) {
    FILE* f = fopen(filepath, "rb");
    if (!f) return 0;

    // Read entire file (TZif files are typically < 4KB)
    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    if (file_size <= 0 || file_size > 128 * 1024) { fclose(f); return 0; }
    fseek(f, 0, SEEK_SET);

    uint8_t* data = (uint8_t*)malloc((size_t)file_size);
    if (!data) { fclose(f); return 0; }
    if ((long)fread(data, 1, (size_t)file_size, f) != file_size) {
        free(data); fclose(f); return 0;
    }
    fclose(f);

    // Validate TZif magic "TZif"
    if (file_size < 44 || memcmp(data, "TZif", 4) != 0) {
        free(data); return 0;
    }

    // Read v1 header to skip v1 data block
    char version = (char)data[4]; // '2', '3', or '\0'
    int32_t v1_isutcnt  = tzif_read_be32(data + 20);
    int32_t v1_isstdcnt = tzif_read_be32(data + 24);
    int32_t v1_leapcnt  = tzif_read_be32(data + 28);
    int32_t v1_timecnt  = tzif_read_be32(data + 32);
    int32_t v1_typecnt  = tzif_read_be32(data + 36);
    int32_t v1_charcnt  = tzif_read_be32(data + 40);

    // v1 data block size: timecnt*4 + timecnt*1 + typecnt*6 + charcnt + leapcnt*8 + isstdcnt + isutcnt
    long v1_datasize = (long)v1_timecnt * 4 + (long)v1_timecnt +
                       (long)v1_typecnt * 6 + (long)v1_charcnt +
                       (long)v1_leapcnt * 8 + (long)v1_isstdcnt + (long)v1_isutcnt;

    // If v2 or v3, skip v1 and parse v2/v3 header
    if (version == '2' || version == '3') {
        long v2_header_offset = 44 + v1_datasize;
        if (v2_header_offset + 44 > file_size) { free(data); return 0; }

        // Validate v2 magic
        if (memcmp(data + v2_header_offset, "TZif", 4) != 0) { free(data); return 0; }

        int32_t v2_leapcnt  = tzif_read_be32(data + v2_header_offset + 28);
        int32_t v2_timecnt  = tzif_read_be32(data + v2_header_offset + 32);
        int32_t v2_typecnt  = tzif_read_be32(data + v2_header_offset + 36);
        int32_t v2_charcnt  = tzif_read_be32(data + v2_header_offset + 40);

        long v2_data_start = v2_header_offset + 44;

        // transition times: v2_timecnt * 8 bytes (int64)
        const uint8_t* trans_times = data + v2_data_start;
        // transition type indices: v2_timecnt * 1 byte
        const uint8_t* trans_types = trans_times + v2_timecnt * 8;
        // ttinfo structs: v2_typecnt * 6 bytes each (int32 utoff, uint8 dst, uint8 idx)
        const uint8_t* ttinfos = trans_types + v2_timecnt;

        // Bounds check
        long needed = v2_data_start + (long)v2_timecnt * 8 + (long)v2_timecnt +
                      (long)v2_typecnt * 6 + (long)v2_charcnt +
                      (long)v2_leapcnt * 12;
        if (needed > file_size) { free(data); return 0; }

        // Binary search for the transition
        int32_t lo = 0, hi = v2_timecnt;
        while (lo < hi) {
            int32_t mid = lo + (hi - lo) / 2;
            int64_t t = tzif_read_be64(trans_times + mid * 8);
            if (t <= unix_secs) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }

        uint8_t type_idx;
        if (lo == 0) {
            // Before all transitions: use first non-DST type, or type 0
            type_idx = 0;
            for (int32_t i = 0; i < v2_typecnt; i++) {
                if (ttinfos[i * 6 + 4] == 0) { // is_dst == 0
                    type_idx = (uint8_t)i;
                    break;
                }
            }
        } else {
            type_idx = trans_types[lo - 1];
        }

        if (type_idx >= (uint8_t)v2_typecnt) { free(data); return 0; }
        *out_offset = tzif_read_be32(ttinfos + type_idx * 6);
        free(data);
        return 1;
    }

    // v1 fallback: use 32-bit transition times
    {
        long v1_data_start = 44;
        const uint8_t* trans_times = data + v1_data_start;
        const uint8_t* trans_types = trans_times + v1_timecnt * 4;
        const uint8_t* ttinfos = trans_types + v1_timecnt;

        long needed = v1_data_start + (long)v1_timecnt * 4 + (long)v1_timecnt +
                      (long)v1_typecnt * 6 + (long)v1_charcnt;
        if (needed > file_size) { free(data); return 0; }

        int32_t lo = 0, hi = v1_timecnt;
        while (lo < hi) {
            int32_t mid = lo + (hi - lo) / 2;
            int64_t t = (int64_t)tzif_read_be32(trans_times + mid * 4);
            if (t <= unix_secs) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }

        uint8_t type_idx;
        if (lo == 0) {
            type_idx = 0;
            for (int32_t i = 0; i < v1_typecnt; i++) {
                if (ttinfos[i * 6 + 4] == 0) {
                    type_idx = (uint8_t)i;
                    break;
                }
            }
        } else {
            type_idx = trans_types[lo - 1];
        }

        if (type_idx >= (uint8_t)v1_typecnt) { free(data); return 0; }
        *out_offset = tzif_read_be32(ttinfos + type_idx * 6);
        free(data);
        return 1;
    }
}

// Build full path to zoneinfo file. Returns 1 if found, 0 if not.
static int tzif_find_file(const char* name, char* path_buf, size_t path_buf_size) {
    for (int i = 0; __koral_zoneinfo_dirs[i] != NULL; i++) {
        int n = snprintf(path_buf, path_buf_size, "%s%s", __koral_zoneinfo_dirs[i], name);
        if (n > 0 && (size_t)n < path_buf_size) {
            struct stat st;
            if (stat(path_buf, &st) == 0 && S_ISREG(st.st_mode)) {
                return 1;
            }
        }
    }
    return 0;
}

#endif // !_WIN32

#if defined(_WIN32) || defined(_WIN64)

// Windows named-timezone support rides the ICU that ships with Windows 10
// (icu.dll), loaded dynamically -- no SDK header, no import library, and a
// machine without it degrades to "unknown timezone" exactly like the
// zoneinfo-less state it replaces. ucal_open takes an IANA id, ucal_setMillis
// positions the calendar at a UTC instant, and ucal_get reports the zone and
// DST offsets that apply there (both in milliseconds).
typedef void* KoralUCalendar;
typedef int32_t KoralUError;
typedef KoralUCalendar (__cdecl *KoralUCalOpenFn)(const wchar_t*, int32_t, const char*, int, KoralUError*);
typedef void (__cdecl *KoralUCalCloseFn)(KoralUCalendar);
typedef void (__cdecl *KoralUCalSetMillisFn)(KoralUCalendar, double, KoralUError*);
typedef int32_t (__cdecl *KoralUCalGetFn)(KoralUCalendar, int, KoralUError*);
typedef int32_t (__cdecl *KoralUCalGetTzIdFn)(KoralUCalendar, wchar_t*, int32_t, KoralUError*);

typedef struct {
    KoralUCalOpenFn open;
    KoralUCalCloseFn close;
    KoralUCalSetMillisFn set_millis;
    KoralUCalGetFn get;
    KoralUCalGetTzIdFn get_tzid;
    int attempted;
    int available;
} KoralIcuApi;

static KoralIcuApi g_koral_icu;

#define KORAL_UCAL_ZONE_OFFSET 15
#define KORAL_UCAL_DST_OFFSET 16

static int koral_icu_load(void) {
    if (g_koral_icu.attempted) return g_koral_icu.available;
    g_koral_icu.attempted = 1;
    HMODULE m = LoadLibraryW(L"icu.dll");
    if (!m) return 0;
    g_koral_icu.open = (KoralUCalOpenFn)(void*)GetProcAddress(m, "ucal_open");
    g_koral_icu.close = (KoralUCalCloseFn)(void*)GetProcAddress(m, "ucal_close");
    g_koral_icu.set_millis = (KoralUCalSetMillisFn)(void*)GetProcAddress(m, "ucal_setMillis");
    g_koral_icu.get = (KoralUCalGetFn)(void*)GetProcAddress(m, "ucal_get");
    g_koral_icu.get_tzid = (KoralUCalGetTzIdFn)(void*)GetProcAddress(m, "ucal_getTimeZoneID");
    g_koral_icu.available = g_koral_icu.open && g_koral_icu.close
        && g_koral_icu.set_millis && g_koral_icu.get && g_koral_icu.get_tzid;
    return g_koral_icu.available;
}

/// Open `name` as an IANA zone, or NULL when the name does not resolve.
/// ucal_open FALLS BACK to the default zone for an unknown ID without
/// reporting an error, so the calendar's own ID is what proves the name.
static KoralUCalendar koral_icu_open_zone(const char* name) {
    if (!koral_icu_load()) return NULL;
    wchar_t* wname = __koral_utf8_to_wide(name);
    if (!wname) return NULL;
    KoralUError st = 0;
    KoralUCalendar cal = g_koral_icu.open(wname, -1, NULL, 0 /* UCAL_DEFAULT */, &st);
    if (st != 0 || !cal) {
        free(wname);
        if (cal) g_koral_icu.close(cal);
        return NULL;
    }
    wchar_t id[128];
    KoralUError st2 = 0;
    int32_t len = g_koral_icu.get_tzid(cal, id, 128, &st2);
    int ok = (st2 == 0 && len == (int32_t)wcslen(wname) && wcsncmp(id, wname, (size_t)len) == 0);
    free(wname);
    if (!ok) {
        g_koral_icu.close(cal);
        return NULL;
    }
    return cal;
}

#endif // _WIN32 named timezone helpers

int32_t __koral_timezone_name_exists(const char* name) {
#if defined(_WIN32) || defined(_WIN64)
    if (!name || name[0] == '\0') return 0;
    KoralUCalendar cal = koral_icu_open_zone(name);
    if (!cal) return 0;
    g_koral_icu.close(cal);
    return 1;
#else
    if (!name || name[0] == '\0') return 0;
    char path[512];
    return tzif_find_file(name, path, sizeof(path)) ? 1 : 0;
#endif
}

void __koral_timezone_offset_at(const char* name, int64_t unix_secs, int32_t* out_offset_secs) {
#if defined(_WIN32) || defined(_WIN64)
    if (!name || name[0] == '\0') {
        // Empty name means the local timezone.
        __koral_local_timezone_offset(out_offset_secs);
        return;
    }
    KoralUCalendar cal = koral_icu_open_zone(name);
    if (!cal) {
        *out_offset_secs = 0;
        return;
    }
    KoralUError st = 0;
    g_koral_icu.set_millis(cal, (double)unix_secs * 1000.0, &st);
    int32_t zone_off = g_koral_icu.get(cal, KORAL_UCAL_ZONE_OFFSET, &st);
    int32_t dst_off = g_koral_icu.get(cal, KORAL_UCAL_DST_OFFSET, &st);
    g_koral_icu.close(cal);
    *out_offset_secs = (st == 0) ? (zone_off + dst_off) / 1000 : 0;
#else
    *out_offset_secs = 0;

    if (!name || name[0] == '\0') {
        // Empty name means local timezone — use /etc/localtime
        if (tzif_query_offset("/etc/localtime", unix_secs, out_offset_secs)) {
            return;
        }
        // Fallback to localtime_r for local timezone
        time_t t = (time_t)unix_secs;
        struct tm local;
        if (localtime_r(&t, &local) != NULL) {
            *out_offset_secs = (int32_t)local.tm_gmtoff;
        }
        return;
    }

    // Named timezone: find and parse TZif file
    char path[512];
    if (tzif_find_file(name, path, sizeof(path))) {
        tzif_query_offset(path, unix_secs, out_offset_secs);
    }
#endif
}

// ============================================================================
// Math wrapper functions (Float64 / double)
// ============================================================================
double __koral_f64_sqrt(double x) { return sqrt(x); }
double __koral_f64_frexp(double x, int32_t* out_exp) {
    int e = 0;
    double m = frexp(x, &e);
    *out_exp = (int32_t)e;
    return m;
}
double __koral_f64_ldexp(double x, int32_t exp) { return ldexp(x, (int)exp); }
double __koral_f64_nextafter(double from, double to) { return nextafter(from, to); }
double __koral_f64_cbrt(double x) { return cbrt(x); }
double __koral_f64_pow(double x, double y) { return pow(x, y); }
double __koral_f64_hypot(double x, double y) { return hypot(x, y); }
double __koral_f64_exp(double x) { return exp(x); }
double __koral_f64_exp2(double x) { return exp2(x); }
double __koral_f64_expm1(double x) { return expm1(x); }
double __koral_f64_log(double x) { return log(x); }
double __koral_f64_log2(double x) { return log2(x); }
double __koral_f64_log10(double x) { return log10(x); }
double __koral_f64_log1p(double x) { return log1p(x); }
double __koral_f64_sin(double x) { return sin(x); }
double __koral_f64_cos(double x) { return cos(x); }
double __koral_f64_tan(double x) { return tan(x); }
double __koral_f64_asin(double x) { return asin(x); }
double __koral_f64_acos(double x) { return acos(x); }
double __koral_f64_atan(double x) { return atan(x); }
double __koral_f64_atan2(double y, double x) { return atan2(y, x); }
double __koral_f64_sinh(double x) { return sinh(x); }
double __koral_f64_cosh(double x) { return cosh(x); }
double __koral_f64_tanh(double x) { return tanh(x); }
double __koral_f64_asinh(double x) { return asinh(x); }
double __koral_f64_acosh(double x) { return acosh(x); }
double __koral_f64_atanh(double x) { return atanh(x); }
double __koral_f64_floor(double x) { return floor(x); }
double __koral_f64_ceil(double x) { return ceil(x); }
double __koral_f64_round(double x) { return round(x); }
double __koral_f64_trunc(double x) { return trunc(x); }
double __koral_f64_fabs(double x) { return fabs(x); }
double __koral_f64_copysign(double x, double y) { return copysign(x, y); }
double __koral_f64_fmod(double x, double y) { return fmod(x, y); }
double __koral_f64_fma(double x, double y, double z) { return fma(x, y, z); }
double __koral_f64_erf(double x) { return erf(x); }
double __koral_f64_erfc(double x) { return erfc(x); }
double __koral_f64_tgamma(double x) { return tgamma(x); }
double __koral_f64_lgamma(double x) { return lgamma(x); }

// ============================================================================
// Math wrapper functions (Float32 / float)
// ============================================================================
float __koral_f32_sqrt(float x) { return sqrtf(x); }
float __koral_f32_cbrt(float x) { return cbrtf(x); }
float __koral_f32_pow(float x, float y) { return powf(x, y); }
float __koral_f32_hypot(float x, float y) { return hypotf(x, y); }
float __koral_f32_exp(float x) { return expf(x); }
float __koral_f32_exp2(float x) { return exp2f(x); }
float __koral_f32_expm1(float x) { return expm1f(x); }
float __koral_f32_log(float x) { return logf(x); }
float __koral_f32_log2(float x) { return log2f(x); }
float __koral_f32_log10(float x) { return log10f(x); }
float __koral_f32_log1p(float x) { return log1pf(x); }
float __koral_f32_sin(float x) { return sinf(x); }
float __koral_f32_cos(float x) { return cosf(x); }
float __koral_f32_tan(float x) { return tanf(x); }
float __koral_f32_asin(float x) { return asinf(x); }
float __koral_f32_acos(float x) { return acosf(x); }
float __koral_f32_atan(float x) { return atanf(x); }
float __koral_f32_atan2(float y, float x) { return atan2f(y, x); }
float __koral_f32_sinh(float x) { return sinhf(x); }
float __koral_f32_cosh(float x) { return coshf(x); }
float __koral_f32_tanh(float x) { return tanhf(x); }
float __koral_f32_asinh(float x) { return asinhf(x); }
float __koral_f32_acosh(float x) { return acoshf(x); }
float __koral_f32_atanh(float x) { return atanhf(x); }
float __koral_f32_floor(float x) { return floorf(x); }
float __koral_f32_ceil(float x) { return ceilf(x); }
float __koral_f32_round(float x) { return roundf(x); }
float __koral_f32_frexp(float x, int32_t* out_exp) {
    int e = 0;
    float m = frexpf(x, &e);
    *out_exp = (int32_t)e;
    return m;
}
float __koral_f32_ldexp(float x, int32_t exp) { return ldexpf(x, (int)exp); }
float __koral_f32_nextafter(float from, float to) { return nextafterf(from, to); }
float __koral_f32_trunc(float x) { return truncf(x); }
float __koral_f32_fabs(float x) { return fabsf(x); }
float __koral_f32_copysign(float x, float y) { return copysignf(x, y); }
float __koral_f32_fmod(float x, float y) { return fmodf(x, y); }
float __koral_f32_fma(float x, float y, float z) { return fmaf(x, y, z); }
float __koral_f32_erf(float x) { return erff(x); }
float __koral_f32_erfc(float x) { return erfcf(x); }
float __koral_f32_tgamma(float x) { return tgammaf(x); }
float __koral_f32_lgamma(float x) { return lgammaf(x); }

// ============================================================================
// Random: system entropy source
// ============================================================================

#if defined(_WIN32) || defined(_WIN64)

#include <bcrypt.h>
// Link with bcrypt.lib (MSVC) or -lbcrypt (MinGW)

int32_t __koral_random_fill(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return -1;
    NTSTATUS status = BCryptGenRandom(NULL, buf, (ULONG)len,
                                      BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return (status >= 0) ? 0 : -1;
}

#elif defined(__APPLE__)

#include <stdlib.h>

int32_t __koral_random_fill(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return -1;
    arc4random_buf(buf, (size_t)len);
    return 0;
}

#else
// Linux / other POSIX

#include <sys/types.h>
#include <fcntl.h>

// Try getrandom() first (Linux 3.17+), fall back to /dev/urandom
#if defined(__linux__)
#include <sys/syscall.h>
#endif

static int __koral_random_fill_urandom(uint8_t* buf, int32_t len) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    int32_t remaining = len;
    while (remaining > 0) {
        ssize_t n = read(fd, buf + (len - remaining), (size_t)remaining);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        remaining -= (int32_t)n;
    }
    close(fd);
    return 0;
}

int32_t __koral_random_fill(uint8_t* buf, int32_t len) {
    if (!buf || len <= 0) return -1;
#if defined(__linux__) && defined(SYS_getrandom)
    int32_t remaining = len;
    while (remaining > 0) {
        long ret = syscall(SYS_getrandom, buf + (len - remaining),
                           (size_t)remaining, 0);
        if (ret < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOSYS) {
                // getrandom not available, fall back to /dev/urandom
                return __koral_random_fill_urandom(buf, len);
            }
            return -1;
        }
        remaining -= (int32_t)ret;
    }
    return 0;
#else
    return __koral_random_fill_urandom(buf, len);
#endif
}

#endif


// ============================================================================
// OS module: File metadata, permissions, links, locking
// ============================================================================

// KoralStatResult must match the foreign type declared in Koral
typedef struct {
    int64_t  size;
    int32_t  file_type;         // 0=regular, 1=directory, 2=symlink, 3=other
    uint32_t permissions;       // Unix permission bits (low 9 bits)
    int64_t  modified_secs;
    int64_t  modified_nanos;
    int64_t  accessed_secs;
    int64_t  accessed_nanos;
    int64_t  created_secs;
    int64_t  created_nanos;
} KoralStatResult;

#if defined(_WIN32) || defined(_WIN64)

// --- Windows implementations ---

static void __koral_fill_stat_result(struct _stat64* st, KoralStatResult* out) {
    out->size = (int64_t)st->st_size;
    if (st->st_mode & _S_IFREG)      out->file_type = 0;
    else if (st->st_mode & _S_IFDIR)  out->file_type = 1;
    else                               out->file_type = 3;
    out->permissions = (uint32_t)(st->st_mode & 0777);
    out->modified_secs = (int64_t)st->st_mtime;
    out->modified_nanos = 0;
    out->accessed_secs = (int64_t)st->st_atime;
    out->accessed_nanos = 0;
    out->created_secs = (int64_t)st->st_ctime;
    out->created_nanos = 0;
}

// --- POSIX-style path walking for the Windows file APIs -------------------
//
// The Win32 path layer flattens `..` against the WRITTEN path before anything
// opens -- and so does the NT namespace underneath it -- so `link/../target`
// misses the symlink's target directory instead of walking out through it.
// The walk below resolves `.` and `..` the POSIX way (and follows symlinks
// for every component that has a successor) before the path is handed on.
// Only paths that actually carry a `..` component pay for it.
//
// A symlink TARGET is a name stored verbatim in the link and never goes
// through here; and the FINAL component of a path is left for the OS to
// resolve, so removing a symlink root removes the link, never its target.

/// Read a reparse point's stored target into `out` (wide, NUL-terminated).
/// Returns the length in WCHARs, or -1. The PrintName is the spelling the
/// writer saw; a relative link may leave it empty, in which case the
/// substitute name is the link text.
static int koral_win_readlink_w(
    const wchar_t* wpath, wchar_t* out, int out_cap, int record_error) {
    HANDLE h = CreateFileW(wpath, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (record_error) __koral_win_record_error(GetLastError());
        return -1;
    }
    unsigned char raw[16384 + 64];
    DWORD returned = 0;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, raw, sizeof(raw), &returned, NULL)) {
        DWORD error = GetLastError();
        CloseHandle(h);
        if (record_error) __koral_win_record_error(error);
        return -1;
    }
    CloseHandle(h);
    if (returned < 16) {
        if (record_error) __koral_win_record_error(ERROR_INVALID_DATA);
        return -1;
    }
    DWORD tag = *(DWORD*)raw;
    USHORT sub_off = *(USHORT*)(raw + 8);
    USHORT sub_len = *(USHORT*)(raw + 10);
    USHORT print_off = *(USHORT*)(raw + 12);
    USHORT print_len = *(USHORT*)(raw + 14);
    if (tag != IO_REPARSE_TAG_SYMLINK && tag != IO_REPARSE_TAG_MOUNT_POINT) {
        if (record_error) __koral_win_record_error(ERROR_NOT_A_REPARSE_POINT);
        return -1;
    }
    unsigned char* names_base = raw + 8 + (tag == IO_REPARSE_TAG_SYMLINK ? 12 : 8);
    const WCHAR* name = NULL;
    int name_wchars = 0;
    if (print_len > 0) {
        name = (const WCHAR*)(names_base + print_off);
        name_wchars = print_len / sizeof(WCHAR);
    } else if (sub_len > 0) {
        name = (const WCHAR*)(names_base + sub_off);
        name_wchars = sub_len / sizeof(WCHAR);
    } else {
        if (record_error) __koral_win_record_error(ERROR_INVALID_DATA);
        return -1;
    }
    if (name_wchars >= out_cap) {
        if (record_error) __koral_win_record_error(ERROR_MORE_DATA);
        return -1;
    }
    memcpy(out, name, name_wchars * sizeof(WCHAR));
    out[name_wchars] = L'\0';
    for (wchar_t* q = out; *q; q++) {
        if (*q == L'\\') *q = L'/';
    }
    return name_wchars;
}

/// The root of an absolute path: `X:\`, `\\server\share\`, or the `\\?\`
/// spellings of those. Returns its length in WCHARs, or 0 when unrecognised.
static size_t koral_win_path_root_len(const wchar_t* abs) {
    const wchar_t* p = abs;
    if (p[0] == L'\\' && p[1] == L'\\' && p[2] == L'?' && p[3] == L'\\') {
        if (p[4] == L'U' && p[5] == L'N' && p[6] == L'C' && p[7] == L'\\') p += 8;
        else p += 4;
    }
    if (p[0] && p[1] == L':') {
        return (size_t)(p - abs) + 3;
    }
    if (p[0] == L'\\' && p[1] == L'\\') {
        const wchar_t* q = p + 2;
        while (*q && *q != L'\\') q++;
        if (*q) q++;
        while (*q && *q != L'\\') q++;
        if (*q) q++;
        return (size_t)(q - abs);
    }
    return 0;
}

wchar_t* __koral_win_wcsdup(const wchar_t* s) {
    size_t n = wcslen(s);
    wchar_t* out = (wchar_t*)malloc((n + 1) * sizeof(wchar_t));
    if (!out) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    memcpy(out, s, (n + 1) * sizeof(wchar_t));
    return out;
}

/// Join `root` and the component stack back into one path.
static wchar_t* koral_win_join_path(const wchar_t* root, wchar_t** comps, size_t n) {
    size_t total = wcslen(root) + 1;
    for (size_t i = 0; i < n; i++) total += wcslen(comps[i]) + 1;
    wchar_t* out = (wchar_t*)malloc(total * sizeof(wchar_t));
    if (!out) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    size_t len = wcslen(root);
    memcpy(out, root, len * sizeof(wchar_t));
    for (size_t i = 0; i < n; i++) {
        if (len > 0 && out[len - 1] != L'\\') out[len++] = L'\\';
        size_t cl = wcslen(comps[i]);
        memcpy(out + len, comps[i], (cl + 1) * sizeof(wchar_t));
        len += cl;
    }
    return out;
}

static wchar_t* koral_win_resolve_dots_budget(const wchar_t* abs, int budget);

static wchar_t* koral_win_resolve_dots_budget(const wchar_t* abs, int budget) {
    size_t root_len = koral_win_path_root_len(abs);
    if (root_len == 0) return __koral_win_wcsdup(abs);

    wchar_t* root = (wchar_t*)malloc((root_len + 1) * sizeof(wchar_t));
    if (!root) return __koral_win_wcsdup(abs);
    memcpy(root, abs, root_len * sizeof(wchar_t));
    root[root_len] = L'\0';

    // The stack owns every component it holds; `..` frees the top.
    size_t cap = wcslen(abs) + 2;
    wchar_t** stack = (wchar_t**)malloc(cap * sizeof(wchar_t*));
    if (!stack) { free(root); return __koral_win_wcsdup(abs); }
    size_t st = 0;

    const wchar_t* c = abs + root_len;
    while (*c) {
        while (*c == L'\\') c++;
        if (!*c) break;
        const wchar_t* s = c;
        while (*c && *c != L'\\') c++;
        size_t clen = (size_t)(c - s);
        if (clen == 1 && s[0] == L'.') continue;
        wchar_t* comp = (wchar_t*)malloc((clen + 1) * sizeof(wchar_t));
        if (!comp) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            break;
        }
        memcpy(comp, s, clen * sizeof(wchar_t));
        comp[clen] = L'\0';

        if (clen == 2 && comp[0] == L'.' && comp[1] == L'.') {
            if (st > 0) free(stack[--st]);
            free(comp);
            continue;
        }

        // Follow a symlink for every component that has a successor: `..`
        // after one must move to the parent of the link's TARGET.
        int has_successor = (*c != L'\0');
        if (has_successor && budget > 0) {
            stack[st] = comp;  // temporarily, to build the candidate
            wchar_t* candidate = koral_win_join_path(root, stack, st + 1);
            wchar_t target[2048];
            int is_link = candidate
                && koral_win_readlink_w(candidate, target, 2048, 0) > 0;
            wchar_t* resolved = NULL;
            if (is_link) {
                {
                    // (kept as a bare block: the body below was the success
                    // arm of the readlink test, which `is_link` now carries)
                    for (wchar_t* q = target; *q; q++) {
                        if (*q == L'/') *q = L'\\';
                    }
                    wchar_t* abs_target = NULL;
                    if ((target[0] && target[1] == L':')
                        || (target[0] == L'\\' && target[1] == L'\\')) {
                        abs_target = __koral_win_wcsdup(target);
                    } else {
                        wchar_t* dir = koral_win_join_path(root, stack, st);
                        size_t dl = dir ? wcslen(dir) : 0;
                        size_t tl = wcslen(target);
                        abs_target = (wchar_t*)malloc((dl + 1 + tl + 1) * sizeof(wchar_t));
                        if (!abs_target) {
                            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                        }
                        if (abs_target && dir) {
                            memcpy(abs_target, dir, dl * sizeof(wchar_t));
                            abs_target[dl] = L'\\';
                            memcpy(abs_target + dl + 1, target, (tl + 1) * sizeof(wchar_t));
                        } else if (abs_target) {
                            abs_target[0] = L'\0';
                        }
                        free(dir);
                    }
                    if (abs_target) {
                        resolved = koral_win_resolve_dots_budget(abs_target, budget - 1);
                        free(abs_target);
                    }
                }
            }
            free(candidate);
            if (resolved) {
                // Splice the resolved location in place of the link: the
                // stack and root become the resolved path's own.
                size_t rroot = koral_win_path_root_len(resolved);
                for (size_t i = 0; i <= st; i++) free(stack[i]);  // includes comp
                st = 0;
                free(root);
                root = (wchar_t*)malloc((rroot + 1) * sizeof(wchar_t));
                if (root) {
                    memcpy(root, resolved, rroot * sizeof(wchar_t));
                    root[rroot] = L'\0';
                } else {
                    __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                    root = __koral_win_wcsdup(L"");
                }
                const wchar_t* rc = resolved + rroot;
                while (*rc && st < cap) {
                    while (*rc == L'\\') rc++;
                    if (!*rc) break;
                    const wchar_t* rs = rc;
                    while (*rc && *rc != L'\\') rc++;
                    size_t rl = (size_t)(rc - rs);
                    wchar_t* rp = (wchar_t*)malloc((rl + 1) * sizeof(wchar_t));
                    if (!rp) {
                        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                        break;
                    }
                    memcpy(rp, rs, rl * sizeof(wchar_t));
                    rp[rl] = L'\0';
                    stack[st++] = rp;
                }
                free(resolved);
                continue;
            }
        }
        stack[st++] = comp;
    }

    wchar_t* out = koral_win_join_path(root, stack, st);
    for (size_t i = 0; i < st; i++) free(stack[i]);
    free(stack);
    free(root);
    return out ? out : __koral_win_wcsdup(abs);
}

static wchar_t* koral_win_resolve_dots(const wchar_t* abs) {
    return koral_win_resolve_dots_budget(abs, 40);
}

/// Route a filesystem path through the `\\?\` namespace UNNORMALIZED, with
/// `.`/`..` resolved POSIX-style first by the walk above. Forward slashes
/// become backslashes (the prefix takes them literally) and a relative path
/// is anchored at the current directory.
static wchar_t* __koral_win_widen_path(const char* path) {
    if (!path) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return NULL;
    }
    wchar_t* wpath = __koral_utf8_to_wide(path);
    if (!wpath) return NULL;
    for (wchar_t* p = wpath; *p; p++) {
        if (*p == L'/') *p = L'\\';
    }
    if (wpath[0] == L'\\' && wpath[1] == L'\\' && wpath[2] == L'?' && wpath[3] == L'\\') {
        return wpath;  // already namespaced
    }
    int rooted = (wpath[0] == L'\\' && wpath[1] == L'\\');
    int drive_abs = (wpath[1] == L':' && (wpath[2] == L'\\' || wpath[2] == L'\0'));
    wchar_t* joined = wpath;
    if (!(rooted || drive_abs)) {
        DWORD need = GetCurrentDirectoryW(0, NULL);
        if (need == 0) { __koral_win_record_error(GetLastError()); free(wpath); return NULL; }
        wchar_t* cwd = (wchar_t*)malloc(need * sizeof(wchar_t));
        if (!cwd) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            free(wpath);
            return NULL;
        }
        DWORD got = GetCurrentDirectoryW(need, cwd);
        if (got == 0 || got >= need) {
            DWORD cwd_err = got == 0
                ? GetLastError()
                : ERROR_INSUFFICIENT_BUFFER;
            free(cwd); free(wpath);
            __koral_win_record_error(cwd_err);
            return NULL;
        }
        size_t cl = wcslen(cwd), wl = wcslen(wpath);
        joined = (wchar_t*)malloc((cl + 1 + wl + 1) * sizeof(wchar_t));
        if (!joined) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            free(cwd);
            free(wpath);
            return NULL;
        }
        memcpy(joined, cwd, cl * sizeof(wchar_t));
        joined[cl] = L'\\';
        memcpy(joined + cl + 1, wpath, (wl + 1) * sizeof(wchar_t));
        free(cwd);
        free(wpath);
    }
    // `.`/`..` need the POSIX walk -- the `\\?\` namespace takes the spelling
    // literally and refuses either component; a path without them passes
    // straight through.
    {
        int has_dots = 0;
        const wchar_t* q = joined;
        while (*q) {
            while (*q == L'\\') q++;
            const wchar_t* cs = q;
            while (*q && *q != L'\\') q++;
            size_t cs_len = (size_t)(q - cs);
            if ((cs_len == 2 && cs[0] == L'.' && cs[1] == L'.')
                || (cs_len == 1 && cs[0] == L'.')) {
                has_dots = 1;
                break;
            }
        }
        if (has_dots) {
            wchar_t* resolved = koral_win_resolve_dots(joined);
            if (resolved) {
                free(joined);
                joined = resolved;
            }
        }
    }
    const wchar_t* prefix = L"\\\\?\\";
    size_t skip = 0;
    if (joined[0] == L'\\' && joined[1] == L'\\') {
        prefix = L"\\\\?\\UNC\\";  // network: \\server\share -> \\?\UNC\server\share
        skip = 2;
    }
    size_t pl = wcslen(prefix), il = wcslen(joined);
    wchar_t* out = (wchar_t*)malloc((pl + il - skip + 1) * sizeof(wchar_t));
    if (!out) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        free(joined);
        return NULL;
    }
    memcpy(out, prefix, pl * sizeof(wchar_t));
    memcpy(out + pl, joined + skip, (il - skip + 1) * sizeof(wchar_t));
    free(joined);
    return out;
}

int32_t __koral_stat(const uint8_t* path, KoralStatResult* out) {
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    struct _stat64 st;
    int rc = _wstat64(wpath, &st);
    int error = rc == 0 ? 0 : errno;
    free(wpath);
    if (rc != 0) {
        __koral_errno_record_error(error);
        return -1;
    }
    __koral_fill_stat_result(&st, out);
    return 0;
}

int32_t __koral_lstat(const uint8_t* path, KoralStatResult* out) {
    // Windows has no symlink-aware lstat; fall back to stat
    return __koral_stat(path, out);
}

int32_t __koral_fstat(int32_t fd, KoralStatResult* out) {
    struct _stat64 st;
    if (_fstat64(fd, &st) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    __koral_fill_stat_result(&st, out);
    return 0;
}

int32_t __koral_chmod(const uint8_t* path, uint32_t mode) {
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    int rc = _wchmod(wpath, (int)(mode & 0777));
    int error = rc == 0 ? 0 : errno;
    free(wpath);
    if (rc != 0) __koral_errno_record_error(error);
    return rc == 0 ? 0 : -1;
}

// Set both access and modification times (Go os.Chtimes shape). The Unix
// epoch sits 11644473600s after the FILETIME epoch (1601-01-01).
int32_t __koral_set_file_times(const uint8_t* path, int64_t a_secs, int64_t a_nanos,
                               int64_t m_secs, int64_t m_nanos) {
    if (a_nanos < 0 || a_nanos >= 1000000000L || m_nanos < 0 || m_nanos >= 1000000000L) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return -1;
    }
    const ULONGLONG unix_epoch = 11644473600ULL;
    if ((a_secs < 0 && (ULONGLONG)(-a_secs) > unix_epoch) ||
        (m_secs < 0 && (ULONGLONG)(-m_secs) > unix_epoch)) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return -1;
    }
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    HANDLE h = CreateFileW(wpath, FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    ULONGLONG a_ticks = ((ULONGLONG)a_secs + unix_epoch) * 10000000ULL + (ULONGLONG)(a_nanos / 100);
    ULONGLONG m_ticks = ((ULONGLONG)m_secs + unix_epoch) * 10000000ULL + (ULONGLONG)(m_nanos / 100);
    FILETIME at, mt;
    at.dwLowDateTime = (DWORD)(a_ticks & 0xFFFFFFFFULL);
    at.dwHighDateTime = (DWORD)(a_ticks >> 32);
    mt.dwLowDateTime = (DWORD)(m_ticks & 0xFFFFFFFFULL);
    mt.dwHighDateTime = (DWORD)(m_ticks >> 32);
    BOOL ok = SetFileTime(h, NULL, &at, &mt);
    if (!ok) {
        __koral_win_record_error(GetLastError());
    }
    CloseHandle(h);
    return ok ? 0 : -1;
}

// Positioned I/O: the seek cursor is untouched (Go ReaderAt/WriterAt).
// A CRT fd wraps a SYNCHRONOUS file handle, and ReadFile/WriteFile with an
// OVERLAPPED offset on such a handle moves the file pointer along anyway --
// so the pointer is saved and restored around the operation. (The File handle
// contract is TRANSFER, not SHARE: no concurrent user of the same fd races
// the restore.)
int64_t __koral_pread(int32_t fd, uint8_t* buf, uint64_t count, int64_t offset) {
    if (offset < 0) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return -1;
    }
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) {
        __koral_win_record_error(ERROR_INVALID_HANDLE);
        return -1;
    }
    HANDLE h = (HANDLE)raw;
    __int64 saved = _lseeki64(fd, 0, SEEK_CUR);
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)((uint64_t)offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, (DWORD)count, &got, &ov);
    DWORD err = ok ? 0 : GetLastError();
    if (saved >= 0) _lseeki64(fd, saved, SEEK_SET);
    if (!ok) {
        if (err == ERROR_HANDLE_EOF) return 0;
        __koral_win_record_error(err);
        return -1;
    }
    return (int64_t)got;
}

int64_t __koral_pwrite(int32_t fd, const uint8_t* buf, uint64_t count, int64_t offset) {
    if (offset < 0) {
        __koral_win_record_error(ERROR_INVALID_PARAMETER);
        return -1;
    }
    intptr_t raw = _get_osfhandle(fd);
    if (raw == -1) {
        __koral_win_record_error(ERROR_INVALID_HANDLE);
        return -1;
    }
    HANDLE h = (HANDLE)raw;
    __int64 saved = _lseeki64(fd, 0, SEEK_CUR);
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)((uint64_t)offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, buf, (DWORD)count, &wrote, &ov);
    DWORD err = ok ? 0 : GetLastError();
    if (saved >= 0) _lseeki64(fd, saved, SEEK_SET);
    if (!ok) {
        __koral_win_record_error(err);
        return -1;
    }
    return (int64_t)wrote;
}

int32_t __koral_link(const uint8_t* src, const uint8_t* dst) {
    wchar_t* wsrc = __koral_win_widen_path((const char*)src);
    wchar_t* wdst = __koral_win_widen_path((const char*)dst);
    if (!wsrc || !wdst) {
        free(wsrc);
        free(wdst);
        return -1;
    }
    int rc = CreateHardLinkW(wdst, wsrc, NULL) ? 0 : -1;
    DWORD error = rc == 0 ? 0 : GetLastError();
    free(wsrc);
    free(wdst);
    if (rc != 0) __koral_win_record_error(error);
    return rc;
}

int32_t __koral_symlink(const uint8_t* src, const uint8_t* dst) {
    // The TARGET is stored verbatim in the link -- never widened. Only the
    // link's own location goes through path routing.
    wchar_t* wsrc = __koral_utf8_to_wide((const char*)src);
    wchar_t* wdst = __koral_win_widen_path((const char*)dst);
    if (!wsrc || !wdst) {
        free(wsrc);
        free(wdst);
        return -1;
    }
    // Windows cannot resolve a relative reparse target containing '/': the
    // target is stored with backslash separators, and __koral_readlink
    // converts them back to Koral's forward-slash spelling on the way out.
    for (wchar_t* q = wsrc; *q; q++) {
        if (*q == L'/') *q = L'\\';
    }
    DWORD flags = 0;
    // A non-absolute target is stored RELATIVE to the link's own directory,
    // exactly like POSIX symlink(2) -- which needs SYMLINK_FLAG_RELATIVE
    // (0x1); without it Windows resolves the target against the process CWD
    // and bakes that absolute path into the link. The directory probe below
    // therefore resolves a relative target against the link's directory too.
    int target_is_abs = (wsrc[0] && wsrc[1] == L':')
        || (wsrc[0] == L'\\' && wsrc[1] == L'\\');
    if (!target_is_abs) flags |= 0x1;
    wchar_t probe_buf[4096];
    const wchar_t* probe = wsrc;
    {
        size_t dl = 0;
        size_t tl = wcslen(wsrc);
        if (!target_is_abs) {
            dl = wcslen(wdst);
            while (dl > 0 && wdst[dl - 1] != L'\\') dl--;
        }
        if (dl + tl + 1 < 4096) {
            memcpy(probe_buf, wdst, dl * sizeof(wchar_t));
            memcpy(probe_buf + dl, wsrc, (tl + 1) * sizeof(wchar_t));
            for (wchar_t* q = probe_buf + dl; *q; q++) {
                if (*q == L'/') *q = L'\\';
            }
            probe = probe_buf;
        }
    }
    DWORD attrs = GetFileAttributesW(probe);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
        flags = SYMBOLIC_LINK_FLAG_DIRECTORY | (flags & 0x1);
    // ALLOW_UNPRIVILEGED_CREATE (0x2) lets Developer Mode machines create
    // symlinks without elevation. Older systems reject the flag outright, so
    // retry without it before giving up.
    DWORD rc = CreateSymbolicLinkW(wdst, wsrc, flags | 0x2) ? 0 : (DWORD)-1;
    DWORD error = rc == 0 ? 0 : GetLastError();
    if (rc != 0) {
        rc = CreateSymbolicLinkW(wdst, wsrc, flags) ? 0 : (DWORD)-1;
        error = rc == 0 ? 0 : GetLastError();
    }
    free(wsrc);
    free(wdst);
    if (rc != 0) __koral_win_record_error(error);
    return rc;
}

int32_t __koral_readlink(const uint8_t* path, uint8_t* buf, uint64_t buf_size) {
    // The core reads the reparse target; a result equal to buf_size means it
    // did not fit and the caller retries with more room.
    wchar_t wtarget[2048];
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    int wlen = koral_win_readlink_w(wpath, wtarget, 2048, 1);
    free(wpath);
    if (wlen < 0) return -1;
    int needed = WideCharToMultiByte(CP_UTF8, 0, wtarget, wlen, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    if ((uint64_t)needed > buf_size) {
        if (WideCharToMultiByte(
                CP_UTF8, 0, wtarget, wlen,
                (char*)buf, (int)buf_size, NULL, NULL) <= 0) {
            __koral_win_record_error(GetLastError());
            return -1;
        }
        return (int32_t)buf_size;
    }
    int written = WideCharToMultiByte(CP_UTF8, 0, wtarget, wlen, (char*)buf, (int)buf_size, NULL, NULL);
    if (written <= 0) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    return written;
}

int32_t __koral_truncate(const uint8_t* path, int64_t size) {
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    LARGE_INTEGER li;
    li.QuadPart = size;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        DWORD error = GetLastError();
        CloseHandle(h);
        __koral_win_record_error(error);
        return -1;
    }
    CloseHandle(h);
    return 0;
}

int32_t __koral_fsync(int32_t fd) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(ERROR_INVALID_HANDLE);
        return -1;
    }
    if (FlushFileBuffers(h)) return 0;
    __koral_win_record_error(GetLastError());
    return -1;
}

int32_t __koral_flock(int32_t fd, int32_t operation) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(ERROR_INVALID_HANDLE);
        return -1;
    }
    OVERLAPPED ov = {0};
    if (operation & 8) { // LOCK_UN
        if (UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov)) return 0;
        __koral_win_record_error(GetLastError());
        return -1;
    }
    DWORD flags = 0;
    if (operation & 2) flags |= LOCKFILE_EXCLUSIVE_LOCK;   // LOCK_EX
    if (operation & 4) flags |= LOCKFILE_FAIL_IMMEDIATELY;  // LOCK_NB
    if (LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) return 0;
    __koral_win_record_error(GetLastError());
    return -1;
}

int32_t __koral_errno_is_wouldblock(void) {
    int32_t code = s_win32_last_error != 0
        ? (int32_t)s_win32_last_error
        : (int32_t)errno;
    int would_block = (
        code == EWOULDBLOCK || code == EAGAIN
#ifdef _WIN32
        || code == ERROR_LOCK_VIOLATION || code == ERROR_IO_PENDING
#endif
    );
    if (would_block) __koral_clear_error_snapshots();
    return would_block ? 1 : 0;
}

int32_t __koral_realpath(const uint8_t* path, uint8_t* buf, uint64_t size) {
    wchar_t* wpath = __koral_utf8_to_wide((const char*)path);
    if (!wpath) return -1;
    wchar_t wbuf[4096];
    DWORD cap = (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]));
    DWORD len = GetFullPathNameW(wpath, cap, wbuf, NULL);
    free(wpath);
    if (len == 0 || len >= cap) {
        __koral_win_record_error(
            len == 0 ? GetLastError() : ERROR_INSUFFICIENT_BUFFER);
        return -1;
    }
    char* utf8 = __koral_wide_to_utf8(wbuf);
    if (!utf8) return -1;
    size_t n = strlen(utf8);
    if (n + 1 > size) {
        free(utf8);
        __koral_win_record_error(ERROR_INSUFFICIENT_BUFFER);
        return -1;
    }
    memcpy(buf, utf8, n + 1);
    free(utf8);
    return 0;
}

int32_t __koral_mkstemp(uint8_t* tmpl) {
    // Windows: use _mktemp_s + _open
    if (_mktemp_s((char*)tmpl, strlen((char*)tmpl) + 1) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    int fd;
    if (_sopen_s(&fd, (const char*)tmpl, _O_CREAT | _O_EXCL | _O_RDWR, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    return (int32_t)fd;
}

int32_t __koral_dirent_type(void* entry) {
    CDirEntry* e = (CDirEntry*)entry;
    if (e->attributes & FILE_ATTRIBUTE_REPARSE_POINT) return 2; // symlink
    if (e->attributes & FILE_ATTRIBUTE_DIRECTORY) return 1;     // directory
    return 0; // regular file
}

int32_t __koral_unsetenv(const uint8_t* name) {
    wchar_t* wname = koral_wtf8_to_wide((const char*)name);
    if (!wname) return -1;
    BOOL ok = SetEnvironmentVariableW(wname, NULL);
    DWORD error = ok ? 0 : GetLastError();
    free(wname);
    if (!ok) __koral_win_record_error(error);
    return ok ? 0 : -1;
}

// Per-thread snapshot returned by __koral_environ (pointer table + blob): count
// comes from **the same table**. Under concurrent set_env calls, separate
// GetEnvironmentStrings snapshots can have different sizes; walking this table
// using another snapshot's count would read past the end (fixed 2026-12-04).
static _Thread_local uint8_t** tls_envp = NULL;
static _Thread_local char* tls_envp_blob = NULL;

uint8_t** __koral_environ(void) {
    // Snapshot the UTF-16 block as WTF-8 `NAME=VALUE` strings in one
    // allocation (pointer table + blob). The snapshot is per-thread and the
    // next call replaces it: iteration is safe within one enumeration, the
    // same "until the next mutation" contract the live `_environ` hand-back
    // has on POSIX.
    if (tls_envp) {
        free(tls_envp);
        free(tls_envp_blob);
        tls_envp = NULL;
        tls_envp_blob = NULL;
    }
    wchar_t* block = GetEnvironmentStringsW();
    if (!block) return NULL;

    int count = 0;
    size_t blob_bytes = 1;
    for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
        count++;
        blob_bytes += wcslen(p) * 3 + 1;
    }
    uint8_t** table = (uint8_t**)malloc((size_t)(count + 1) * sizeof(uint8_t*));
    char* blob = (char*)malloc(blob_bytes);
    if (!table || !blob) {
        free(table);
        free(blob);
        FreeEnvironmentStringsW(block);
        return NULL;
    }
    int idx = 0;
    char* w = blob;
    for (wchar_t* p = block; *p; p += wcslen(p) + 1) {
        char* s = koral_wtf8_from_wide(p);
        if (!s) continue;
        size_t n = strlen(s);
        memcpy(w, s, n + 1);
        table[idx++] = (uint8_t*)w;
        w += n + 1;
        free(s);
    }
    table[idx] = NULL;
    FreeEnvironmentStringsW(block);
    tls_envp = table;
    tls_envp_blob = blob;
    return table;
}

uint64_t __koral_environ_count(void) {
    // Count the table returned by __koral_environ() (the same snapshot, by its
    // NULL terminator). Do not take another snapshot: under concurrent set_env
    // calls two snapshots can have different sizes, and walking one table using
    // the other's count would read past the end (fixed 2026-12-04). No table
    // handed out means 0.
    uint64_t count = 0;
    if (tls_envp) {
        while (tls_envp[count]) count++;
    }
    return count;
}

int32_t __koral_hostname(uint8_t* buf, uint64_t size) {
    DWORD sz = (DWORD)size;
    if (GetComputerNameA((char*)buf, &sz)) return 0;
    __koral_win_record_error(GetLastError());
    return -1;
}

int32_t __koral_current_exe(uint8_t* buf, uint64_t size) {
    wchar_t wbuf[4096];
    DWORD cap = (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]));
    DWORD len = GetModuleFileNameW(NULL, wbuf, cap);
    if (len == 0 || len >= cap) {
        __koral_win_record_error(
            len == 0 ? GetLastError() : ERROR_INSUFFICIENT_BUFFER);
        return -1;
    }
    char* utf8 = __koral_wide_to_utf8(wbuf);
    if (!utf8) return -1;
    size_t n = strlen(utf8);
    if (n + 1 > size) {
        free(utf8);
        __koral_win_record_error(ERROR_INSUFFICIENT_BUFFER);
        return -1;
    }
    memcpy(buf, utf8, n + 1);
    free(utf8);
    return 0;
}

int32_t __koral_open(const uint8_t* path, int32_t open_mode, uint32_t perm) {
    (void)perm;
    DWORD access = 0;
    DWORD creation = 0;
    int oflags = _O_BINARY;
    switch (open_mode) {
        case 0: access = GENERIC_READ; creation = OPEN_EXISTING; oflags |= _O_RDONLY; break;      // Read
        case 1: access = GENERIC_WRITE; creation = CREATE_ALWAYS; oflags |= _O_WRONLY; break;     // Write
        case 2: access = GENERIC_WRITE; creation = CREATE_NEW; oflags |= _O_WRONLY; break;        // Create
        case 3: access = GENERIC_WRITE; creation = OPEN_ALWAYS; oflags |= _O_WRONLY | _O_APPEND; break;  // Append
        case 4: access = GENERIC_READ | GENERIC_WRITE; creation = OPEN_EXISTING; oflags |= _O_RDWR; break;  // ReadWrite
        default:
            __koral_win_record_error(ERROR_INVALID_PARAMETER);
            return -1;
    }
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    // FILE_SHARE_DELETE is what gives unlink-while-open its POSIX meaning: a
    // removal may proceed against a file this process still holds open, and
    // the delete lands when the last handle closes. The CRT's opens share
    // only read/write and turn every such removal into a sharing violation.
    HANDLE h = CreateFileW(wpath, access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, creation, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        // Record before any later Win32 call can spend the thread's
        // last-error slot: `last_error_message()` reads the recorded code,
        // and a bare -1 here used to surface as "No error".
        __koral_win_record_error(GetLastError());
        return -1;
    }
    int fd = _open_osfhandle((intptr_t)h, oflags);
    if (fd < 0) {
        DWORD error = GetLastError();
        CloseHandle(h);
        __koral_win_record_error(error == 0 ? ERROR_TOO_MANY_OPEN_FILES : error);
        return -1;
    }
    return (int32_t)fd;
}

int64_t __koral_read(int32_t fd, uint8_t* buf, uint64_t count) {
    int64_t result = (int64_t)_read(fd, buf, (unsigned int)count);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}

int64_t __koral_stdin_read_timed(
    int32_t fd,
    uint8_t* buf,
    uint64_t count,
    int64_t timeout_ms
) {
    return __koral_io_pipe_read_timed(fd, buf, count, timeout_ms);
}

int64_t __koral_write(int32_t fd, const uint8_t* buf, uint64_t count) {
    int64_t result = (int64_t)_write(fd, buf, (unsigned int)count);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}

int32_t __koral_isatty(int32_t fd) {
    return _isatty(fd) ? 1 : 0;
}

int32_t __koral_set_binary_mode(int32_t fd) {
    return _setmode(fd, _O_BINARY) == -1 ? -1 : 0;
}

int64_t __koral_lseek(int32_t fd, int64_t offset, int32_t whence) {
    int64_t result = (int64_t)_lseeki64(fd, offset, whence);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}

int32_t __koral_close(int32_t fd) {
    return _close(fd);
}

int32_t __koral_chdir(const uint8_t* path) {
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    int rc = _wchdir(wpath);
    int error = rc == 0 ? 0 : errno;
    free(wpath);
    if (rc != 0) __koral_errno_record_error(error);
    return rc;
}

uint8_t* __koral_mkdtemp(uint8_t* tmpl) {
    // Windows: use _mktemp_s to generate unique name, then _mkdir
    if (_mktemp_s((char*)tmpl, strlen((char*)tmpl) + 1) != 0) {
        __koral_errno_record_error(errno);
        return NULL;
    }
    if (_mkdir((const char*)tmpl) != 0) {
        __koral_errno_record_error(errno);
        return NULL;
    }
    return tmpl;
}

#else

// --- POSIX implementations ---

#include <sys/file.h>
#include <fcntl.h>

static void __koral_fill_stat_result(struct stat* st, KoralStatResult* out) {
    out->size = (int64_t)st->st_size;
    if (S_ISREG(st->st_mode))       out->file_type = 0;
    else if (S_ISDIR(st->st_mode))   out->file_type = 1;
    else if (S_ISLNK(st->st_mode))   out->file_type = 2;
    else                              out->file_type = 3;
    out->permissions = (uint32_t)(st->st_mode & 0777);
#if defined(__APPLE__)
    out->modified_secs = (int64_t)st->st_mtimespec.tv_sec;
    out->modified_nanos = (int64_t)st->st_mtimespec.tv_nsec;
    out->accessed_secs = (int64_t)st->st_atimespec.tv_sec;
    out->accessed_nanos = (int64_t)st->st_atimespec.tv_nsec;
    out->created_secs = (int64_t)st->st_birthtimespec.tv_sec;
    out->created_nanos = (int64_t)st->st_birthtimespec.tv_nsec;
#else
    out->modified_secs = (int64_t)st->st_mtim.tv_sec;
    out->modified_nanos = (int64_t)st->st_mtim.tv_nsec;
    out->accessed_secs = (int64_t)st->st_atim.tv_sec;
    out->accessed_nanos = (int64_t)st->st_atim.tv_nsec;
    out->created_secs = 0;  // Linux doesn't reliably expose birth time
    out->created_nanos = 0;
#endif
}

int32_t __koral_stat(const uint8_t* path, KoralStatResult* out) {
    struct stat st;
    if (stat((const char*)path, &st) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    __koral_fill_stat_result(&st, out);
    return 0;
}

int32_t __koral_lstat(const uint8_t* path, KoralStatResult* out) {
    struct stat st;
    if (lstat((const char*)path, &st) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    __koral_fill_stat_result(&st, out);
    return 0;
}

int32_t __koral_fstat(int32_t fd, KoralStatResult* out) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    __koral_fill_stat_result(&st, out);
    return 0;
}

int32_t __koral_chmod(const uint8_t* path, uint32_t mode) {
    int rc = chmod((const char*)path, (mode_t)(mode & 0777));
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

// Set both access and modification times (Go os.Chtimes shape).
int32_t __koral_set_file_times(const uint8_t* path, int64_t a_secs, int64_t a_nanos,
                               int64_t m_secs, int64_t m_nanos) {
    struct timespec times[2];
    times[0].tv_sec = (time_t)a_secs;
    times[0].tv_nsec = (long)a_nanos;
    times[1].tv_sec = (time_t)m_secs;
    times[1].tv_nsec = (long)m_nanos;
    int rc = utimensat(AT_FDCWD, (const char*)path, times, 0);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

// Positioned I/O: the seek cursor is untouched (Go ReaderAt/WriterAt).
int64_t __koral_pread(int32_t fd, uint8_t* buf, uint64_t count, int64_t offset) {
    if (offset < 0) {
        __koral_errno_record_error(EINVAL);
        return -1;
    }
    ssize_t n = pread(fd, buf, (size_t)count, (off_t)offset);
    if (n < 0) __koral_errno_record_error(errno);
    return n < 0 ? -1 : (int64_t)n;
}

int64_t __koral_pwrite(int32_t fd, const uint8_t* buf, uint64_t count, int64_t offset) {
    if (offset < 0) {
        __koral_errno_record_error(EINVAL);
        return -1;
    }
    ssize_t n = pwrite(fd, buf, (size_t)count, (off_t)offset);
    if (n < 0) __koral_errno_record_error(errno);
    return n < 0 ? -1 : (int64_t)n;
}

int32_t __koral_link(const uint8_t* src, const uint8_t* dst) {
    int rc = link((const char*)src, (const char*)dst);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_symlink(const uint8_t* src, const uint8_t* dst) {
    int rc = symlink((const char*)src, (const char*)dst);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_readlink(const uint8_t* path, uint8_t* buf, uint64_t buf_size) {
    // Fill the whole buffer: a return of exactly buf_size is then the
    // unambiguous "target truncated" signal. The NUL only fits when the
    // target fit in the buffer.
    ssize_t len = readlink((const char*)path, (char*)buf, (size_t)buf_size);
    if (len < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if ((uint64_t)len < buf_size) buf[len] = '\0';
    return (int32_t)len;
}

int32_t __koral_truncate(const uint8_t* path, int64_t size) {
    int rc = truncate((const char*)path, (off_t)size);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_fsync(int32_t fd) {
    int rc = fsync(fd);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_flock(int32_t fd, int32_t operation) {
    int op = 0;
    if (operation & 1) op |= LOCK_SH;
    if (operation & 2) op |= LOCK_EX;
    if (operation & 4) op |= LOCK_NB;
    if (operation & 8) op |= LOCK_UN;
    int rc = flock(fd, op);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_errno_is_wouldblock(void) {
    int code = s_errno_last_error != 0 ? s_errno_last_error : errno;
    int would_block = code == EWOULDBLOCK || code == EAGAIN;
    if (would_block) __koral_clear_error_snapshots();
    return would_block ? 1 : 0;
}

int32_t __koral_realpath(const uint8_t* path, uint8_t* buf, uint64_t size) {
    char resolved[4096];
    if (realpath((const char*)path, resolved) == NULL) {
        __koral_errno_record_error(errno);
        return -1;
    }
    size_t len = strlen(resolved);
    if (len >= size) {
        __koral_errno_record_error(ENAMETOOLONG);
        return -1;
    }
    memcpy(buf, resolved, len + 1);
    return 0;
}

int32_t __koral_mkstemp(uint8_t* tmpl) {
    int fd = mkstemp((char*)tmpl);
    if (fd < 0) __koral_errno_record_error(errno);
    return fd;
}

int32_t __koral_dirent_type(void* entry) {
    CDirEntry* e = (CDirEntry*)entry;
    switch (e->entry.d_type) {
        case DT_REG:  return 0;
        case DT_DIR:  return 1;
        case DT_LNK:  return 2;
#ifdef DT_UNKNOWN
        // Filesystems without type reporting leave d_type unset; the caller
        // must lstat the entry instead of trusting a guess.
        case DT_UNKNOWN: return -1;
#endif
        default:      return 3;
    }
}

int32_t __koral_unsetenv(const uint8_t* name) {
    int rc = unsetenv((const char*)name);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
}

extern char** environ;

uint8_t** __koral_environ(void) {
    return (uint8_t**)environ;
}

uint64_t __koral_environ_count(void) {
    uint64_t count = 0;
    if (environ) {
        while (environ[count]) count++;
    }
    return count;
}

int32_t __koral_hostname(uint8_t* buf, uint64_t size) {
    int rc = gethostname((char*)buf, (size_t)size);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
}

int32_t __koral_current_exe(uint8_t* buf, uint64_t size) {
#if defined(__linux__)
    ssize_t len = readlink("/proc/self/exe", (char*)buf, (size_t)size - 1);
    if (len < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    buf[len] = '\0';
    return 0;
#elif defined(__APPLE__)
    // _NSGetExecutablePath requires <mach-o/dyld.h>
    extern int _NSGetExecutablePath(char* buf, uint32_t* bufsize);
    uint32_t sz = (uint32_t)size;
    if (_NSGetExecutablePath((char*)buf, &sz) != 0) {
        __koral_errno_record_error(ERANGE);
        return -1;
    }
    return 0;
#else
    (void)buf; (void)size;
    errno = ENOSYS;
    __koral_errno_record_error(errno);
    return -1;
#endif
}

int32_t __koral_open(const uint8_t* path, int32_t open_mode, uint32_t perm) {
    int flags;
    mode_t mode = (mode_t)perm;
    switch (open_mode) {
        case 0: flags = O_RDONLY; mode = 0; break;                              // Read
        case 1: flags = O_WRONLY | O_CREAT | O_TRUNC; break;                    // Write
        case 2: flags = O_WRONLY | O_CREAT | O_EXCL; break;                     // Create
        case 3: flags = O_WRONLY | O_CREAT | O_APPEND; break;                   // Append
        case 4: flags = O_RDWR; mode = 0; break;                                // ReadWrite
        default:
            __koral_errno_record_error(EINVAL);
            return -1;
    }
    int fd = open((const char*)path, flags, mode);
    if (fd < 0) __koral_errno_record_error(errno);
    return fd;
}

int64_t __koral_read(int32_t fd, uint8_t* buf, uint64_t count) {
    int64_t result = (int64_t)read(fd, buf, (size_t)count);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}

int64_t __koral_stdin_read_timed(
    int32_t fd,
    uint8_t* buf,
    uint64_t count,
    int64_t timeout_ms
) {
    return __koral_io_pipe_read_timed(fd, buf, count, timeout_ms);
}

int64_t __koral_write(int32_t fd, const uint8_t* buf, uint64_t count) {
    ssize_t n = write(fd, buf, (size_t)count);
    // Go-style SIGPIPE policy (same rule as __koral_stdio_write): a write to
    // stdout/stderr over a closed pipe ends the process by SIGPIPE -- the
    // shell convention `prog | head` relies on -- while every other fd just
    // reports EPIPE. Without this, an io.Writer to stdout() reports a
    // "Broken pipe" error the caller may print and exit(2) with, which no
    // shell filter may do.
    if (n < 0 && errno == EPIPE && (fd == 1 || fd == 2)) {
        signal(SIGPIPE, SIG_DFL);
        raise(SIGPIPE);
    }
    if (n < 0) __koral_errno_record_error(errno);
    return (int64_t)n;
}

int32_t __koral_isatty(int32_t fd) {
    return isatty(fd) ? 1 : 0;
}

int32_t __koral_set_binary_mode(int32_t fd) {
    (void)fd;
    return 0;
}

int64_t __koral_lseek(int32_t fd, int64_t offset, int32_t whence) {
    int64_t result = (int64_t)lseek(fd, (off_t)offset, whence);
    if (result < 0) __koral_errno_record_error(errno);
    return result;
}

int32_t __koral_close(int32_t fd) {
    return close(fd);
}

int32_t __koral_chdir(const uint8_t* path) {
    int rc = chdir((const char*)path);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc;
}

uint8_t* __koral_mkdtemp(uint8_t* tmpl) {
    uint8_t* result = (uint8_t*)mkdtemp((char*)tmpl);
    if (!result) __koral_errno_record_error(errno);
    return result;
}

#endif

// --- race-safe recursive tree removal -------------------------------------
//
// `remove_dir_all`'s contract: deletion may never escape the tree, even
// while another process renames directories or swaps them for symlinks
// mid-walk. The walk is therefore handle-relative and no-follow, and every
// child is identity-checked against the directory listing before it is
// touched. Root policy (a link root removes only the link; a missing path is
// an error) lives in std/os; what this adds is that the policy survives
// races. Returns 0 on success, -2 when the root is not a directory (it
// changed shape after std/os looked), -1 on any other failure.

#if defined(_WIN32) || defined(_WIN64)

/// Mark `h` for deletion with POSIX semantics: the name goes away at once
/// and the storage follows when the last handle closes. Plain
/// FileDispositionInfo keeps the entry visible until then, which leaves the
/// parent "not empty" whenever anything in the tree is still open -- exactly
/// the case the contract promises to handle (unlink-while-open).
static int koral_win_delete_on_close(HANDLE h) {
    struct {
        DWORD Flags;
    } dex;
    dex.Flags = 0x1 /* DELETE */ | 0x2 /* POSIX_SEMANTICS */;
    if (SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)21 /* FileDispositionInfoEx */,
                                   &dex, sizeof(dex))) return 0;
    FILE_DISPOSITION_INFO di;
    di.DeleteFile = TRUE;
    if (SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof(di))) return 0;
    DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND) return 0;
    __koral_win_record_error(error);
    return -1;
}

/// Open `wpath` for deletion and descent. FILE_LIST_DIRECTORY is what
/// directory enumeration needs and a plain file refuses that right, so the
/// file case falls back to the narrower access.
static HANDLE koral_win_open_for_remove(const wchar_t* wpath) {
    HANDLE h = CreateFileW(
        wpath, DELETE | SYNCHRONIZE | FILE_LIST_DIRECTORY,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_ACCESS_DENIED) {
        h = CreateFileW(
            wpath, DELETE | SYNCHRONIZE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    }
    return h;
}

static int koral_win_remove_tree(HANDLE dir, const wchar_t* dir_path, int budget) {
    if (budget <= 0) {
        __koral_win_record_error(ERROR_INVALID_DATA);
        return -1;
    }
    unsigned char buf[65536];
    BOOL ok = GetFileInformationByHandleEx(
        dir, (FILE_INFO_BY_HANDLE_CLASS)10 /* FileIdBothDirectoryInfo */,
        buf, sizeof(buf));
    while (ok) {
        FILE_ID_BOTH_DIR_INFO* info = (FILE_ID_BOTH_DIR_INFO*)buf;
        for (;;) {
            int name_wchars = (int)(info->FileNameLength / sizeof(WCHAR));
            int is_dot = (name_wchars == 1 && info->FileName[0] == L'.');
            int is_dotdot = (name_wchars == 2 && info->FileName[0] == L'.'
                             && info->FileName[1] == L'.');
            if (!is_dot && !is_dotdot) {
                size_t dl = wcslen(dir_path);
                wchar_t* child_path = (wchar_t*)malloc((dl + 1 + (size_t)name_wchars + 1) * sizeof(wchar_t));
                if (!child_path) {
                    __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                    return -1;
                }
                memcpy(child_path, dir_path, dl * sizeof(wchar_t));
                child_path[dl] = L'\\';
                memcpy(child_path + dl + 1, info->FileName, (size_t)name_wchars * sizeof(WCHAR));
                child_path[dl + 1 + name_wchars] = L'\0';

                int rc = 0;
                HANDLE child = koral_win_open_for_remove(child_path);
                if (child == INVALID_HANDLE_VALUE) {
                    DWORD e = GetLastError();
                    if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) {
                        __koral_win_record_error(e);
                        rc = -1;
                    }
                } else {
                    BY_HANDLE_FILE_INFORMATION bh;
                    ULONGLONG listed_id = (ULONGLONG)info->FileId.QuadPart;
                    if (!GetFileInformationByHandle(child, &bh)) {
                        __koral_win_record_error(GetLastError());
                        rc = -1;
                    } else if ((((ULONGLONG)bh.nFileIndexHigh << 32) | bh.nFileIndexLow) != listed_id) {
                        // The entry was swapped under us. Refuse to touch it:
                        // a wrong object must never be deleted.
                        __koral_win_record_error(ERROR_INVALID_DATA);
                        rc = -1;
                    } else if (bh.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
                        // A link is deleted as a link, never descended.
                        if (koral_win_delete_on_close(child) != 0) rc = -1;
                    } else if (bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        rc = koral_win_remove_tree(child, child_path, budget - 1);
                        if (rc == 0 && koral_win_delete_on_close(child) != 0) rc = -1;
                    } else {
                        if (koral_win_delete_on_close(child) != 0) rc = -1;
                    }
                    CloseHandle(child);
                }
                free(child_path);
                if (rc != 0) return -1;
            }
            if (info->NextEntryOffset == 0) break;
            info = (FILE_ID_BOTH_DIR_INFO*)((char*)info + info->NextEntryOffset);
        }
        ok = GetFileInformationByHandleEx(
            dir, (FILE_INFO_BY_HANDLE_CLASS)10, buf, sizeof(buf));
    }
    DWORD error = GetLastError();
    if (error == ERROR_NO_MORE_FILES) return 0;
    __koral_win_record_error(error);
    return -1;
}

int32_t __koral_remove_dir_all(const uint8_t* path) {
    wchar_t* wpath = __koral_win_widen_path((const char*)path);
    if (!wpath) return -1;
    HANDLE root = koral_win_open_for_remove(wpath);
    if (root == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        free(wpath);
        __koral_win_record_error(error);
        return -1;
    }
    int rc = -1;
    BY_HANDLE_FILE_INFORMATION bh;
    if (!GetFileInformationByHandle(root, &bh)) {
        __koral_win_record_error(GetLastError());
    } else {
        if (bh.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            // The root turned into a link after std/os looked: the contract
            // removes only the link.
            rc = koral_win_delete_on_close(root);
        } else if (!(bh.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            rc = -2;
        } else {
            rc = koral_win_remove_tree(root, wpath, 1024);
            if (rc == 0 && koral_win_delete_on_close(root) != 0) rc = -1;
        }
    }
    CloseHandle(root);
    free(wpath);
    return rc;
}

#else

static int koral_remove_tree_at(int dirfd, int budget) {
    if (budget <= 0) {
        errno = ELOOP;
        __koral_errno_record_error(errno);
        return -1;
    }
    int scanfd = dup(dirfd);
    if (scanfd < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    DIR* d = fdopendir(scanfd);
    if (!d) {
        int error = errno;
        close(scanfd);
        __koral_errno_record_error(error);
        return -1;
    }
    int read_error = 0;
    for (;;) {
        errno = 0;
        struct dirent* e = readdir(d);
        if (!e) {
            read_error = errno;
            break;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        // O_NOFOLLOW refuses symlinks and O_DIRECTORY refuses files, so a
        // link or plain file falls through to unlink-as-itself below; a real
        // directory is descended through the fd we already hold.
        int child = openat(dirfd, e->d_name,
                           O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child >= 0) {
            int rc = koral_remove_tree_at(child, budget - 1);
            close(child);
            if (rc != 0) {
                closedir(d);
                return -1;
            }
            if (unlinkat(dirfd, e->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
                __koral_errno_record_error(errno);
                closedir(d);
                return -1;
            }
        } else {
            if (unlinkat(dirfd, e->d_name, 0) != 0 && errno != ENOENT) {
                __koral_errno_record_error(errno);
                closedir(d);
                return -1;
            }
        }
    }
    closedir(d);
    if (read_error != 0) {
        __koral_errno_record_error(read_error);
        return -1;
    }
    return 0;
}

int32_t __koral_remove_dir_all(const uint8_t* path) {
    const char* p = (const char*)path;
    int root = open(p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root < 0) {
        // The root changed shape after std/os looked: a symlink is removed as
        // a link (the contract's root rule), a plain file is "not a
        // directory", and anything else is an error.
        struct stat st;
        int open_error = errno;
        if (lstat(p, &st) != 0) {
            __koral_errno_record_error(errno);
            return -1;
        }
        if (S_ISLNK(st.st_mode)) {
            int unlink_rc = unlink(p);
            if (unlink_rc != 0) __koral_errno_record_error(errno);
            return unlink_rc == 0 ? 0 : -1;
        }
        if (S_ISDIR(st.st_mode)) {
            __koral_errno_record_error(open_error);
            return -1;
        }
        return -2;
    }
    int rc = koral_remove_tree_at(root, 1024);
    close(root);
    if (rc != 0) return -1;
    // Remove the root itself by name. rmdir never follows a link, so a root
    // swapped to a symlink fails here instead of deleting its target; a root
    // already gone by someone else's hand is the goal met.
    if (rmdir(p) != 0 && errno != ENOENT) {
        __koral_errno_record_error(errno);
        return -1;
    }
    return 0;
}

#endif



