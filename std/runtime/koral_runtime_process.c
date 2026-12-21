#include "internal.h"

// ============================================================================
// Subprocess management (std.command)
// ============================================================================

#if !defined(_WIN32) && !defined(_WIN64)
#include <spawn.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <sys/sysctl.h>
#endif
#endif

typedef struct {
    uint32_t pid;
    int32_t  stdin_fd;
    int32_t  stdout_fd;
    int32_t  stderr_fd;
} KoralProcess;

int64_t __koral_io_pipe_read_timed(
    int32_t fd, uint8_t* buf, uint64_t count, int64_t timeout_ms);
int64_t __koral_io_pipe_read(int32_t fd, uint8_t* buf, uint64_t count);
int64_t __koral_io_pipe_write(int32_t fd, const uint8_t* buf,
                                     uint64_t count);
int32_t __koral_io_pipe_close(int32_t fd);
int32_t __koral_process_wait(uint32_t pid, int64_t timeout_ms);
int32_t __koral_process_release_poll_source(uint32_t pid);
#if defined(_WIN32) || defined(_WIN64)
int32_t __koral_win_wait_handle(HANDLE handle, int64_t timeout_ms);
#endif

// --- Windows child-process handle table (defined with the wait operations) ---
// The table backs every pid-keyed operation on Windows: unlike POSIX, a
// process object is not addressed by a recyclable pid once you hold a HANDLE,
// so spawn registers one and kill/wait/try_wait look it up. These declarations
// come first because the signal and wnowait entry points above the table's
// definition consult it (implicit declarations would conflict with the static
// definitions below and fail the build).
#if defined(_WIN32) || defined(_WIN64)
static int    koral_process_handle_register(DWORD pid, HANDLE handle);
static HANDLE koral_process_handle_peek(DWORD pid);
static HANDLE koral_process_handle_take(DWORD pid);
static void   koral_process_handle_close(DWORD pid);
// 0 = terminated through the table handle; -1 = the handle was there but
// TerminateProcess failed; 1 = no registered handle for this pid.
static int    koral_process_handle_signal(DWORD pid, int signal);
#endif

// --- __koral_getpid ---

uint32_t __koral_getpid(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

// --- Pipe operations ---

int64_t __koral_pipe_read(int32_t fd, uint8_t* buf, uint64_t count) {
    return __koral_io_pipe_read(fd, buf, count);
}

int64_t __koral_pipe_write(int32_t fd, const uint8_t* buf, uint64_t count) {
    return __koral_io_pipe_write(fd, buf, count);
}

int32_t __koral_pipe_close(int32_t fd) {
    return __koral_io_pipe_close(fd);
}

// --- Signal / process queries ---

int32_t __koral_send_signal(uint32_t pid, int32_t signal) {
#if defined(_WIN32) || defined(_WIN64)
    // Windows: only support SIGTERM(15) and SIGKILL(9) via TerminateProcess
    if (signal == 9 || signal == 15) {
        // A registered child is terminated through its TABLE handle: the pid
        // of an exited child can be recycled, and an OpenProcess by pid could
        // then terminate an unrelated process. A process that has already
        // exited reports success (the call is a no-op).
        int table_rc = koral_process_handle_signal((DWORD)pid, signal);
        if (table_rc <= 0) return table_rc;
        // No table entry: a foreign pid through the pid-keyed free functions
        // (kill_process and friends) -- inherently racy by contract.
        HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
        if (h == NULL) {
            __koral_win_record_error(GetLastError());
            return -1;
        }
        BOOL ok = TerminateProcess(h, 1);
        DWORD error = ok ? 0 : GetLastError();
        CloseHandle(h);
        if (!ok) __koral_win_record_error(error);
        return ok ? 0 : -1;
    }
    __koral_win_record_error(ERROR_NOT_SUPPORTED);
    return -1;
#else
    int rc = kill((pid_t)pid, signal);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
#endif
}

// Canonical signal slot (std/proc/signal.koral's Signal enum order) ->
// the platform's signal number, or -1 when the platform has no such signal.
int32_t __koral_signal_number(int32_t slot) {
#if defined(_WIN32) || defined(_WIN64)
    // Windows: Terminate and Kill (both as process termination) and nothing
    // else; the numbers are the ones __koral_send_signal's Windows branch
    // understands.
    switch (slot) {
        case 6: return 15;  /* Terminate */
        case 9: return 9;   /* Kill */
        default: return -1;
    }
#else
    switch (slot) {
        case 0: return SIGHUP;
        case 1: return SIGINT;
        case 2: return SIGQUIT;
        case 3: return SIGUSR1;
        case 4: return SIGUSR2;
        case 5: return SIGALRM;
        case 6: return SIGTERM;
        case 7: return SIGCONT;
        case 8: return SIGSTOP;
        case 9: return SIGKILL;
        case 10: return SIGPIPE;
        default: return -1;
    }
#endif
}

// Inverse of __koral_signal_number. Keeping the table in this runtime helper
// ensures observed wait status numbers are canonicalized with the same
// platform mapping used to send named signals.
int32_t __koral_signal_slot(int32_t signal) {
    for (int32_t slot = 0; slot <= 10; slot++) {
        int32_t number = __koral_signal_number(slot);
        if (number >= 0 && number == signal) return slot;
    }
    return -1;
}

// Send the signal to the calling process. Windows has no raise for these.
int32_t __koral_raise_signal(int32_t signal) {
#if defined(_WIN32) || defined(_WIN64)
    (void)signal;
    __koral_win_record_error(ERROR_NOT_SUPPORTED);
    return -1;
#else
    int rc = raise(signal);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
#endif
}

typedef struct {
    int32_t generation;
    int32_t signal;
} KoralSignalEvent;

#if defined(_WIN32) || defined(_WIN64)
typedef struct {
    int32_t generation;
    uint32_t signal_mask;
} KoralSignalReceiver;

static SRWLOCK g_signal_receiver_lock = SRWLOCK_INIT;
#else
typedef struct {
    int32_t signal;
    struct sigaction previous;
} KoralSignalAction;

typedef struct {
    int32_t generation;
    uint32_t action_count;
    KoralSignalAction* actions;
} KoralSignalReceiver;

static pthread_mutex_t g_signal_receiver_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int g_signal_pipe_read_fd = -1;
static int g_signal_pipe_write_fd = -1;
// A process-lifetime self-pipe keeps an in-flight handler from ever writing to
// an fd number reused by another subsystem after a receiver closes.
static int32_t g_signal_generation_next = 0;
static int32_t g_signal_handler_generation = 0;
#if defined(_WIN32) || defined(_WIN64)
static uint32_t g_signal_handler_mask = 0;
#endif
static KoralSignalReceiver* g_active_signal_receiver = NULL;

static void __koral_signal_receiver_lock(void) {
#if defined(_WIN32) || defined(_WIN64)
    AcquireSRWLockExclusive(&g_signal_receiver_lock);
#else
    (void)pthread_mutex_lock(&g_signal_receiver_lock);
#endif
}

static void __koral_signal_receiver_unlock(void) {
#if defined(_WIN32) || defined(_WIN64)
    ReleaseSRWLockExclusive(&g_signal_receiver_lock);
#else
    (void)pthread_mutex_unlock(&g_signal_receiver_lock);
#endif
}

static void __koral_signal_event_write(int32_t signal) {
    int32_t generation =
        __atomic_load_n(&g_signal_handler_generation, __ATOMIC_RELAXED);
    if (generation == 0 || g_signal_pipe_write_fd < 0) {
        return;
    }
    KoralSignalEvent event = { generation, signal };
#if defined(_WIN32) || defined(_WIN64)
    (void)_write(g_signal_pipe_write_fd, &event, (unsigned)sizeof(event));
#else
    int saved_errno = errno;
    (void)write(g_signal_pipe_write_fd, &event, sizeof(event));
    errno = saved_errno;
#endif
}

#if defined(_WIN32) || defined(_WIN64)
static BOOL WINAPI __koral_signal_console_handler(DWORD event_type) {
    int32_t signal;
    uint32_t signal_bit;
    if (event_type == CTRL_C_EVENT || event_type == CTRL_BREAK_EVENT) {
        signal = SIGINT;
        signal_bit = 1u << 0;
    } else if (event_type == CTRL_CLOSE_EVENT ||
               event_type == CTRL_LOGOFF_EVENT ||
               event_type == CTRL_SHUTDOWN_EVENT) {
        signal = SIGTERM;
        signal_bit = 1u << 1;
    } else {
        return FALSE;
    }
    if ((__atomic_load_n(&g_signal_handler_mask, __ATOMIC_ACQUIRE) &
         signal_bit) == 0) {
        return FALSE;
    }
    __koral_signal_event_write(signal);
    return TRUE;
}

static int __koral_signal_pipe_ensure(void) {
    if (g_signal_pipe_read_fd >= 0) {
        return 0;
    }
    static volatile LONG sequence = 0;
    wchar_t name[160];
    DWORD seq = (DWORD)InterlockedIncrement(&sequence);
    _snwprintf(
        name, (size_t)(sizeof(name) / sizeof(name[0])),
        L"\\\\.\\pipe\\koral-signal-%lu-%I64x-%lu",
        (unsigned long)GetCurrentProcessId(),
        (unsigned long long)GetTickCount64(),
        (unsigned long)seq);
    name[(sizeof(name) / sizeof(name[0])) - 1] = L'\0';
    HANDLE read_handle = CreateNamedPipeW(
        name, PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1, 512, 512, 0, NULL);
    if (read_handle == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    HANDLE write_handle = CreateFileW(
        name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (write_handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        CloseHandle(read_handle);
        __koral_win_record_error(error);
        return -1;
    }
    if (!ConnectNamedPipe(read_handle, NULL) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
        DWORD error = GetLastError();
        CloseHandle(write_handle);
        CloseHandle(read_handle);
        __koral_win_record_error(error);
        return -1;
    }
    if (!SetHandleInformation(
            read_handle, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(
            write_handle, HANDLE_FLAG_INHERIT, 0)) {
        DWORD error = GetLastError();
        CloseHandle(write_handle);
        CloseHandle(read_handle);
        __koral_win_record_error(error);
        return -1;
    }
    int read_fd = _open_osfhandle(
        (intptr_t)read_handle, _O_RDONLY | _O_BINARY);
    if (read_fd < 0) {
        int error = errno;
        CloseHandle(write_handle);
        CloseHandle(read_handle);
        __koral_errno_record_error(error);
        return -1;
    }
    int write_fd = _open_osfhandle(
        (intptr_t)write_handle, _O_WRONLY | _O_BINARY);
    if (write_fd < 0) {
        int error = errno;
        _close(read_fd);
        CloseHandle(write_handle);
        __koral_errno_record_error(error);
        return -1;
    }
    g_signal_pipe_read_fd = read_fd;
    g_signal_pipe_write_fd = write_fd;
    return 0;
}
#else
static void __koral_signal_handler(int signal) {
    __koral_signal_event_write(signal);
}

static int __koral_signal_pipe_ensure(void) {
    if (g_signal_pipe_read_fd >= 0) {
        return 0;
    }
    int fds[2];
    if (pipe(fds) != 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    int read_flags = fcntl(fds[0], F_GETFD);
    int write_flags = fcntl(fds[1], F_GETFD);
    int write_status = fcntl(fds[1], F_GETFL);
    if (read_flags < 0 || write_flags < 0 || write_status < 0 ||
        fcntl(fds[0], F_SETFD, read_flags | FD_CLOEXEC) != 0 ||
        fcntl(fds[1], F_SETFD, write_flags | FD_CLOEXEC) != 0 ||
        fcntl(fds[1], F_SETFL, write_status | O_NONBLOCK) != 0) {
        int error = errno;
        close(fds[0]);
        close(fds[1]);
        __koral_errno_record_error(error);
        return -1;
    }
    g_signal_pipe_read_fd = fds[0];
    g_signal_pipe_write_fd = fds[1];
    return 0;
}
#endif

uint8_t* __koral_signal_receiver_create(int32_t* signals,
                                        uintptr_t count) {
    if (signals == NULL || count == 0 || count > INT32_MAX) {
        errno = EINVAL;
        __koral_errno_record_error(errno);
        return NULL;
    }

    for (uint64_t i = 0; i < count; i++) {
        for (uint64_t j = 0; j < i; j++) {
            if (signals[i] == signals[j]) {
                errno = EINVAL;
                __koral_errno_record_error(errno);
                return NULL;
            }
        }
    }

    __koral_signal_receiver_lock();
    if (g_active_signal_receiver != NULL) {
        __koral_signal_receiver_unlock();
#if defined(_WIN32) || defined(_WIN64)
        __koral_win_record_error(ERROR_BUSY);
#else
        errno = EBUSY;
        __koral_errno_record_error(errno);
#endif
        return NULL;
    }
    if (__koral_signal_pipe_ensure() != 0) {
        __koral_signal_receiver_unlock();
        return NULL;
    }

    KoralSignalReceiver* receiver =
        (KoralSignalReceiver*)calloc(1, sizeof(KoralSignalReceiver));
    if (receiver == NULL) {
        __koral_signal_receiver_unlock();
        __koral_panic_print("oom", NULL);
    }
    g_signal_generation_next++;
    if (g_signal_generation_next <= 0) {
        g_signal_generation_next = 1;
    }
    receiver->generation = g_signal_generation_next;

#if defined(_WIN32) || defined(_WIN64)
    uint32_t signal_mask = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (signals[i] == SIGINT) {
            signal_mask |= 1u << 0;
        } else if (signals[i] == SIGTERM) {
            signal_mask |= 1u << 1;
        } else {
            signal_mask = 0;
            break;
        }
    }
    if (signal_mask == 0 ||
        !SetConsoleCtrlHandler(__koral_signal_console_handler, TRUE)) {
        DWORD error = signal_mask == 0
                          ? ERROR_INVALID_PARAMETER
                          : GetLastError();
        __koral_signal_receiver_unlock();
        free(receiver);
        __koral_win_record_error(error);
        return NULL;
    }
    receiver->signal_mask = signal_mask;
    __atomic_store_n(&g_signal_handler_mask, signal_mask, __ATOMIC_RELEASE);
    __atomic_store_n(
        &g_signal_handler_generation,
        receiver->generation,
        __ATOMIC_RELEASE
    );
#else
    receiver->action_count = (uint32_t)count;
    receiver->actions = (KoralSignalAction*)calloc(
        receiver->action_count,
        sizeof(KoralSignalAction)
    );
    if (receiver->actions == NULL) {
        __koral_signal_receiver_unlock();
        free(receiver);
        __koral_panic_print("oom", NULL);
    }

    uint32_t installed = 0;
    for (uint64_t i = 0; i < count; i++) {
        int32_t signal = signals[i];
        if (signal <= 0 || signal >= NSIG || signal == SIGKILL ||
            signal == SIGSTOP || signal == SIGPIPE) {
            int error = EINVAL;
            errno = error;
            break;
        }
        struct sigaction action;
        memset(&action, 0, sizeof(action));
        action.sa_handler = __koral_signal_handler;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESTART;
        KoralSignalAction* slot = &receiver->actions[installed];
        slot->signal = signal;
        if (sigaction(signal, &action, &slot->previous) != 0) {
            break;
        }
        installed++;
    }
    if (installed != count) {
        int error = errno;
        for (uint32_t i = installed; i > 0; i--) {
            KoralSignalAction* slot = &receiver->actions[i - 1];
            (void)sigaction(slot->signal, &slot->previous, NULL);
        }
        __koral_signal_receiver_unlock();
        free(receiver->actions);
        free(receiver);
        __koral_errno_record_error(error == 0 ? EINVAL : error);
        return NULL;
    }
    __atomic_store_n(
        &g_signal_handler_generation,
        receiver->generation,
        __ATOMIC_RELEASE
    );
#endif

    g_active_signal_receiver = receiver;
    __koral_signal_receiver_unlock();
    return (uint8_t*)receiver;
}

int32_t __koral_signal_receiver_recv(
    uint8_t* raw,
    int64_t timeout_ms,
    int32_t* out_signal
) {
    KoralSignalReceiver* receiver = (KoralSignalReceiver*)raw;
    if (receiver == NULL || out_signal == NULL) {
        errno = EBADF;
        __koral_errno_record_error(errno);
        return -1;
    }

    uint64_t deadline = UINT64_MAX;
    if (timeout_ms >= 0) {
        uint64_t now = __koral_now_ms();
        deadline =
            (uint64_t)timeout_ms > UINT64_MAX - now
                ? UINT64_MAX
                : now + (uint64_t)timeout_ms;
    }

    for (;;) {
        int64_t budget = -1;
        if (deadline != UINT64_MAX) {
            uint64_t now = __koral_now_ms();
            if (now >= deadline) {
                budget = 0;
            } else {
                budget = deadline - now > (uint64_t)INT64_MAX
                             ? INT64_MAX
                             : (int64_t)(deadline - now);
            }
        }
        KoralSignalEvent event;
        int64_t count = __koral_io_pipe_read_timed(
            g_signal_pipe_read_fd,
            (uint8_t*)&event,
            sizeof(event),
            budget
        );
        if (count == -2) {
            return 0;
        }
        if (count != (int64_t)sizeof(event)) {
            if (count == 0) {
                errno = EPIPE;
                __koral_errno_record_error(errno);
            }
            return -1;
        }
        if (event.generation != receiver->generation) {
            continue;
        }
        *out_signal = event.signal;
        return 1;
    }
}

void __koral_signal_receiver_close(uint8_t* raw) {
    KoralSignalReceiver* receiver = (KoralSignalReceiver*)raw;
    if (receiver == NULL) {
        return;
    }
    __koral_signal_receiver_lock();
    if (g_active_signal_receiver == receiver) {
        __atomic_store_n(&g_signal_handler_generation, 0, __ATOMIC_RELEASE);
#if defined(_WIN32) || defined(_WIN64)
        (void)SetConsoleCtrlHandler(__koral_signal_console_handler, FALSE);
        __atomic_store_n(&g_signal_handler_mask, 0, __ATOMIC_RELEASE);
#else
        for (uint32_t i = receiver->action_count; i > 0; i--) {
            KoralSignalAction* slot = &receiver->actions[i - 1];
            (void)sigaction(slot->signal, &slot->previous, NULL);
        }
#endif
        g_active_signal_receiver = NULL;
    }
    __koral_signal_receiver_unlock();
#if !defined(_WIN32) && !defined(_WIN64)
    free(receiver->actions);
#endif
    free(receiver);
}

// Send the signal to the process group the pid LEADS (pgid == pid). A plain
// spawn keeps the child in the caller's group -- signalling that group would
// hit the caller too, so the call refuses (errno EPERM-shaped -1) whenever
// the pid does not lead its own group.
int32_t __koral_send_signal_group(uint32_t pid, int32_t signal) {
#if defined(_WIN32) || defined(_WIN64)
    (void)pid; (void)signal;
    __koral_win_record_error(ERROR_NOT_SUPPORTED);
    return -1;
#else
    pid_t pgid = getpgid((pid_t)pid);
    if (pgid < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (pgid != (pid_t)pid) {
        errno = EPERM;
        __koral_errno_record_error(errno);
        return -1;
    }
    int rc = kill(-pgid, signal);
    if (rc != 0) __koral_errno_record_error(errno);
    return rc == 0 ? 0 : -1;
#endif
}

int32_t __koral_is_alive(uint32_t pid) {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (h == NULL) return 0;
    DWORD exit_code;
    BOOL ok = GetExitCodeProcess(h, &exit_code);
    CloseHandle(h);
    if (!ok) return 0;
    return (exit_code == STILL_ACTIVE) ? 1 : 0;
#else
    return (kill((pid_t)pid, 0) == 0) ? 1 : 0;
#endif
}

// (kill_process_tree / working_set_bytes family removed: proc API 2026-11-28)

// --- __koral_waitpid_wnowait ---
// Block until the child EXITS without consuming the wait record (POSIX
// WNOWAIT; on Windows a process object never needs "reaping" so this is a
// plain wait). The later locked reap calls __koral_waitpid_full and consumes.
int32_t __koral_waitpid_wnowait(uint32_t pid) {
    int32_t result = __koral_process_wait(pid, -1);
    return result == 1 ? 0 : -1;
}

// --- Program resolution: one search order for spawn AND find_program ---
// `__koral_resolve_program` is the ONLY place a program name becomes a path.
// spawn execs its result; find_program reports it. Both must answer the same
// question -- "which file would this program name run?" -- so any divergence
// between them (SearchPathA answering from the current directory when the
// spawn search would not, a direct path accepted without an existence check)
// is a bug in one of them.
//
// `envp` is the child's complete environment (PATH taken from it) or NULL for
// the caller's own; `cwd` is where the child's relative paths resolve (NULL =
// the caller's current directory). The result is a malloc'd UTF-8 path in the
// canonical `/` form, or NULL with errno set.

#if defined(_WIN32) || defined(_WIN64)

// The Windows spellings of the canonical path helpers: paths live as UTF-16
// inside the checks (non-ASCII names must resolve) and come out as `/`-formed
// UTF-8, the form every Path in Koral is kept in.
static int koral_win_is_file(const wchar_t* wpath) {
    DWORD attrs = GetFileAttributesW(wpath);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

static char* koral_win_slash_utf8(const wchar_t* wpath) {
    char* utf8 = __koral_wide_to_utf8(wpath);
    if (!utf8) return NULL;
    for (char* p = utf8; *p; p++) {
        if (*p == '\\') *p = '/';
    }
    return utf8;
}

static int koral_win_is_absolute(const wchar_t* path) {
    if (!path || !path[0]) return 0;
    return path[0] == L'\\' || path[0] == L'/' ||
           (path[1] != L'\0' && path[1] == L':');
}

static int koral_win_has_extension(const wchar_t* path) {
    const wchar_t* base = wcsrchr(path, L'\\');
    const wchar_t* slash = wcsrchr(path, L'/');
    if (!base || (slash && slash > base)) base = slash;
    base = base ? base + 1 : path;
    const wchar_t* dot = wcsrchr(base, L'.');
    return dot != NULL && dot != base;
}

// Try the exact spelling of `dir + base`. Returns malloc'd UTF-8 or NULL.
static char* koral_win_try_exact_candidate(
    const wchar_t* dir,
    const wchar_t* base
) {
    wchar_t cand[MAX_PATH * 4];
    if (dir && dir[0]) {
        if (_snwprintf(cand, MAX_PATH * 4, L"%s\\%s", dir, base) > 0 &&
            koral_win_is_file(cand)) {
            return koral_win_slash_utf8(cand);
        }
    } else {
        if (_snwprintf(cand, MAX_PATH * 4, L"%s", base) > 0 &&
            koral_win_is_file(cand)) {
            return koral_win_slash_utf8(cand);
        }
    }
    return NULL;
}

// Windows command lookup uses PATHEXT, as Python's shutil.which and Go's
// os/exec.LookPath do. A suffixed name is first tried literally, then with
// PATHEXT suffixes. Extensionless names do not resolve to extensionless files.
static char* koral_win_try_program_candidates(
    const wchar_t* dir,
    const wchar_t* base,
    const wchar_t* pathext
) {
    if (koral_win_has_extension(base)) {
        char* exact = koral_win_try_exact_candidate(dir, base);
        if (exact) return exact;
    }

    const wchar_t* p = pathext;
    while (p && *p) {
        while (*p == L';') p++;
        if (!*p) break;
        const wchar_t* end = wcschr(p, L';');
        size_t ext_len = end ? (size_t)(end - p) : wcslen(p);
        wchar_t candidate_name[MAX_PATH * 4];
        size_t base_len = wcslen(base);
        if (base_len + ext_len < (MAX_PATH * 4)) {
            memcpy(candidate_name, base, base_len * sizeof(wchar_t));
            const wchar_t* ext = p;
            size_t written = base_len;
            if (ext_len > 0 && ext[0] != L'.') {
                candidate_name[written++] = L'.';
            }
            memcpy(candidate_name + written, ext, ext_len * sizeof(wchar_t));
            candidate_name[written + ext_len] = L'\0';
            char* hit = koral_win_try_exact_candidate(dir, candidate_name);
            if (hit) return hit;
        }
        if (!end) break;
        p = end;
    }
    return NULL;
}

static char* koral_win_try_default_program_dirs(
    const wchar_t* base,
    const wchar_t* pathext
) {
    wchar_t app_path[MAX_PATH * 8];
    DWORD app_len = GetModuleFileNameW(NULL, app_path, MAX_PATH * 8);
    if (app_len != 0 && app_len < MAX_PATH * 8) {
        wchar_t* slash = wcsrchr(app_path, L'\\');
        wchar_t* forward = wcsrchr(app_path, L'/');
        wchar_t* end = !slash || (forward && forward > slash)
                           ? forward
                           : slash;
        if (end) {
            *end = L'\0';
            char* hit = koral_win_try_program_candidates(
                app_path, base, pathext);
            if (hit) return hit;
        }
    }

    wchar_t system_dir[MAX_PATH * 4];
    DWORD system_len = GetSystemDirectoryW(system_dir, MAX_PATH * 4);
    if (system_len != 0 && system_len < MAX_PATH * 4) {
        char* hit = koral_win_try_program_candidates(
            system_dir, base, pathext);
        if (hit) return hit;
    }

    wchar_t windows_dir[MAX_PATH * 4];
    DWORD windows_len = GetWindowsDirectoryW(windows_dir, MAX_PATH * 4);
    if (windows_len != 0 && windows_len < MAX_PATH * 4) {
        char* hit = koral_win_try_program_candidates(
            windows_dir, base, pathext);
        if (hit) return hit;
    }
    return NULL;
}

static wchar_t* koral_win_environment_value(
    char* const* envp,
    const char* name
) {
    if (envp) {
        size_t n = strlen(name);
        for (int i = 0; envp[i]; i++) {
            if (_strnicmp(envp[i], name, (unsigned int)n) == 0 &&
                envp[i][n] == '=') {
                return __koral_utf8_to_wide(envp[i] + n + 1);
            }
        }
        return NULL;
    }

    wchar_t wname[64];
    int count = MultiByteToWideChar(
        CP_UTF8, 0, name, -1, wname, (int)(sizeof(wname) / sizeof(wname[0])));
    if (count == 0) {
        __koral_win_record_error(GetLastError());
        return NULL;
    }
    DWORD need = GetEnvironmentVariableW(wname, NULL, 0);
    if (need == 0) return NULL;
    wchar_t* value = (wchar_t*)malloc(need * sizeof(wchar_t));
    if (!value) {
        __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    if (GetEnvironmentVariableW(wname, value, need) == 0) {
        DWORD error = GetLastError();
        free(value);
        __koral_win_record_error(error);
        return NULL;
    }
    return value;
}

static char* __koral_resolve_program(const char* program, char* const* envp, const char* cwd) {
    if (!program || !program[0]) {
        __koral_win_record_error(ERROR_FILE_NOT_FOUND);
        return NULL;
    }
    wchar_t* wname = __koral_utf8_to_wide(program);
    if (!wname) return NULL;

    int has_sep = wcschr(wname, L'/') != NULL || wcschr(wname, L'\\') != NULL;
    int rooted = wname[0] == L'/' || wname[0] == L'\\' ||
                 (wname[0] != L'\0' && wname[1] == L':');

    // A name with a directory component is a literal path -- no PATH
    // directory search, but Windows PATHEXT candidates still apply. Relative
    // spellings anchor where the child's
    // working directory will be, exactly like exec.
    if (has_sep || rooted) {
        wchar_t full[MAX_PATH * 4];
        const wchar_t* target = wname;
        wchar_t* wcwd = NULL;
        if (!rooted) {
            if (cwd && cwd[0]) {
                wcwd = __koral_utf8_to_wide(cwd);
            } else {
                wcwd = (wchar_t*)malloc((MAX_PATH * 4) * sizeof(wchar_t));
                if (!wcwd) {
                    __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                } else if (GetCurrentDirectoryW(MAX_PATH * 4, wcwd) == 0) {
                    DWORD error = GetLastError();
                    free(wcwd);
                    wcwd = NULL;
                    __koral_win_record_error(error);
                }
            }
            if (wcwd) {
                if (_snwprintf(full, MAX_PATH * 4, L"%s\\%s", wcwd, wname) > 0) {
                    target = full;
                }
                free(wcwd);
            }
        }
        wchar_t norm[MAX_PATH * 4];
        wcsncpy(norm, target, MAX_PATH * 4 - 1);
        norm[MAX_PATH * 4 - 1] = L'\0';
        for (wchar_t* p = norm; *p; p++) {
            if (*p == L'/') *p = L'\\';
        }
        wchar_t* wpathext = koral_win_environment_value(envp, "PATHEXT");
        if (!wpathext || !wpathext[0]) {
            free(wpathext);
            wpathext = __koral_win_wcsdup(L".COM;.EXE;.BAT;.CMD");
        }
        if (!wpathext) {
            free(wname);
            if (__koral_system_error_latest_domain()
                    == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
                __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            }
            return NULL;
        }
        char* result = koral_win_try_program_candidates(NULL, norm, wpathext);
        free(wpathext);
        free(wname);
        if (!result
                && __koral_system_error_latest_domain()
                    == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_win_record_error(ERROR_FILE_NOT_FOUND);
        }
        return result;
    }

    wchar_t* wpath = koral_win_environment_value(envp, "PATH");
    wchar_t* wpathext = koral_win_environment_value(envp, "PATHEXT");
    if (!wpathext || !wpathext[0]) {
        free(wpathext);
        wpathext = __koral_win_wcsdup(L".COM;.EXE;.BAT;.CMD");
    }
    if (!wpathext) {
        free(wpath);
        free(wname);
        if (__koral_system_error_latest_domain()
                == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
        }
        return NULL;
    }

    // A bare name consults PATH only. Empty or relative PATH entries are
    // implicit current-directory hits (Go ErrDot), so we deliberately do not
    // accept them. With an explicit child cwd, a relative PATH entry is instead
    // anchored to that cwd, yielding an absolute candidate when cwd is
    // absolute. This keeps find_program and spawn executable-equivalent while
    // avoiding implicit CWD hijacks.
    if (wpath) {
        wchar_t* p = wpath;
        while (*p) {
            wchar_t* sep = wcschr(p, L';');
            size_t len = sep ? (size_t)(sep - p) : wcslen(p);
            wchar_t dir[MAX_PATH * 4];
            if (len > 0 && len < MAX_PATH * 4) {
                memcpy(dir, p, len * sizeof(wchar_t));
                dir[len] = L'\0';
                size_t dl = wcslen(dir);
                while (dl > 0 && (dir[dl - 1] == L'\\' || dir[dl - 1] == L'/')) {
                    dir[--dl] = L'\0';
                }
                wchar_t search_dir[MAX_PATH * 4];
                const wchar_t* effective_dir = dir;
                if (!koral_win_is_absolute(dir)) {
                    if (!cwd || !cwd[0]) {
                        effective_dir = NULL;
                    } else {
                        wchar_t* wcwd = __koral_utf8_to_wide(cwd);
                        if (!wcwd) {
                            effective_dir = NULL;
                        } else if (_snwprintf(
                                search_dir, MAX_PATH * 4, L"%s\\%s", wcwd, dir) > 0) {
                            effective_dir = search_dir;
                        } else {
                            effective_dir = NULL;
                        }
                        free(wcwd);
                    }
                }
                if (effective_dir) {
                    char* hit = koral_win_try_program_candidates(
                        effective_dir, wname, wpathext);
                    if (hit) {
                        free(wpath);
                        free(wpathext);
                        free(wname);
                        return hit;
                    }
                }
            }
            if (!sep) break;
            p = sep + 1;
        }
    } else {
        char* hit = koral_win_try_default_program_dirs(wname, wpathext);
        if (hit) {
            free(wpath);
            free(wpathext);
            free(wname);
            return hit;
        }
    }

    free(wpath);
    free(wpathext);
    free(wname);
    if (__koral_system_error_latest_domain()
            == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
        __koral_win_record_error(ERROR_FILE_NOT_FOUND);
    }
    return NULL;
}

#else  // POSIX

static char* __koral_resolve_program(const char* program, char* const* envp, const char* cwd) {
    if (!program || !program[0]) {
        errno = ENOENT;
        __koral_errno_record_error(errno);
        return NULL;
    }
    if (strchr(program, '/')) {
        // A direct path resolves against the child's cwd (like exec) and must
        // be a real, executable file -- a name that would fail the exec is a
        // lookup miss here, not a path handed back to fail later.
        char check[4096];
        const char* target = program;
        if (program[0] != '/' && cwd && cwd[0]) {
            int n = snprintf(check, sizeof(check), "%s/%s", cwd, program);
            if (n > 0 && n < (int)sizeof(check)) target = check;
        }
        struct stat st;
        if (stat(target, &st) == 0 && !S_ISDIR(st.st_mode) && access(target, X_OK) == 0) {
            char* result = strdup(program);
            if (!result) __koral_errno_record_error(ENOMEM);
            return result;
        }
        errno = (stat(target, &st) == 0) ? EACCES : ENOENT;
        __koral_errno_record_error(errno);
        return NULL;
    }

    const char* path_val = NULL;
    if (envp) {
        for (int i = 0; envp[i]; i++) {
            if (strncmp(envp[i], "PATH=", 5) == 0) {
                path_val = envp[i] + 5;
                break;
            }
        }
    } else {
        path_val = getenv("PATH");
    }
    char default_path[256];
    if (!path_val) {
        // execvp with an unset PATH falls back to the system default.
#if defined(_CS_PATH)
        size_t n = confstr(_CS_PATH, default_path, sizeof(default_path));
        if (n == 0 || n > sizeof(default_path)) {
            strcpy(default_path, "/bin:/usr/bin");
        }
#else
        strcpy(default_path, "/bin:/usr/bin");
#endif
        path_val = default_path;
    }

    char candidate[4096];
    int saw_eacces = 0;
    const char* p = path_val;
    for (;;) {
        const char* sep = strchr(p, ':');
        int entry_len = sep ? (int)(sep - p) : (int)strlen(p);
        int n;
        if (entry_len == 0) {
            // An empty PATH entry means the current directory (the child's,
            // once cwd is applied).
            n = (cwd && cwd[0])
                ? snprintf(candidate, sizeof(candidate), "%s/%s", cwd, program)
                : snprintf(candidate, sizeof(candidate), "%s", program);
        } else if (p[0] == '/') {
            n = snprintf(candidate, sizeof(candidate), "%.*s/%s", entry_len, p, program);
        } else {
            n = (cwd && cwd[0])
                ? snprintf(candidate, sizeof(candidate), "%s/%.*s/%s", cwd, entry_len, p, program)
                : snprintf(candidate, sizeof(candidate), "%.*s/%s", entry_len, p, program);
        }
        if (n > 0 && n < (int)sizeof(candidate)) {
            struct stat st;
            if (stat(candidate, &st) == 0) {
                if (!S_ISDIR(st.st_mode) && access(candidate, X_OK) == 0) {
                    // Go's command lookup classifies a relative PATH hit as
                    // ErrDot. Keep the same security boundary here: only an
                    // absolute hit (or an explicitly relative direct path
                    // above) is an implicit lookup result.
                    if (candidate[0] == '/') {
                        char* result = strdup(candidate);
                        if (!result) __koral_errno_record_error(ENOMEM);
                        return result;
                    }
                    saw_eacces = 1;
                } else {
                    saw_eacces = 1;
                }
            } else if (errno == EACCES || errno == EPERM) {
                saw_eacces = 1;
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
    errno = saw_eacces ? EACCES : ENOENT;
    __koral_errno_record_error(errno);
    return NULL;
}

#endif

// --- __koral_find_program ---
// The public lookup: the same resolver spawn execs with. Writes the resolved
// `/`-formed UTF-8 path into out_buf and returns 0; returns -1 untouched when
// the program does not resolve.
int32_t __koral_find_program(const char* name, char* out_buf, uint64_t out_len) {
    if (name == NULL || out_buf == NULL || out_len == 0) return -1;
    char* resolved = __koral_resolve_program(name, NULL, NULL);
    if (resolved == NULL) return -1;
    size_t n = strlen(resolved);
    if (n + 1 > out_len) {
        free(resolved);
        return -1;
    }
    memcpy(out_buf, resolved, n + 1);
    free(resolved);
    return 0;
}

// --- Wait operations ---

#if defined(_WIN32) || defined(_WIN64)

#define KORAL_PROCESS_HANDLE_CAPACITY 8192

typedef struct {
    DWORD pid;
    HANDLE handle;
} KoralProcessHandleEntry;

static SRWLOCK g_koral_process_handle_lock = SRWLOCK_INIT;
static KoralProcessHandleEntry g_koral_process_handles[KORAL_PROCESS_HANDLE_CAPACITY];

static int koral_process_handle_register(DWORD pid, HANDLE handle) {
    if (pid == 0 || handle == NULL) return 0;

    AcquireSRWLockExclusive(&g_koral_process_handle_lock);
    int empty_slot = -1;
    for (int i = 0; i < KORAL_PROCESS_HANDLE_CAPACITY; i++) {
        if (g_koral_process_handles[i].pid == pid) {
            if (g_koral_process_handles[i].handle != NULL) {
                CloseHandle(g_koral_process_handles[i].handle);
            }
            g_koral_process_handles[i].handle = handle;
            ReleaseSRWLockExclusive(&g_koral_process_handle_lock);
            return 1;
        }
        if (empty_slot < 0 && g_koral_process_handles[i].pid == 0) {
            empty_slot = i;
        }
    }

    if (empty_slot >= 0) {
        g_koral_process_handles[empty_slot].pid = pid;
        g_koral_process_handles[empty_slot].handle = handle;
        ReleaseSRWLockExclusive(&g_koral_process_handle_lock);
        return 1;
    }

    ReleaseSRWLockExclusive(&g_koral_process_handle_lock);
    return 0;
}

static HANDLE koral_process_handle_peek(DWORD pid) {
    if (pid == 0) return NULL;

    HANDLE result = NULL;
    AcquireSRWLockShared(&g_koral_process_handle_lock);
    for (int i = 0; i < KORAL_PROCESS_HANDLE_CAPACITY; i++) {
        if (g_koral_process_handles[i].pid == pid) {
            result = g_koral_process_handles[i].handle;
            break;
        }
    }
    ReleaseSRWLockShared(&g_koral_process_handle_lock);
    return result;
}

HANDLE __koral_process_handle_duplicate(DWORD pid) {
    if (pid == 0) return NULL;
    HANDLE duplicate = NULL;
    AcquireSRWLockShared(&g_koral_process_handle_lock);
    for (int i = 0; i < KORAL_PROCESS_HANDLE_CAPACITY; i++) {
        if (g_koral_process_handles[i].pid == pid) {
            HANDLE handle = g_koral_process_handles[i].handle;
            if (handle != NULL) {
                (void)DuplicateHandle(
                    GetCurrentProcess(), handle,
                    GetCurrentProcess(), &duplicate,
                    SYNCHRONIZE, FALSE, 0);
            }
            break;
        }
    }
    ReleaseSRWLockShared(&g_koral_process_handle_lock);
    return duplicate;
}

static HANDLE koral_process_handle_take(DWORD pid) {
    if (pid == 0) return NULL;

    HANDLE result = NULL;
    AcquireSRWLockExclusive(&g_koral_process_handle_lock);
    for (int i = 0; i < KORAL_PROCESS_HANDLE_CAPACITY; i++) {
        if (g_koral_process_handles[i].pid == pid) {
            result = g_koral_process_handles[i].handle;
            g_koral_process_handles[i].pid = 0;
            g_koral_process_handles[i].handle = NULL;
            break;
        }
    }
    ReleaseSRWLockExclusive(&g_koral_process_handle_lock);
    return result;
}

static void koral_process_handle_close(DWORD pid) {
    HANDLE h = koral_process_handle_take(pid);
    if (h != NULL) {
        CloseHandle(h);
    }
}

// Terminate a registered child through its table handle. The lookup and the
// TerminateProcess call run under the table lock, so the reap path (which
// removes the entry exclusively) can never close the handle underneath us.
static int koral_process_handle_signal(DWORD pid, int signal) {
    (void)signal;
    if (pid == 0) return -1;

    int rc = 1;
    AcquireSRWLockShared(&g_koral_process_handle_lock);
    for (int i = 0; i < KORAL_PROCESS_HANDLE_CAPACITY; i++) {
        if (g_koral_process_handles[i].pid == pid) {
            if (g_koral_process_handles[i].handle == NULL) break;
            // TerminateProcess on an already-exited process reports success,
            // which is exactly the "already exited => OK" contract.
            rc = TerminateProcess(g_koral_process_handles[i].handle, 1) ? 0 : -1;
            if (rc < 0) {
                __koral_win_record_error(GetLastError());
            }
            break;
        }
    }
    ReleaseSRWLockShared(&g_koral_process_handle_lock);
    return rc;
}

#endif

#if !defined(_WIN32) && !defined(_WIN64)
// The detached reaper's body: consume the wait record of one pid and exit.
// The arg is the pid itself -- the thread holds nothing else (it may run from
// the Drop of the last handle, where resurrecting Koral state is forbidden).
static void* koral_reap_thread(void* arg) {
    uint32_t pid = (uint32_t)(uintptr_t)arg;
    int status;
    while (waitpid((pid_t)pid, &status, 0) < 0) {
        if (errno != EINTR) break;  // ECHILD: reaped elsewhere, nothing to do
    }
    return NULL;
}
#endif

// --- __koral_reap_detached ---
// Hand an unreaped child to a reclaimer when its handle is dropped or
// detached. POSIX: a detached pthread blocks in waitpid and consumes the wait
// record, so no zombie outlives the handle. Windows: a process object needs
// no reaping -- closing the table handle reclaims it. Called only when the
// child has not been reaped, and takes no reference on any Koral object (it
// runs from Drop), so it captures nothing but the pid.
void __koral_reap_detached(uint32_t pid) {
    (void)__koral_process_release_poll_source(pid);
#if defined(_WIN32) || defined(_WIN64)
    koral_process_handle_close((DWORD)pid);
#else
    {
        pthread_t thread;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        int rc = pthread_create(&thread, &attr, koral_reap_thread, (void*)(uintptr_t)pid);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            // Out of OS threads: a Koral caller waits through its group
            // poller instead of blocking the carrier inline.
            if (__koral_process_wait(pid, -1) == 1) {
                int status;
                while (waitpid((pid_t)pid, &status, WNOHANG) < 0 &&
                       errno == EINTR) {}
                (void)__koral_process_release_poll_source(pid);
            }
        }
    }
#endif
}

// Normalize ru_maxrss to bytes. The unit is platform-dependent:
// macOS reports bytes, Linux/BSD report kilobytes.
#if !defined(_WIN32) && !defined(_WIN64)
static uint64_t koral_maxrss_to_bytes(const struct rusage* ru) {
#if defined(__APPLE__) && defined(__MACH__)
    return (uint64_t)ru->ru_maxrss;            // macOS: already bytes
#else
    return (uint64_t)ru->ru_maxrss * 1024u;    // Linux/BSD: kilobytes
#endif
}
#endif

int32_t __koral_waitpid(uint32_t pid) {
    if (__koral_process_wait(pid, -1) != 1) {
        return -1;
    }
#if defined(_WIN32) || defined(_WIN64)
    HANDLE h = koral_process_handle_take((DWORD)pid);
    if (h == NULL) {
        h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    }
    if (h == NULL) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    DWORD wait_result = WaitForSingleObject(h, 0);
    DWORD error = wait_result == WAIT_FAILED ? GetLastError() : 0;
    CloseHandle(h);
    (void)__koral_process_release_poll_source(pid);
    if (wait_result != WAIT_OBJECT_0) {
        __koral_win_record_error(error);
        return -1;
    }
    return 0;
#else
    int status;
    pid_t waited;
    do {
        waited = waitpid((pid_t)pid, &status, WNOHANG);
    } while (waited < 0 && errno == EINTR);
    if (waited == 0) {
        errno = EAGAIN;
        __koral_errno_record_error(errno);
        return -1;
    }
    if (waited < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    (void)__koral_process_release_poll_source(pid);
    return 0;
#endif
}

int32_t __koral_waitpid_full(uint32_t pid, int32_t* exit_code, int32_t* signal_num, uint64_t* out_maxrss_bytes) {
    if (__koral_process_wait(pid, -1) != 1) {
        return -1;
    }
#if defined(_WIN32) || defined(_WIN64)
    HANDLE h = koral_process_handle_take((DWORD)pid);
    if (h == NULL) {
        h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION, FALSE, (DWORD)pid);
    }
    if (h == NULL) {
        __koral_win_record_error(GetLastError());
        return -1;
    }
    DWORD wait_result = WaitForSingleObject(h, 0);
    if (wait_result != WAIT_OBJECT_0) {
        DWORD error = GetLastError();
        CloseHandle(h);
        __koral_win_record_error(error);
        return -1;
    }
    DWORD code;
    if (!GetExitCodeProcess(h, &code)) {
        DWORD error = GetLastError();
        CloseHandle(h);
        __koral_win_record_error(error);
        return -1;
    }
    if (out_maxrss_bytes != NULL) {
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) {
            *out_maxrss_bytes = (uint64_t)pmc.PeakWorkingSetSize;
        } else {
            *out_maxrss_bytes = 0;
        }
    }
    CloseHandle(h);
    *exit_code = (int32_t)code;
    *signal_num = 0;
    (void)__koral_process_release_poll_source(pid);
    return 0;
#else
    int status;
    struct rusage ru;
    pid_t waited;
    do {
        waited = wait4((pid_t)pid, &status, WNOHANG, &ru);
    } while (waited < 0 && errno == EINTR);
    if (waited == 0) {
        errno = EAGAIN;
        __koral_errno_record_error(errno);
        return -1;
    }
    if (waited < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (WIFEXITED(status)) {
        *exit_code = (int32_t)WEXITSTATUS(status);
        *signal_num = 0;
    } else if (WIFSIGNALED(status)) {
        *exit_code = -1;
        *signal_num = (int32_t)WTERMSIG(status);
    } else {
        *exit_code = -1;
        *signal_num = 0;
    }
    if (out_maxrss_bytes != NULL) {
        *out_maxrss_bytes = koral_maxrss_to_bytes(&ru);
    }
    (void)__koral_process_release_poll_source(pid);
    return 0;
#endif
}

int32_t __koral_try_waitpid(uint32_t pid, int32_t* exit_code, int32_t* signal_num, uint64_t* out_maxrss_bytes) {
#if defined(_WIN32) || defined(_WIN64)
    HANDLE h = koral_process_handle_peek((DWORD)pid);
    int using_registry_handle = (h != NULL);
    if (h == NULL) {
        h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_INFORMATION, FALSE, (DWORD)pid);
    }
    if (h == NULL) {
        __koral_win_record_error(GetLastError());
        return -1;
    }

    DWORD wait_result = WaitForSingleObject(h, 0);
    if (wait_result == WAIT_TIMEOUT) {
        if (!using_registry_handle) {
            CloseHandle(h);
        }
        return 0;  // still running
    }
    if (wait_result != WAIT_OBJECT_0) {
        DWORD error = GetLastError();
        if (using_registry_handle) {
            koral_process_handle_close((DWORD)pid);
        } else {
            CloseHandle(h);
        }
        __koral_win_record_error(error);
        return -1;
    }

    DWORD code;
    if (!GetExitCodeProcess(h, &code)) {
        DWORD error = GetLastError();
        if (using_registry_handle) {
            koral_process_handle_close((DWORD)pid);
        } else {
            CloseHandle(h);
        }
        __koral_win_record_error(error);
        return -1;
    }

    if (out_maxrss_bytes != NULL) {
        PROCESS_MEMORY_COUNTERS pmc;
        if (GetProcessMemoryInfo(h, &pmc, sizeof(pmc))) {
            *out_maxrss_bytes = (uint64_t)pmc.PeakWorkingSetSize;
        } else {
            *out_maxrss_bytes = 0;
        }
    }

    if (using_registry_handle) {
        koral_process_handle_close((DWORD)pid);
    } else {
        CloseHandle(h);
    }

    *exit_code = (int32_t)code;
    *signal_num = 0;
    (void)__koral_process_release_poll_source(pid);
    return 1;  // exited
#else
    int status;
    struct rusage ru;
    pid_t result = wait4((pid_t)pid, &status, WNOHANG, &ru);
    if (result < 0) {
        __koral_errno_record_error(errno);
        return -1;
    }
    if (result == 0) return 0;  // still running
    if (WIFEXITED(status)) {
        *exit_code = (int32_t)WEXITSTATUS(status);
        *signal_num = 0;
    } else if (WIFSIGNALED(status)) {
        *exit_code = -1;
        *signal_num = (int32_t)WTERMSIG(status);
    } else {
        *exit_code = -1;
        *signal_num = 0;
    }
    // wait4 only fills rusage when a child was actually reaped.
    if (out_maxrss_bytes != NULL) {
        *out_maxrss_bytes = koral_maxrss_to_bytes(&ru);
    }
    (void)__koral_process_release_poll_source(pid);
    return 1;  // exited
#endif
}


// --- __koral_spawn ---

#if defined(_WIN32) || defined(_WIN64)

// Quote one argument according to CommandLineToArgvW: N backslashes plus a
// quote become 2N+1 backslashes plus a quote (or 2N at the end). Return the
// offset after writing.
static int koral_quote_one(char* dst, int pos, int cap, const char* arg) {
    if (pos < cap) dst[pos++] = '"';
    int backslashes = 0;
    for (const char* p = arg; *p && pos < cap; p++) {
        if (*p == '\\') {
            backslashes++;
            continue;
        }
        if (*p == '"') {
            for (int k = 0; k < 2 * backslashes + 1 && pos < cap; k++) {
                dst[pos++] = '\\';
            }
            backslashes = 0;
            dst[pos++] = '"';
            continue;
        }
        for (int k = 0; k < backslashes && pos < cap; k++) {
            dst[pos++] = '\\';
        }
        backslashes = 0;
        dst[pos++] = *p;
    }
    for (int k = 0; k < 2 * backslashes && pos < cap; k++) {
        dst[pos++] = '\\';
    }
    if (pos < cap) dst[pos++] = '"';
    return pos;
}

// Quote all arguments into one command line (each argument is quoted), and
// return the offset after writing.
static int koral_build_cmdline(char* dst, int cap, char* const* argv, int argc) {
    int pos = 0;
    for (int i = 0; i < argc && pos < cap - 64; i++) {
        if (i > 0) dst[pos++] = ' ';
        pos = koral_quote_one(dst, pos, cap - 2, argv[i]);
    }
    dst[pos] = '\0';
    return pos;
}

static int __koral_win_create_overlapped_pipe(
    HANDLE* parent, HANDLE* child, int parent_reads,
    SECURITY_ATTRIBUTES* security) {
    static volatile LONG sequence = 0;
    wchar_t name[160];
    DWORD seq = (DWORD)InterlockedIncrement(&sequence);
    _snwprintf(
        name, (size_t)(sizeof(name) / sizeof(name[0])),
        L"\\\\.\\pipe\\koral-%lu-%I64x-%lu",
        (unsigned long)GetCurrentProcessId(),
        (unsigned long long)GetTickCount64(),
        (unsigned long)seq);
    name[(sizeof(name) / sizeof(name[0])) - 1] = L'\0';
    HANDLE server = CreateNamedPipeW(
        name,
        (parent_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
            FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1, 4096, 4096, 0, security);
    if (server == INVALID_HANDLE_VALUE) {
        __koral_win_record_error(GetLastError());
        return 0;
    }
    HANDLE client = CreateFileW(
        name, parent_reads ? GENERIC_WRITE : GENERIC_READ,
        0, security, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (client == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        CloseHandle(server);
        __koral_win_record_error(error);
        return 0;
    }
    if (!ConnectNamedPipe(server, NULL) &&
        GetLastError() != ERROR_PIPE_CONNECTED) {
        DWORD error = GetLastError();
        CloseHandle(client);
        CloseHandle(server);
        __koral_win_record_error(error);
        return 0;
    }
    if (!SetHandleInformation(server, HANDLE_FLAG_INHERIT, 0)) {
        DWORD error = GetLastError();
        CloseHandle(client);
        CloseHandle(server);
        __koral_win_record_error(error);
        return 0;
    }
    *parent = server;
    *child = client;
    return 1;
}

int32_t __koral_spawn(
    const uint8_t* program,
    const uint8_t** argv, int32_t argc,
    const uint8_t** envp, int32_t envc,
    const uint8_t* cwd,
    int32_t stdin_mode, int32_t stdout_mode, int32_t stderr_mode,
    int32_t stdin_fd_in, int32_t stdout_fd_in, int32_t stderr_fd_in,
    KoralProcess* out
) {
    HANDLE stdin_read = INVALID_HANDLE_VALUE, stdin_write = INVALID_HANDLE_VALUE;
    HANDLE stdout_read = INVALID_HANDLE_VALUE, stdout_write = INVALID_HANDLE_VALUE;
    HANDLE stderr_read = INVALID_HANDLE_VALUE, stderr_write = INVALID_HANDLE_VALUE;
    HANDLE stdin_file = INVALID_HANDLE_VALUE;
    HANDLE stdout_file = INVALID_HANDLE_VALUE;
    HANDLE stderr_file = INVALID_HANDLE_VALUE;
    SECURITY_ATTRIBUTES sa = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
    // Declared up front: the resolver-miss path exits through `fail:` with the
    // same classification a missing module gets from CreateProcessW.
    int32_t win_spawn_code = -1;

    // Parent endpoints are overlapped named-pipe handles so the runtime can
    // park their reads/writes on the group's IOCP. Child endpoints stay
    // synchronous and are the handles inherited as standard input/output.
    if (stdin_mode == 1) {
        if (!__koral_win_create_overlapped_pipe(
                &stdin_write, &stdin_read, 0, &sa)) {
            return -1;
        }
    }
    if (stdout_mode == 1) {
        if (!__koral_win_create_overlapped_pipe(
                &stdout_read, &stdout_write, 1, &sa)) {
            goto fail;
        }
    }
    if (stderr_mode == 1) {
        if (!__koral_win_create_overlapped_pipe(
                &stderr_read, &stderr_write, 1, &sa)) {
            goto fail;
        }
    }
    // Mode 3: DuplicateHandle from the caller-provided CRT fd (inheritable copy)
    if (stdin_mode == 3) {
        HANDLE src = (HANDLE)_get_osfhandle(stdin_fd_in);
        if (src == INVALID_HANDLE_VALUE) {
            __koral_win_record_error(ERROR_INVALID_HANDLE);
            goto fail;
        }
        if (!DuplicateHandle(GetCurrentProcess(), src,
                             GetCurrentProcess(), &stdin_file,
                             0, TRUE, DUPLICATE_SAME_ACCESS)) {
            __koral_win_record_error(GetLastError());
            goto fail;
        }
    }
    if (stdout_mode == 3) {
        HANDLE src = (HANDLE)_get_osfhandle(stdout_fd_in);
        if (src == INVALID_HANDLE_VALUE) {
            __koral_win_record_error(ERROR_INVALID_HANDLE);
            goto fail;
        }
        if (!DuplicateHandle(GetCurrentProcess(), src,
                             GetCurrentProcess(), &stdout_file,
                             0, TRUE, DUPLICATE_SAME_ACCESS)) {
            __koral_win_record_error(GetLastError());
            goto fail;
        }
    }
    if (stderr_mode == 3) {
        HANDLE src = (HANDLE)_get_osfhandle(stderr_fd_in);
        if (src == INVALID_HANDLE_VALUE) {
            __koral_win_record_error(ERROR_INVALID_HANDLE);
            goto fail;
        }
        if (!DuplicateHandle(GetCurrentProcess(), src,
                             GetCurrentProcess(), &stderr_file,
                             0, TRUE, DUPLICATE_SAME_ACCESS)) {
            __koral_win_record_error(GetLastError());
            goto fail;
        }
    }

    // Build command line string as UTF-8 first, then widen it for
    // CreateProcessW. Args and paths can hold non-ASCII text. Every arg is
    // quoted, so CommandLineToArgvW rules apply: a run of N backslashes before
    // a quote becomes 2N+1 backslashes plus the quote, and before the closing
    // quote a run of N becomes 2N.
    char cmdline[32768];
    int pos = koral_build_cmdline(cmdline, 32768, (char* const*)argv, argc);

    wchar_t* wcmdline = __koral_utf8_to_wide(cmdline);
    if (!wcmdline) goto fail;
    wchar_t* wprogram = __koral_utf8_to_wide((const char*)program);
    if (!wprogram) {
        free(wcmdline);
        goto fail;
    }
    wchar_t* wwork_dir = NULL;
    if (cwd && cwd[0]) {
        wwork_dir = __koral_utf8_to_wide((const char*)cwd);
        if (!wwork_dir) {
            free(wcmdline);
            free(wprogram);
            goto fail;
        }
    }

    // Build the environment block as UTF-16, the form
    // CREATE_UNICODE_ENVIRONMENT declares. Each entry is `NAME=VALUE\0`, and
    // the block ends with an extra `\0`. envc < 0 means "inherit"; envc >= 0
    // passes the child's COMPLETE environment (envc == 0 => empty env block).
    wchar_t* env_block = NULL;
    if (envc >= 0) {
        // The block is a run of `NAME=VALUE\0` strings plus the block
        // terminator. An EMPTY environment is one empty string plus that
        // terminator -- two null characters; a single null makes
        // CreateProcessW reject the block outright.
        size_t total = (envc == 0) ? 2 : 1;  // trailing extra null(s)
        for (int i = 0; i < envc; i++) {
            // WTF-8, not strict UTF-8: the byte-faithful raw env face can
            // carry a lone-surrogate entry into the child's block unchanged.
            wchar_t* wentry = __koral_utf8_to_wide((const char*)envp[i]);
            if (!wentry) {
                free(wcmdline);
                free(wprogram);
                free(wwork_dir);
                goto fail;
            }
            total += wcslen(wentry) + 1;
            free(wentry);
        }
        env_block = (wchar_t*)malloc(total * sizeof(wchar_t));
        if (!env_block) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            free(wcmdline);
            free(wprogram);
            free(wwork_dir);
            goto fail;
        }
        wchar_t* p = env_block;
        for (int i = 0; i < envc; i++) {
            // WTF-8, not strict UTF-8: the byte-faithful raw env face can
            // carry a lone-surrogate entry into the child's block unchanged.
            wchar_t* wentry = __koral_utf8_to_wide((const char*)envp[i]);
            if (!wentry) {
                free(env_block);
                free(wcmdline);
                free(wprogram);
                free(wwork_dir);
                goto fail;
            }
            size_t len = wcslen(wentry);
            memcpy(p, wentry, len * sizeof(wchar_t));
            p[len] = L'\0';
            p += len + 1;
            free(wentry);
        }
        *p = L'\0';
        if (envc == 0) {
            p[1] = L'\0';
        }
    }

    STARTUPINFOEXW si_ex;
    LPPROC_THREAD_ATTRIBUTE_LIST attribute_list = NULL;
    PROCESS_INFORMATION pi;
    memset(&si_ex, 0, sizeof(si_ex));
    si_ex.StartupInfo.cb = sizeof(si_ex);
    si_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;

    // stdin
    if (stdin_mode == 1) si_ex.StartupInfo.hStdInput = stdin_read;
    else if (stdin_mode == 2) si_ex.StartupInfo.hStdInput = INVALID_HANDLE_VALUE;
    else if (stdin_mode == 3) si_ex.StartupInfo.hStdInput = stdin_file;
    else si_ex.StartupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    // stdout
    if (stdout_mode == 1) si_ex.StartupInfo.hStdOutput = stdout_write;
    else if (stdout_mode == 2) si_ex.StartupInfo.hStdOutput = INVALID_HANDLE_VALUE;
    else if (stdout_mode == 3) si_ex.StartupInfo.hStdOutput = stdout_file;
    else si_ex.StartupInfo.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);

    // stderr
    if (stderr_mode == 1) si_ex.StartupInfo.hStdError = stderr_write;
    else if (stderr_mode == 2) si_ex.StartupInfo.hStdError = INVALID_HANDLE_VALUE;
    else if (stderr_mode == 3) si_ex.StartupInfo.hStdError = stderr_file;
    else if (stderr_mode == 4) {
        si_ex.StartupInfo.hStdError = si_ex.StartupInfo.hStdOutput;
    } else si_ex.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);

    memset(&pi, 0, sizeof(pi));
    // Resolve the program through the SAME resolver find_program reports
    // with -- one search order for both -- and hand CreateProcessW the
    // resolved path as lpApplicationName, so it performs no search of its
    // own and can never disagree with the lookup. The command line keeps the
    // caller's spelling, so the child's argv[0] is unchanged.
    //
    // A name that does not resolve is the same failure CreateProcess reports
    // for a missing module (mapped to the "program not found" spawn class).
    char* resolved = __koral_resolve_program(
        (const char*)program,
        (envc >= 0) ? (char* const*)envp : NULL,
        (cwd && cwd[0]) ? (const char*)cwd : NULL);
    wchar_t* wmodule = NULL;
    // Keep a copy of the resolved UTF-8 path (used as the first argument of the
    // /c body for .bat/.cmd; cmd's own CWD search order is not involved,
    // matching the search-order contract from #18).
    char resolved_utf8[8192];
    resolved_utf8[0] = '\0';
    if (resolved) {
        wmodule = __koral_utf8_to_wide(resolved);
        {
            size_t ri = 0;
            for (; resolved[ri] && ri + 1 < sizeof(resolved_utf8); ri++) {
                resolved_utf8[ri] = resolved[ri];
            }
            resolved_utf8[ri] = '\0';
        }
        free(resolved);
        if (wmodule) {
            for (wchar_t* p = wmodule; *p; p++) {
                if (*p == L'/') *p = L'\\';
            }
        }
    }
    if (!wmodule) {
        int32_t domain = __koral_system_error_latest_domain();
        if (domain == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_win_record_error(ERROR_FILE_NOT_FOUND);
            domain = KORAL_SYSTEM_ERROR_DOMAIN_WIN32;
        } else if (domain == KORAL_SYSTEM_ERROR_DOMAIN_ERRNO) {
            int32_t code = __koral_errno_snapshot_code();
            win_spawn_code =
                (code == ENOENT) ? -2
              : (code == EACCES || code == EPERM) ? -3
              : -1;
        } else if (domain == KORAL_SYSTEM_ERROR_DOMAIN_WIN32) {
            DWORD code = __koral_win32_snapshot_code();
            win_spawn_code =
                (code == ERROR_FILE_NOT_FOUND
                 || code == ERROR_PATH_NOT_FOUND) ? -2
              : (code == ERROR_ACCESS_DENIED) ? -3
              : -1;
        }
        if (domain == KORAL_SYSTEM_ERROR_DOMAIN_WIN32
                && win_spawn_code == -1
                && (__koral_win32_snapshot_code() == ERROR_FILE_NOT_FOUND
                    || __koral_win32_snapshot_code() == ERROR_PATH_NOT_FOUND)) {
            win_spawn_code = -2;
        }
        free(wcmdline);
        free(wprogram);
        free(wwork_dir);
        if (env_block) free(env_block);
        goto fail;
    }
    // .bat/.cmd can run only through cmd.exe (CreateProcess does not execute
    // batch files; the no-argument case works only by accident, and arguments
    // always break it). The wrapper is
    // `"<System32>\cmd.exe" /c ""<resolved>" <args>""`: cmd strips /c's outer
    // quote pair and leaves the original command line with each argument
    // quoted. Use the resolved path as the first argument to avoid a CWD
    // shadow. Contract (same as BatBadBut): batch arguments must not contain the
    // cmd metacharacters & | < > ^ % ! ", or control characters. Batch files
    // parse arguments a second time, and complete escaping is impossible; build
    // complex arguments by explicitly invoking cmd.exe.
    wchar_t* wapp = wmodule;
    wchar_t wcmd_exe[MAX_PATH * 8];
    {
        size_t wlen = wcslen(wmodule);
        int is_batch = wlen >= 4 &&
            (_wcsicmp(wmodule + wlen - 4, L".bat") == 0 ||
             _wcsicmp(wmodule + wlen - 4, L".cmd") == 0);
        if (is_batch) {
            for (int i = 1; i < argc; i++) {
                for (const char* p = (const char*)argv[i]; *p; p++) {
                    if (strchr("&|<>^%!\"\r\n", (unsigned char)*p) != NULL) {
                        __koral_record_error_text(
                            "spawn: batch file arguments with cmd metacharacters"
                            " are not supported");
                        free(wcmdline); free(wprogram); free(wmodule);
                        free(wwork_dir);
                        if (env_block) free(env_block);
                        goto fail;
                    }
                }
            }
            wchar_t sysdir[MAX_PATH * 4];
            if (GetSystemDirectoryW(sysdir, MAX_PATH * 4) == 0) {
                DWORD error = GetLastError();
                __koral_win_record_error(error);
                free(wcmdline);
                free(wprogram);
                free(wmodule);
                free(wwork_dir);
                if (env_block) free(env_block);
                goto fail;
            }
            _snwprintf(wcmd_exe, MAX_PATH * 8, L"%s\\cmd.exe", sysdir);
            char body[32768];
            int bpos = koral_quote_one(body, 0, 32700, resolved_utf8);
            for (int i = 1; i < argc && bpos < 32700; i++) {
                body[bpos++] = ' ';
                bpos = koral_quote_one(body, bpos, 32700, (const char*)argv[i]);
            }
            body[bpos] = '\0';
            wchar_t* wbody = __koral_utf8_to_wide(body);
            if (!wbody) {
                free(wcmdline); free(wprogram); free(wmodule);
                free(wwork_dir);
                if (env_block) free(env_block);
                goto fail;
            }
            size_t need = wcslen(wcmd_exe) + wcslen(wbody) + 16;
            wchar_t* wline = (wchar_t*)malloc(need * sizeof(wchar_t));
            if (!wline) {
                __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
                free(wbody);
                free(wcmdline); free(wprogram); free(wmodule);
                free(wwork_dir);
                if (env_block) free(env_block);
                goto fail;
            }
            _snwprintf(wline, need, L"\"%s\" /c \"%s\"", wcmd_exe, wbody);
            free(wbody);
            free(wcmdline);
            wcmdline = wline;
            wapp = wcmd_exe;
        }
    }
    HANDLE inherited_handles[3];
    SIZE_T inherited_count = 0;
    HANDLE standard_handles[3] = {
        si_ex.StartupInfo.hStdInput,
        si_ex.StartupInfo.hStdOutput,
        si_ex.StartupInfo.hStdError,
    };
    for (int i = 0; i < 3; i++) {
        HANDLE handle = standard_handles[i];
        if (handle == NULL || handle == INVALID_HANDLE_VALUE) {
            continue;
        }
        int duplicate = 0;
        for (SIZE_T j = 0; j < inherited_count; j++) {
            if (inherited_handles[j] == handle) {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate) {
            inherited_handles[inherited_count++] = handle;
        }
    }
    if (inherited_count > 0) {
        SIZE_T attribute_size = 0;
        if (InitializeProcThreadAttributeList(NULL, 1, 0, &attribute_size) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            DWORD error = GetLastError();
            __koral_win_record_error(
                error == 0 ? ERROR_INVALID_PARAMETER : error);
            free(wcmdline);
            free(wprogram);
            free(wmodule);
            free(wwork_dir);
            if (env_block) free(env_block);
            goto fail;
        }
        attribute_list =
            (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attribute_size);
        if (attribute_list == NULL) {
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
            free(wcmdline);
            free(wprogram);
            free(wmodule);
            free(wwork_dir);
            if (env_block) free(env_block);
            goto fail;
        }
        if (!InitializeProcThreadAttributeList(
                attribute_list, 1, 0, &attribute_size)) {
            DWORD error = GetLastError();
            __koral_win_record_error(error);
            free(attribute_list);
            attribute_list = NULL;
            free(wcmdline);
            free(wprogram);
            free(wmodule);
            free(wwork_dir);
            if (env_block) free(env_block);
            goto fail;
        }
        if (!UpdateProcThreadAttribute(
                attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                inherited_handles, inherited_count * sizeof(HANDLE),
                NULL, NULL)) {
            DWORD error = GetLastError();
            __koral_win_record_error(error);
            DeleteProcThreadAttributeList(attribute_list);
            free(attribute_list);
            attribute_list = NULL;
            free(wcmdline);
            free(wprogram);
            free(wmodule);
            free(wwork_dir);
            if (env_block) free(env_block);
            goto fail;
        }
        si_ex.lpAttributeList = attribute_list;
    }

    BOOL ok = CreateProcessW(
        wapp, wcmdline, NULL, NULL, inherited_count > 0,
        (env_block ? CREATE_UNICODE_ENVIRONMENT : 0) |
            (attribute_list ? EXTENDED_STARTUPINFO_PRESENT : 0),
        env_block, wwork_dir,
        (STARTUPINFOW*)&si_ex.StartupInfo, &pi
    );
    // Read the thread's last-error slot before the frees below can spend it.
    DWORD spawn_err = ok ? 0 : GetLastError();
    if (attribute_list != NULL) {
        DeleteProcThreadAttributeList(attribute_list);
        free(attribute_list);
        attribute_list = NULL;
    }

    free(wcmdline);
    free(wprogram);
    free(wmodule);
    free(wwork_dir);
    if (env_block) free(env_block);

    if (!ok) {
        __koral_win_record_error(spawn_err);
        win_spawn_code = (spawn_err == ERROR_FILE_NOT_FOUND || spawn_err == ERROR_PATH_NOT_FOUND)
            ? -2
            : (spawn_err == ERROR_ACCESS_DENIED) ? -3 : -1;
        goto fail;
    }

    // Close child-side handles
    if (stdin_read != INVALID_HANDLE_VALUE) CloseHandle(stdin_read);
    if (stdout_write != INVALID_HANDLE_VALUE) CloseHandle(stdout_write);
    if (stderr_write != INVALID_HANDLE_VALUE) CloseHandle(stderr_write);
    if (stdin_file != INVALID_HANDLE_VALUE) CloseHandle(stdin_file);
    if (stdout_file != INVALID_HANDLE_VALUE) CloseHandle(stdout_file);
    if (stderr_file != INVALID_HANDLE_VALUE) CloseHandle(stderr_file);
    CloseHandle(pi.hThread);

    int parent_stdin_fd = -1;
    int parent_stdout_fd = -1;
    int parent_stderr_fd = -1;
    int conversion_error = 0;
    if (stdin_mode == 1) {
        parent_stdin_fd = _open_osfhandle((intptr_t)stdin_write, 0);
        if (parent_stdin_fd >= 0) stdin_write = INVALID_HANDLE_VALUE;
        else conversion_error = errno == 0 ? EMFILE : errno;
    }
    if (!conversion_error && stdout_mode == 1) {
        parent_stdout_fd =
            _open_osfhandle((intptr_t)stdout_read, _O_RDONLY);
        if (parent_stdout_fd >= 0) stdout_read = INVALID_HANDLE_VALUE;
        else conversion_error = errno == 0 ? EMFILE : errno;
    }
    if (!conversion_error && stderr_mode == 1) {
        parent_stderr_fd =
            _open_osfhandle((intptr_t)stderr_read, _O_RDONLY);
        if (parent_stderr_fd >= 0) stderr_read = INVALID_HANDLE_VALUE;
        else conversion_error = errno == 0 ? EMFILE : errno;
    }
    if (conversion_error) {
        __koral_errno_record_error(conversion_error);
        if (parent_stdin_fd >= 0) _close(parent_stdin_fd);
        if (parent_stdout_fd >= 0) _close(parent_stdout_fd);
        if (parent_stderr_fd >= 0) _close(parent_stderr_fd);
        if (stdin_write != INVALID_HANDLE_VALUE) CloseHandle(stdin_write);
        if (stdout_read != INVALID_HANDLE_VALUE) CloseHandle(stdout_read);
        if (stderr_read != INVALID_HANDLE_VALUE) CloseHandle(stderr_read);
        (void)TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        return -1;
    }

    out->pid = (uint32_t)pi.dwProcessId;
    out->stdin_fd = parent_stdin_fd;
    out->stdout_fd = parent_stdout_fd;
    out->stderr_fd = parent_stderr_fd;

    // Keep child process handles keyed by pid to avoid OpenProcess(pid) races
    // when short-lived children exit before polling observes them.
    if (!koral_process_handle_register(pi.dwProcessId, pi.hProcess)) {
        CloseHandle(pi.hProcess);
    }

    return 0;

fail:
    if (stdin_read != INVALID_HANDLE_VALUE) CloseHandle(stdin_read);
    if (stdin_write != INVALID_HANDLE_VALUE) CloseHandle(stdin_write);
    if (stdout_read != INVALID_HANDLE_VALUE) CloseHandle(stdout_read);
    if (stdout_write != INVALID_HANDLE_VALUE) CloseHandle(stdout_write);
    if (stderr_read != INVALID_HANDLE_VALUE) CloseHandle(stderr_read);
    if (stderr_write != INVALID_HANDLE_VALUE) CloseHandle(stderr_write);
    if (stdin_file != INVALID_HANDLE_VALUE) CloseHandle(stdin_file);
    if (stdout_file != INVALID_HANDLE_VALUE) CloseHandle(stdout_file);
    if (stderr_file != INVALID_HANDLE_VALUE) CloseHandle(stderr_file);
    return win_spawn_code;
}

#else  // POSIX

int32_t __koral_spawn(
    const uint8_t* program,
    const uint8_t** argv, int32_t argc,
    const uint8_t** envp, int32_t envc,
    const uint8_t* cwd,
    int32_t stdin_mode, int32_t stdout_mode, int32_t stderr_mode,
    int32_t stdin_fd_in, int32_t stdout_fd_in, int32_t stderr_fd_in,
    KoralProcess* out
) {
    int stdin_pipe[2] = {-1, -1};
    int stdout_pipe[2] = {-1, -1};
    int stderr_pipe[2] = {-1, -1};
    int stdin_file = -1;
    int stdout_file = -1;
    int stderr_file = -1;
    int null_fd = -1;
    int spawn_err = 0;

    // Create pipes as needed
    if (stdin_mode == 1) {
        if (pipe(stdin_pipe) < 0) {
            spawn_err = errno;
            goto fail;
        }
    }
    if (stdout_mode == 1) {
        if (pipe(stdout_pipe) < 0) goto fail;
    }
    if (stderr_mode == 1) {
        if (pipe(stderr_pipe) < 0) goto fail;
    }
    // Mode 3: dup the caller-provided fd (so C-side close won't affect the original)
    if (stdin_mode == 3) {
        stdin_file = dup(stdin_fd_in);
        if (stdin_file < 0) goto fail;
    }
    if (stdout_mode == 3) {
        stdout_file = dup(stdout_fd_in);
        if (stdout_file < 0) goto fail;
    }
    if (stderr_mode == 3) {
        stderr_file = dup(stderr_fd_in);
        if (stderr_file < 0) goto fail;
    }

    // Open /dev/null if any mode is Null(2)
    if (stdin_mode == 2 || stdout_mode == 2 || stderr_mode == 2) {
        null_fd = open("/dev/null", O_RDWR);
        if (null_fd < 0) goto fail;
    }

    // Build null-terminated argv array
    char** child_argv = (char**)malloc((argc + 1) * sizeof(char*));
    if (!child_argv) {
        spawn_err = ENOMEM;
        errno = spawn_err;
        goto fail;
    }
    for (int i = 0; i < argc; i++) {
        child_argv[i] = (char*)argv[i];
    }
    child_argv[argc] = NULL;

    // Build null-terminated envp array. envc < 0 means "inherit the caller's
    // environment" (envp ignored); envc >= 0 means envp holds the child's
    // COMPLETE environment, and envc == 0 means an explicitly empty one.
    char** child_envp = NULL;
    if (envc >= 0) {
        child_envp = (char**)malloc((envc + 1) * sizeof(char*));
        if (!child_envp) {
            spawn_err = ENOMEM;
            errno = spawn_err;
            free(child_argv);
            goto fail;
        }
        for (int i = 0; i < envc; i++) {
            child_envp[i] = (char*)envp[i];
        }
        child_envp[envc] = NULL;
    }

    // Check if cwd is set
    int use_cwd = (cwd && cwd[0]);

    // Resolve bare program names through the child's PATH up front: this keeps
    // exec semantics identical with and without an explicit environment.
    char* resolved_program =
        __koral_resolve_program((const char*)program, child_envp, use_cwd ? (const char*)cwd : NULL);
    if (!resolved_program) {
        free(child_argv);
        if (child_envp) free(child_envp);
        goto fail;
    }

    // Use fork+exec if cwd is set (posix_spawn_file_actions_addchdir_np
    // is not portable), otherwise use posix_spawn
    pid_t child_pid;

    if (use_cwd) {
        // fork+exec approach for cwd support. A CLOEXEC error pipe carries the
        // failing errno from chdir/exec back to the parent, so failures surface
        // as a spawn error instead of a fake exit code 127.
        int err_pipe[2] = {-1, -1};
        if (pipe(err_pipe) < 0) {
            spawn_err = errno;
            free(child_argv);
            if (child_envp) free(child_envp);
            free(resolved_program);
            goto fail;
        }
        if (fcntl(err_pipe[1], F_SETFD, FD_CLOEXEC) < 0) {
            spawn_err = errno;
            close(err_pipe[0]);
            close(err_pipe[1]);
            free(child_argv);
            if (child_envp) free(child_envp);
            free(resolved_program);
            goto fail;
        }

        child_pid = fork();
        if (child_pid < 0) {
            spawn_err = errno;
            close(err_pipe[0]);
            close(err_pipe[1]);
            free(child_argv);
            if (child_envp) free(child_envp);
            free(resolved_program);
            goto fail;
        }
        if (child_pid == 0) {
            // Child process
            // The runtime starts with SIGPIPE ignored (the Go policy); an
            // ignored disposition is inherited across exec. Restore the
            // default so the child behaves like any other shell command.
            signal(SIGPIPE, SIG_DFL);
            int report_fd = err_pipe[1];
            close(err_pipe[0]);
#define KORAL_SPAWN_CHILD_FAIL(errn) \
    do { int e_ = (errn); (void)!write(report_fd, &e_, sizeof(e_)); _exit(127); } while (0)
            // Keep the report fd clear of the stdio descriptors the code below
            // rewires, in case the parent came in with one of them closed.
            if (report_fd >= 0 && report_fd <= STDERR_FILENO) {
                int high = fcntl(report_fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
                if (high < 0) {
                    KORAL_SPAWN_CHILD_FAIL(errno);
                }
                close(report_fd);
                report_fd = high;
            }
            // No setpgid: the child stays in the parent's process group --
            // the Go/Rust default, and what the posix_spawn path above
            // already does. Kill and memory accounting walk the parent-child
            // tree, so nothing depends on group membership.
            if (chdir((const char*)cwd) < 0) KORAL_SPAWN_CHILD_FAIL(errno);

            // Set up stdin
            if (stdin_mode == 1) {
                if (dup2(stdin_pipe[0], STDIN_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stdin_pipe[0]);
                close(stdin_pipe[1]);
            } else if (stdin_mode == 2) {
                if (dup2(null_fd, STDIN_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
            } else if (stdin_mode == 3) {
                if (dup2(stdin_file, STDIN_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stdin_file);
            }

            // Set up stdout
            if (stdout_mode == 1) {
                if (dup2(stdout_pipe[1], STDOUT_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stdout_pipe[0]);
                close(stdout_pipe[1]);
            } else if (stdout_mode == 2) {
                if (dup2(null_fd, STDOUT_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
            } else if (stdout_mode == 3) {
                if (dup2(stdout_file, STDOUT_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stdout_file);
            }

            // Set up stderr
            if (stderr_mode == 1) {
                if (dup2(stderr_pipe[1], STDERR_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stderr_pipe[0]);
                close(stderr_pipe[1]);
            } else if (stderr_mode == 2) {
                if (dup2(null_fd, STDERR_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
            } else if (stderr_mode == 3) {
                if (dup2(stderr_file, STDERR_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
                close(stderr_file);
            } else if (stderr_mode == 4) {
                // ToStdout: merge with stdout onto the same pipe.
                if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0)
                    KORAL_SPAWN_CHILD_FAIL(errno);
            }

            if (null_fd >= 0) close(null_fd);

            execve(resolved_program, child_argv, child_envp ? child_envp : environ);
            KORAL_SPAWN_CHILD_FAIL(errno);
#undef KORAL_SPAWN_CHILD_FAIL
        }

        // Parent: a child-side failure writes its errno before _exit; a clean
        // exec closes the pipe end (CLOEXEC) and read() returns 0.
        close(err_pipe[1]);
        int child_err = 0;
        ssize_t nread;
        do {
            nread = read(
                err_pipe[0], &child_err, sizeof(child_err));
        } while (nread < 0 && errno == EINTR);
        close(err_pipe[0]);
        if (nread == (ssize_t)sizeof(child_err)) {
            spawn_err = child_err;
            waitpid(child_pid, NULL, 0);
            free(child_argv);
            if (child_envp) free(child_envp);
            free(resolved_program);
            goto fail;
        }
        if (nread != 0) {
            spawn_err = nread < 0 ? errno : EIO;
            (void)kill(child_pid, SIGKILL);
            (void)waitpid(child_pid, NULL, 0);
            free(child_argv);
            if (child_envp) free(child_envp);
            free(resolved_program);
            goto fail;
        }
    } else {
        // posix_spawn approach (more efficient, no fork overhead)
        posix_spawn_file_actions_t actions;
        posix_spawnattr_t attr;
        int actions_ready = 0;
        int attr_ready = 0;
        spawn_err = posix_spawn_file_actions_init(&actions);
        if (spawn_err != 0) goto posix_spawn_fail;
        actions_ready = 1;
        spawn_err = posix_spawnattr_init(&attr);
        if (spawn_err != 0) goto posix_spawn_fail;
        attr_ready = 1;

        // No POSIX_SPAWN_SETPGROUP: the child stays in the parent's process
        // group (Go/Rust default; see the fork path's note).
        //
        // SIGPIPE back to SIG_DFL in the child: the runtime starts with it
        // ignored (the Go policy) and an ignored disposition is inherited
        // across spawn -- the child must behave like any other shell command.
        sigset_t sigdefault;
        sigemptyset(&sigdefault);
        sigaddset(&sigdefault, SIGPIPE);
        spawn_err = posix_spawnattr_setsigdefault(&attr, &sigdefault);
        if (spawn_err != 0) goto posix_spawn_fail;
        spawn_err = posix_spawnattr_setflags(
            &attr, POSIX_SPAWN_SETSIGDEF);
        if (spawn_err != 0) goto posix_spawn_fail;

        // stdin
        if (stdin_mode == 1) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stdin_pipe[0], STDIN_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdin_pipe[0]);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdin_pipe[1]);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stdin_mode == 2) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, null_fd, STDIN_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stdin_mode == 3) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stdin_file, STDIN_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdin_file);
            if (spawn_err != 0) goto posix_spawn_fail;
        }

        // stdout
        if (stdout_mode == 1) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stdout_pipe[1], STDOUT_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdout_pipe[0]);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdout_pipe[1]);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stdout_mode == 2) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, null_fd, STDOUT_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stdout_mode == 3) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stdout_file, STDOUT_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stdout_file);
            if (spawn_err != 0) goto posix_spawn_fail;
        }

        // stderr
        if (stderr_mode == 1) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stderr_pipe[1], STDERR_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stderr_pipe[0]);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stderr_pipe[1]);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stderr_mode == 2) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, null_fd, STDERR_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stderr_mode == 4) {
            // ToStdout: merge with stdout onto the same pipe.
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, STDOUT_FILENO, STDERR_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
        } else if (stderr_mode == 3) {
            spawn_err = posix_spawn_file_actions_adddup2(
                &actions, stderr_file, STDERR_FILENO);
            if (spawn_err != 0) goto posix_spawn_fail;
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, stderr_file);
            if (spawn_err != 0) goto posix_spawn_fail;
        }

        if (null_fd >= 0) {
            spawn_err = posix_spawn_file_actions_addclose(
                &actions, null_fd);
            if (spawn_err != 0) goto posix_spawn_fail;
        }

        // resolved_program always contains a '/', so posix_spawn never
        // re-searches PATH and the resolution above is the single search site.
        spawn_err = posix_spawn(&child_pid, resolved_program, &actions, &attr,
                                child_argv, child_envp ? child_envp : environ);

        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        goto posix_spawn_done;
posix_spawn_fail:
        if (attr_ready) posix_spawnattr_destroy(&attr);
        if (actions_ready) posix_spawn_file_actions_destroy(&actions);
        free(child_argv);
        if (child_envp) free(child_envp);
        free(resolved_program);
        errno = spawn_err;
        goto fail;
posix_spawn_done:
        (void)0;
    }

    free(child_argv);
    if (child_envp) free(child_envp);
    free(resolved_program);

    if (spawn_err != 0) {
        errno = spawn_err;
        goto fail;
    }

    // Close child-side pipe ends in parent
    if (stdin_pipe[0] >= 0) close(stdin_pipe[0]);
    if (stdout_pipe[1] >= 0) close(stdout_pipe[1]);
    if (stderr_pipe[1] >= 0) close(stderr_pipe[1]);
    if (stdin_file >= 0) close(stdin_file);
    if (stdout_file >= 0) close(stdout_file);
    if (stderr_file >= 0) close(stderr_file);
    if (null_fd >= 0) close(null_fd);

    out->pid = (uint32_t)child_pid;
    out->stdin_fd = stdin_pipe[1];   // parent writes to stdin_pipe[1]
    out->stdout_fd = stdout_pipe[0]; // parent reads from stdout_pipe[0]
    out->stderr_fd = stderr_pipe[0]; // parent reads from stderr_pipe[0]

    return 0;

fail:
    int spawn_fail_errno = spawn_err != 0 ? spawn_err : errno;
    if (stdin_pipe[0] >= 0) close(stdin_pipe[0]);
    if (stdin_pipe[1] >= 0) close(stdin_pipe[1]);
    if (stdout_pipe[0] >= 0) close(stdout_pipe[0]);
    if (stdout_pipe[1] >= 0) close(stdout_pipe[1]);
    if (stderr_pipe[0] >= 0) close(stderr_pipe[0]);
    if (stderr_pipe[1] >= 0) close(stderr_pipe[1]);
    if (stdin_file >= 0) close(stdin_file);
    if (stdout_file >= 0) close(stdout_file);
    if (stderr_file >= 0) close(stderr_file);
    if (null_fd >= 0) close(null_fd);
    errno = spawn_fail_errno;
    __koral_errno_record_error(spawn_fail_errno);
    // Spawn error classification (the three `Command.spawn` SpawnError classes):
    // -2 = program not found, -3 = permission denied, -1 = other.
    if (errno == ENOENT) return -2;
    if (errno == EACCES || errno == EPERM) return -3;
    return -1;
}

#endif  // _WIN32 / POSIX __koral_spawn


// --- __koral_read_all_pipes ---
// Reads all data from stdout_fd and stderr_fd concurrently.
// Allocates memory for output buffers (caller must free with free()).
// Returns 0 on success, -1 on error.

// Dynamic buffer helper for __koral_read_all_pipes
typedef struct {
    uint8_t* data;
    uint64_t len;
    uint64_t cap;
} DynBuf;

static void dynbuf_init(DynBuf* b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static int dynbuf_append(DynBuf* b, const uint8_t* src, uint64_t n) {
    if (n == 0) return 0;
    if (b->len + n > b->cap) {
        uint64_t new_cap = b->cap == 0 ? 4096 : b->cap;
        while (new_cap < b->len + n) new_cap *= 2;
        uint8_t* new_data = (uint8_t*)realloc(b->data, (size_t)new_cap);
        if (!new_data) {
#if defined(_WIN32) || defined(_WIN64)
            __koral_win_record_error(ERROR_NOT_ENOUGH_MEMORY);
#else
            __koral_errno_record_error(ENOMEM);
#endif
            return -1;
        }
        b->data = new_data;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, src, (size_t)n);
    b->len += n;
    return 0;
}

// timeout_ms < 0 waits for EOF indefinitely; timeout_ms >= 0 is a grace period
// (return at the deadline with the data already read and *out_timed_out = 1).
// This implements `Command.set_timeout`: grant the pipe read a grace period,
// then close the read end when it expires. out_timed_out may be NULL.
static int32_t __koral_read_all_pipes_impl(int32_t stdout_fd, int32_t stderr_fd,
                              int64_t timeout_ms,
                              uint8_t** out_stdout, uint64_t* out_stdout_len,
                              uint8_t** out_stderr, uint64_t* out_stderr_len,
                              int32_t* out_timed_out);

int32_t __koral_read_all_pipes(int32_t stdout_fd, int32_t stderr_fd,
                              int64_t timeout_ms,
                              uint8_t** out_stdout, uint64_t* out_stdout_len,
                              uint8_t** out_stderr, uint64_t* out_stderr_len,
                              int32_t* out_timed_out) {
    int32_t r = __koral_read_all_pipes_impl(stdout_fd, stderr_fd, timeout_ms,
                                            out_stdout, out_stdout_len,
                                            out_stderr, out_stderr_len,
                                            out_timed_out);
    return r;
}

static int32_t __koral_read_all_pipes_impl(int32_t stdout_fd, int32_t stderr_fd,
                              int64_t timeout_ms,
                              uint8_t** out_stdout, uint64_t* out_stdout_len,
                              uint8_t** out_stderr, uint64_t* out_stderr_len,
                              int32_t* out_timed_out) {
    DynBuf stdout_buf, stderr_buf;
    dynbuf_init(&stdout_buf);
    dynbuf_init(&stderr_buf);

    *out_stdout = NULL;
    *out_stdout_len = 0;
    *out_stderr = NULL;
    *out_stderr_len = 0;
    if (out_timed_out != NULL) *out_timed_out = 0;

    uint8_t tmp[4096];

    // If both fds are invalid, nothing to do
    if (stdout_fd < 0 && stderr_fd < 0) return 0;

    int fds[2] = { stdout_fd, stderr_fd };
    DynBuf* buffers[2] = { &stdout_buf, &stderr_buf };
    int open_count = 0;
    for (int i = 0; i < 2; i++) {
        if (fds[i] >= 0) open_count++;
    }
    uint64_t start_ms = __koral_now_ms();
    int tried_once = 0;
    while (open_count > 0) {
        uint64_t now_ms = __koral_now_ms();
        int64_t remaining = -1;
        if (timeout_ms >= 0) {
            uint64_t elapsed = now_ms - start_ms;
            if (tried_once && elapsed >= (uint64_t)timeout_ms) {
                if (out_timed_out != NULL) *out_timed_out = 1;
                break;
            }
            remaining = (int64_t)timeout_ms - (int64_t)elapsed;
            if (remaining < 0) remaining = 0;
        }
        // Short per-source waits keep fairness between stdout and stderr.
        // Each wait parks on the group's poller; this never issues a blocking
        // ReadFile/read/poll on the carrier.
        int64_t slice = remaining < 0 ? 8 : (remaining < 8 ? remaining : 8);
        for (int i = 0; i < 2; i++) {
            if (fds[i] < 0) continue;
            int64_t n = __koral_io_pipe_read_timed(
                fds[i], tmp, sizeof(tmp), slice);
            if (n == -2) {
                continue;
            }
            if (n < 0) {
                goto fail;
            }
            if (n == 0) {
                fds[i] = -1;
                open_count--;
                continue;
            }
            if (dynbuf_append(buffers[i], tmp, (uint64_t)n) < 0) {
                goto fail;
            }
        }
        tried_once = 1;
    }

done:
    *out_stdout = stdout_buf.data;
    *out_stdout_len = stdout_buf.len;
    *out_stderr = stderr_buf.data;
    *out_stderr_len = stderr_buf.len;
    return 0;

fail:
    if (stdout_buf.data) free(stdout_buf.data);
    if (stderr_buf.data) free(stderr_buf.data);
    return -1;
}

