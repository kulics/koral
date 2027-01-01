#include "internal.h"

// ============================================================================
// Thread management (std.task)
// ============================================================================

#if defined(_WIN32) || defined(_WIN64)
#include <process.h>
#include <malloc.h>
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <limits.h>
#include <signal.h>
#endif

// ============================================================================
// Unified thread stack policy + stack-overflow reporting
// ============================================================================
// One default and one floor on every platform (koral_runtime.h): a request of
// 0 selects KORAL_DEFAULT_STACK_SIZE; anything below KORAL_MIN_STACK_SIZE (or
// PTHREAD_STACK_MIN, whichever is higher) clamps up. Never a silent fall back
// to whatever the platform happens to default to -- that spread (512KB macOS
// pthreads, 8MB Linux, 1MB Windows) and that silence are what made
// Task.set_stack_size a per-platform lie.

static uint64_t __koral_resolve_stack_size(uint64_t requested) {
#if defined(_WIN32) || defined(_WIN64)
    const uint64_t floor = KORAL_MIN_STACK_SIZE;
#else
    const uint64_t floor = ((uint64_t)PTHREAD_STACK_MIN > KORAL_MIN_STACK_SIZE)
                               ? (uint64_t)PTHREAD_STACK_MIN
                               : KORAL_MIN_STACK_SIZE;
#endif
    if (requested == 0) {
        return KORAL_DEFAULT_STACK_SIZE;
    }
    return (requested < floor) ? floor : requested;
}

// The unified overflow report: the same shape a panic prints, identically on
// Windows/macOS/Linux. One write(2)/WriteFile and nothing else -- it must run
// on an alternate stack (POSIX) or on Windows' post-overflow page, so no
// stdio, no allocation. The line is assembled by hand into a stack buffer:
//
//     Panic: stack overflow (thread: NAME)
//
// NAME is the thread's Task name (set through __koral_thread_set_name, which
// the std-side spawn wrapper calls before the user closure runs), `main` for
// the thread running the program's main body, and `unnamed` for a thread that
// never set one.

// The name rides the virtual thread's context (body-local); the overflow
// report reads it with no allocation and no locking. __koral_thread_set_name
// is defined after the scheduler (it binds the calling thread's context).

// Virtual-thread contexts register their own stack bounds (see the
// virtual-thread context section further down): once the stack has switched,
// the pthread query answers for the CARRIER thread's stack, not the running
// one, so the overflow classifier consults the current context first.
static _Thread_local __koral_VtCtx* g_vt_current = NULL;
static void __koral_vt_unpark(__koral_VtCtx* vt);
static uint32_t g_active_cancellation_waiters = 0;

typedef struct KoralCancelState {
    int32_t refs;
    uint32_t reason;
    uint64_t deadline_ms;
    struct __koral_Lock lock;
    struct KoralCancelState* parent;
    struct KoralCancelState* children;
    struct KoralCancelState* siblings;
    __koral_Waiter* waiter;
} KoralCancelState;

typedef struct KoralCancelBinding {
    KoralCancelState* previous;
    KoralCancelState* state;
    struct KoralCancelBinding* next;
} KoralCancelBinding;

static void __koral_cancel_request_inner(KoralCancelState* state,
                                         uint32_t reason);
static void __koral_waiter_schedule_cancellation(
    __koral_Waiter* waiter, uint64_t deadline);

static KoralCancelState* __koral_cancel_deadline_source_inner(
    KoralCancelState* state, uint64_t* deadline_out) {
    uint64_t earliest = 0;
    KoralCancelState* source = NULL;
    for (KoralCancelState* at = state; at != NULL; at = at->parent) {
        uint64_t deadline =
            __atomic_load_n(&at->deadline_ms, __ATOMIC_ACQUIRE);
        if (deadline != 0 && (earliest == 0 || deadline <= earliest)) {
            earliest = deadline;
            source = at;
        }
    }
    if (deadline_out != NULL) {
        *deadline_out = earliest;
    }
    return source;
}

static uint64_t __koral_cancel_deadline_inner(KoralCancelState* state) {
    uint64_t deadline = 0;
    (void)__koral_cancel_deadline_source_inner(state, &deadline);
    return deadline != 0 ? deadline : UINT64_MAX;
}

static uint32_t __koral_cancel_reason_inner(KoralCancelState* state) {
    if (state == NULL) {
        return 0;
    }
    for (KoralCancelState* at = state; at != NULL; at = at->parent) {
        uint32_t reason =
            __atomic_load_n(&at->reason, __ATOMIC_ACQUIRE);
        if (reason != 0) {
            return reason;
        }
    }
    uint64_t deadline = 0;
    KoralCancelState* source =
        __koral_cancel_deadline_source_inner(state, &deadline);
    if (source != NULL && __koral_now_ms() >= deadline) {
        __koral_cancel_request_inner(source, 2);
    }
    return __atomic_load_n(&state->reason, __ATOMIC_ACQUIRE);
}

static void __koral_cancel_request_inner(KoralCancelState* state,
                                         uint32_t reason) {
    if (state == NULL) {
        return;
    }
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&state->reason, &expected, reason, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        reason = expected;
    }
    __koral_lock_acquire(&state->lock);
    __koral_Waiter* waiter = state->waiter;
    if (waiter != NULL) {
        __atomic_fetch_add(&waiter->refs, 1, __ATOMIC_RELAXED);
    }
    for (KoralCancelState* child = state->children; child != NULL;
         child = child->siblings) {
        __koral_cancel_request_inner(child, reason);
    }
    __koral_lock_release(&state->lock);
    if (waiter != NULL) {
        if (__koral_waiter_claim_locked(waiter, 4)) {
            __koral_vt_unpark(waiter->vt);
        }
        __koral_waiter_unref(waiter);
    }
}

uint8_t* __koral_cancel_create_child(uint8_t* raw_parent) {
    KoralCancelState* parent = (KoralCancelState*)raw_parent;
    KoralCancelState* state =
        (KoralCancelState*)calloc(1, sizeof(KoralCancelState));
    if (state == NULL) {
        __koral_panic_print("oom", NULL);
    }
    state->refs = 1;
    __koral_lock_init(&state->lock);
    if (parent != NULL) {
        __atomic_fetch_add(&parent->refs, 1, __ATOMIC_ACQ_REL);
        state->parent = parent;
        __koral_lock_acquire(&parent->lock);
        uint32_t reason = __atomic_load_n(&parent->reason, __ATOMIC_ACQUIRE);
        if (reason != 0) {
            __atomic_store_n(&state->reason, reason, __ATOMIC_RELEASE);
        }
        state->siblings = parent->children;
        parent->children = state;
        __koral_lock_release(&parent->lock);
    }
    return (uint8_t*)state;
}

uint8_t* __koral_cancel_create(void) {
    uint8_t* parent = NULL;
    if (g_vt_current != NULL) {
        parent = (uint8_t*)g_vt_current->cancellation;
    }
    return __koral_cancel_create_child(parent);
}

void __koral_cancel_retain(uint8_t* raw) {
    KoralCancelState* state = (KoralCancelState*)raw;
    if (state != NULL) {
        __atomic_fetch_add(&state->refs, 1, __ATOMIC_ACQ_REL);
    }
}

void __koral_cancel_release(uint8_t* raw) {
    KoralCancelState* state = (KoralCancelState*)raw;
    if (state == NULL) {
        return;
    }
    KoralCancelState* parent = state->parent;
    if (parent == NULL) {
        int32_t before =
            __atomic_fetch_sub(&state->refs, 1, __ATOMIC_ACQ_REL);
        if (before == 1) {
            free(state);
        }
        return;
    }
    __koral_lock_acquire(&parent->lock);
    int32_t before =
        __atomic_fetch_sub(&state->refs, 1, __ATOMIC_ACQ_REL);
    if (before == 1) {
        KoralCancelState** slot = &parent->children;
        while (*slot != NULL && *slot != state) {
            slot = &(*slot)->siblings;
        }
        if (*slot == state) {
            *slot = state->siblings;
        }
        __koral_lock_release(&parent->lock);
        __koral_cancel_release((uint8_t*)parent);
        free(state);
        return;
    }
    __koral_lock_release(&parent->lock);
}

void __koral_cancel_bind(uint8_t* raw) {
    KoralCancelState* state = (KoralCancelState*)raw;
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    if (state == NULL) {
        return;
    }
    KoralCancelState* previous = (KoralCancelState*)self->cancellation;
    KoralCancelBinding* binding =
        (KoralCancelBinding*)malloc(sizeof(KoralCancelBinding));
    if (binding == NULL) {
        __koral_panic_print("oom", NULL);
    }
    binding->previous = previous;
    binding->state = state;
    binding->next = (KoralCancelBinding*)self->cancellation_binding_top;
    self->cancellation_binding_top = binding;
    __koral_cancel_retain((uint8_t*)state);
    self->cancellation = state;
}

void __koral_cancel_unbind(void) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    KoralCancelBinding* binding =
        (KoralCancelBinding*)self->cancellation_binding_top;
    if (binding == NULL) {
        return;
    }
    KoralCancelState* state = binding->state;
    KoralCancelState* previous = binding->previous;
    self->cancellation_binding_top = binding->next;
    free(binding);
    __atomic_store_n(&state->deadline_ms, 0, __ATOMIC_RELEASE);
    self->cancellation = previous;
    __koral_cancel_release((uint8_t*)state);
}

void __koral_cancel_request(uint8_t* raw, int32_t reason) {
    if (raw == NULL || reason <= 0) {
        return;
    }
    __koral_cancel_request_inner((KoralCancelState*)raw, (uint32_t)reason);
}

static void __koral_cancel_schedule_waiters(
    KoralCancelState* state, uint64_t deadline) {
    __koral_lock_acquire(&state->lock);
    __koral_Waiter* waiter = state->waiter;
    if (waiter != NULL) {
        __atomic_fetch_add(&waiter->refs, 1, __ATOMIC_RELAXED);
    }
    for (KoralCancelState* child = state->children; child != NULL;
         child = child->siblings) {
        __koral_cancel_schedule_waiters(child, deadline);
    }
    __koral_lock_release(&state->lock);
    if (waiter != NULL) {
        __koral_waiter_schedule_cancellation(waiter, deadline);
        __koral_waiter_unref(waiter);
    }
}

void __koral_cancel_after(uint8_t* raw, int64_t secs, int64_t nanos) {
    KoralCancelState* state = (KoralCancelState*)raw;
    if (state == NULL || secs < 0 || nanos < 0) {
        return;
    }
    uint64_t now = __koral_now_ms();
    uint64_t timeout_ms = UINT64_MAX;
    if ((uint64_t)secs <= UINT64_MAX / 1000u) {
        uint64_t seconds_ms = (uint64_t)secs * 1000u;
        uint64_t nanos_ms = (uint64_t)nanos / 1000000u;
        if (seconds_ms <= UINT64_MAX - nanos_ms) {
            timeout_ms = seconds_ms + nanos_ms;
        }
        if (timeout_ms != UINT64_MAX && nanos % 1000000 != 0) {
            timeout_ms += 1;
        }
    }
    uint64_t deadline =
        timeout_ms > UINT64_MAX - now ? UINT64_MAX : now + timeout_ms;
    if (deadline == 0) {
        deadline = 1;
    }
    uint64_t current =
        __atomic_load_n(&state->deadline_ms, __ATOMIC_ACQUIRE);
    while (current == 0 || deadline < current) {
        if (__atomic_compare_exchange_n(
                &state->deadline_ms, &current, deadline, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            break;
        }
    }
    if (__atomic_load_n(&state->reason, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    if (timeout_ms == 0) {
        __koral_cancel_request_inner(state, 2);
        return;
    }
    deadline = __atomic_load_n(&state->deadline_ms, __ATOMIC_ACQUIRE);
    __koral_cancel_schedule_waiters(state, deadline);
}

int64_t __koral_cancel_remaining_ms(uint8_t* raw) {
    KoralCancelState* state = (KoralCancelState*)raw;
    if (state == NULL) {
        return -1;
    }
    uint64_t deadline = __koral_cancel_deadline_inner(state);
    if (deadline == UINT64_MAX) {
        return -1;
    }
    uint64_t now = __koral_now_ms();
    if (now >= deadline) {
        return 0;
    }
    uint64_t remaining = deadline - now;
    return remaining > (uint64_t)INT64_MAX
               ? INT64_MAX
               : (int64_t)remaining;
}

int32_t __koral_cancel_current_requested(void) {
    return g_vt_current != NULL &&
           __koral_cancel_reason_inner(
               (KoralCancelState*)g_vt_current->cancellation) != 0;
}

int32_t __koral_cancel_current_reason(void) {
    if (g_vt_current == NULL) {
        return 0;
    }
    return (int32_t)__koral_cancel_reason_inner(
        (KoralCancelState*)g_vt_current->cancellation);
}

int32_t __koral_cancel_requested(uint8_t* raw) {
    return __koral_cancel_reason_inner((KoralCancelState*)raw) != 0;
}

int32_t __koral_cancel_reason(uint8_t* raw) {
    return (int32_t)__koral_cancel_reason_inner((KoralCancelState*)raw);
}

__koral_VtCtx* __koral_vt_current(void) {
    return g_vt_current;
}

static void __koral_report_stack_overflow(void) {
    // Prefix + up-to-63-byte name + ")\n" -- assembled here, written once.
    char buf[100];
    static const char prefix[] = "Panic: stack overflow (thread: ";
    size_t n = sizeof(prefix) - 1;
    memcpy(buf, prefix, n);
    const char* name = "";
    if (g_vt_current != NULL) {
        name = g_vt_current->name;
    }
    if (name[0] == '\0') {
        name = "unnamed";
    }
    while (*name != '\0' && n < sizeof(buf) - 3) {
        buf[n++] = *name++;
    }
    buf[n++] = ')';
    buf[n++] = '\n';
#if defined(_WIN32) || defined(_WIN64)
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    if (err != NULL && err != INVALID_HANDLE_VALUE) {
        WriteFile(err, buf, (DWORD)n, &written, NULL);
    }
#else
    (void)!write(STDERR_FILENO, buf, n);
#endif
}

#if defined(_WIN32) || defined(_WIN64)

static LPTOP_LEVEL_EXCEPTION_FILTER g_old_exception_filter = NULL;

static int __koral_exception_is_stack_overflow(uint32_t code,
                                               EXCEPTION_POINTERS* info) {
    if (code == EXCEPTION_STACK_OVERFLOW) {
        return 1;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION || info == NULL ||
        info->ExceptionRecord == NULL ||
        info->ExceptionRecord->NumberParameters < 2 ||
        g_vt_current == NULL || g_vt_current->map_base == NULL ||
        g_vt_current->stack_low == NULL) {
        return 0;
    }
    uintptr_t fault =
        (uintptr_t)info->ExceptionRecord->ExceptionInformation[1];
    return fault >= (uintptr_t)g_vt_current->map_base &&
           fault < (uintptr_t)g_vt_current->stack_low;
}

static LONG WINAPI __koral_stack_overflow_filter(EXCEPTION_POINTERS* info) {
    uint32_t code = (info != NULL && info->ExceptionRecord != NULL)
                        ? (uint32_t)info->ExceptionRecord->ExceptionCode
                        : 0;
    if (__koral_exception_is_stack_overflow(code, info)) {
        __koral_report_stack_overflow();
        if (code == EXCEPTION_STACK_OVERFLOW) {
            // Growable stacks reserve a guard page for unwinding.
            (void)_resetstkoflw();
        }
        __koral_abort_quiet();
    }
    if (g_old_exception_filter != NULL) {
        return g_old_exception_filter(info);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void __koral_stack_guard_install(void) {
    static _Atomic int installed = 0;
    if (atomic_exchange(&installed, 1) != 0) {
        return;
    }
    g_old_exception_filter =
        SetUnhandledExceptionFilter(__koral_stack_overflow_filter);
}

#else

// The handler cannot run on the overflowed stack, so every thread that can
// recurse registers a small alternate stack first.
#define KORAL_ALT_STACK_BYTES (64 * 1024)

static _Thread_local void* g_altstack_mem = NULL;
static struct sigaction g_old_segv_action;
#if defined(__APPLE__)
static struct sigaction g_old_bus_action;
#endif

static void __koral_install_thread_altstack(void) {
    if (g_altstack_mem != NULL) {
        return;
    }
    void* mem = malloc(KORAL_ALT_STACK_BYTES);
    if (mem == NULL) {
        return;
    }
    stack_t ss;
    ss.ss_sp = mem;
    ss.ss_size = KORAL_ALT_STACK_BYTES;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        free(mem);
        return;
    }
    g_altstack_mem = mem;
}

static void __koral_release_thread_altstack(void) {
    if (g_altstack_mem == NULL) {
        return;
    }
    stack_t ss;
    ss.ss_sp = NULL;
    ss.ss_size = 0;
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    free(g_altstack_mem);
    g_altstack_mem = NULL;
}

// Overflow = the fault landed in the guard window just below the thread's own
// stack (the pointer walked off the mapping). Anything else is a real fault
// and must keep its old fate -- sanitizers, crash reporters, core dumps.
static int __koral_fault_is_stack_overflow(void* addr) {
    if (addr == NULL) {
        return 0;
    }
    uintptr_t low = 0;
    if (g_vt_current != NULL && g_vt_current->stack_low != NULL) {
        low = (uintptr_t)g_vt_current->stack_low;
    }
#if defined(__APPLE__)
    if (low == 0) {
        void* top = pthread_get_stackaddr_np(pthread_self());
        size_t size = pthread_get_stacksize_np(pthread_self());
        if (top != NULL) {
            low = (uintptr_t)top - (uintptr_t)size;
        }
    }
#else
    if (low == 0) {
        pthread_attr_t attr;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            void* base = NULL;
            size_t size = 0;
            if (pthread_attr_getstack(&attr, &base, &size) == 0 && base != NULL) {
                low = (uintptr_t)base;
            }
            pthread_attr_destroy(&attr);
        }
    }
#endif
    if (low == 0) {
        return 0;  // bounds unknown: never misreport a real fault
    }
    uintptr_t a = (uintptr_t)addr;
    // 1MB below the edge covers a bottom-probed frame larger than any Koral
    // frame; 64KB above it covers a touch landing in the last mapped page.
    return a >= low - 1024 * 1024 && a <= low + 64 * 1024;
}

static void __koral_stack_overflow_handler(int sig, siginfo_t* info, void* ctx) {
    (void)sig;
    (void)ctx;
    if (info != NULL && __koral_fault_is_stack_overflow(info->si_addr)) {
        __koral_report_stack_overflow();
        __koral_abort_quiet();
    }
    // Not a stack overflow: reinstall the previous handler and re-raise so
    // whatever was installed before us (sanitizer runtimes, crash reporters)
    // still gets its fault.
    struct sigaction* prev = &g_old_segv_action;
#if defined(__APPLE__)
    if (sig == SIGBUS) {
        prev = &g_old_bus_action;
    }
#endif
    sigaction(sig, prev, NULL);
    raise(sig);
}

static void __koral_stack_guard_install(void) {
    static _Atomic int installed = 0;
    if (atomic_exchange(&installed, 1) != 0) {
        return;
    }
    __koral_install_thread_altstack();
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = __koral_stack_overflow_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_ONSTACK | SA_SIGINFO;
    sigaction(SIGSEGV, &sa, &g_old_segv_action);
#if defined(__APPLE__)
    // macOS reports a guard-page hit as often SIGBUS as SIGSEGV.
    sigaction(SIGBUS, &sa, &g_old_bus_action);
#endif
}

#endif

#if defined(__GNUC__) || defined(__clang__)
// Load-time install: single-threaded programs are covered without ever
// spawning. __koral_spawn_parallel also installs lazily (belt and braces for
// toolchains without constructor support).
__attribute__((constructor)) static void __koral_stack_guard_ctor(void) {
    __koral_stack_guard_install();
}
#endif

// Invoke a Koral closure: if env is NULL, call as void(*)(void); otherwise call as void(*)(void*).
static void __koral_closure_invoke(struct __koral_Closure* c) {
    if (c->env == NULL) {
        ((void(*)(void))(c->fn))();
    } else {
        ((void(*)(void*))(c->fn))(c->env);
    }
}

// --- Thread trampoline context ---

// --- Unified thread handle (P1b) ---
// One handle shape for both execution entities (OS threads and pooled virtual
// threads). OS resources are reaped at spawn time (pthread_detach /
// CloseHandle right after creation), so join/try_wait/detach are pure
// completion-state operations -- they PARK instead of blocking a worker.
typedef struct KoralThreadHandle {
    uint32_t kind;        // 0 = OS thread, 1 = pooled vthread
    uint64_t tid;         // entity id (== the carrying vthread's id)
    uint64_t os_tid;      // raw OS tid (self-join check)
    void* vt;             // pooled: the runtime-owned __koral_VtCtx
    uint32_t finished;    // published at entity exit (atomic)
    int32_t refs;         // entity + Thread value; free at zero
    void* waiters;        // join/try_wait waiters (__koral_Waiter chain)
    struct __koral_Lock wq_lock;  // leaf micro-lock for the waiter list
} KoralThreadHandle;

typedef struct {
    struct __koral_Closure closure;
    KoralThreadHandle* handle;
    uint64_t id;  // pre-assigned entity id, bound at entry
} KoralThreadArgs;

// Defined after the scheduler (park-based wake of joiners).
void __koral_thread_publish_finished(KoralThreadHandle* h);

// Shared entity-id counter: Thread.id() == current_thread_id() on that entity.
static volatile uint64_t g_entity_id_next = 0;
static uint64_t __koral_next_entity_id(void) {
    return __atomic_fetch_add(&g_entity_id_next, 1, __ATOMIC_RELAXED) + 1;
}

#if defined(_WIN32) || defined(_WIN64)

// (Task.parallel's spawn lives with the scheduler internals further down --
// it needs the group machinery. Only the platform trampoline differs here.)


// Bounded wait for thread exit without joining: 1 = finished within the
// budget (a later join collects immediately), 0 = still running. The handle
// stays open either way (join/detach/Drop own it).

// IPv6 zone mapping: numeric zones ARE the interface index; name resolution
// is POSIX-only (Windows names would need iphlpapi, which the generated link
// line does not pull), so unresolvable names give 0 and the caller reports
// the scope failure rather than silently dropping it.
uint32_t __koral_if_nametoindex(const uint8_t* name) {
    const char* p = (const char*)name;
    uint32_t v = 0;
    if (!*p) return 0;
    while (*p) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10 + (uint32_t)(*p - '0');
        p++;
    }
    return v;
}

int32_t __koral_if_indextoname(uint32_t index, uint8_t* buf, uint64_t size) {
    (void)index;
    (void)buf;
    (void)size;
    return 0;
}



void __koral_thread_yield(void) {
    __koral_vt_yield_now();
}

uint32_t __koral_hardware_concurrency(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (uint32_t)si.dwNumberOfProcessors;
}

#else

// --- POSIX thread completion cell ---
// The handle wraps the pthread_t with a completion flag (mutex + cond) so
// `try_wait` can ask "finished yet?" with a bounded wait -- pthread has no
// timed join. Two refs own the cell: the thread (releases at exit) and the
// Thread value (releases at join success / detach). Free at zero.

// (Task.parallel's spawn and its trampoline live with the scheduler
// internals further down -- they need the group machinery.)

// macOS thread creation fails outright when the requested stack size is not a
// page multiple, so the resolved size rounds UP to the system page size --
// after clamping, so the floor stays >= 64KB. Windows needs no rounding here:
// _beginthreadex rounds to the 64KB allocation granularity on its own.
static uint64_t __koral_round_stack_to_page(uint64_t size) {
    long page_size = sysconf(_SC_PAGESIZE);
    uint64_t page = (page_size > 0) ? (uint64_t)page_size : 4096u;
    uint64_t rem = size % page;
    if (rem != 0) {
        size += page - rem;
    }
    return size;
}

// IPv6 zone mapping: names resolve through the interface table; a name that
// does not resolve gives 0 and the caller reports the scope failure.
uint32_t __koral_if_nametoindex(const uint8_t* name) {
    return (uint32_t)if_nametoindex((const char*)name);
}

int32_t __koral_if_indextoname(uint32_t index, uint8_t* buf, uint64_t size) {
    if (size < IF_NAMESIZE) {
        return 0;
    }
    return if_indextoname((unsigned int)index, (char*)buf) != NULL ? 1 : 0;
}

// Bounded wait for thread exit without joining: 1 = finished within the
// budget (a later join collects immediately), 0 = still running. The cell
// stays valid either way (join/detach/Drop own the second ref).


void __koral_thread_yield(void) {
    __koral_vt_yield_now();
}

uint32_t __koral_hardware_concurrency(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1;
}

#endif

// ============================================================================
// Virtual-thread execution contexts (virtual-thread-design.md P0 core)
// ============================================================================
// One virtual thread = one full policy-sized stack + a saved register context;
// the switch is the whole platform surface -- per-arch assembly everywhere:
//   - POSIX (Linux + macOS): x86_64 SysV / arm64 AAPCS64.
//   - Windows x64: the Microsoft ABI's nonvolatile set + manual TEB
//     maintenance (Go-style). The Fiber API originally lived here; it lost a
//     long-hold mutex race against the CRT on Windows (see virtual-thread-
//     implementation.md), so the switch is raw asm and the three TEB stack
//     fields (StackBase / StackLimit / DeallocationStack) ride the context:
//     the kernel's stack growth reads them, so a hand-rolled stack grows
//     page-by-page and bottoms out in EXCEPTION_STACK_OVERFLOW exactly like
//     a thread stack (probed: .verify-work/tebprobe.c).
// The register sets saved are exactly each ABI's callee-saved set, so the
// swap reads as a plain call boundary. Known constraints, deliberate:
//   - x86_64: MXCSR control bits are callee-saved (stmxcsr/ldmxcsr). On
//     Windows the x87 control word and xmm6-xmm15 are nonvolatile too, so
//     they ride the frame (fnstcw/fldcw, movups) -- the same state
//     FIBER_FLAG_FLOAT_SWITCH used to save for us.
//   - shadow stacks (CET -fcf-protection=full) are incompatible with the
//     ret-based switch, exactly as they are with Go's; Koral builds don't
//     enable them.
//   - arm64e pointer authentication is safe here: each context restores SP to
//     the identical slot before its epilogue authenticates LR.

void __koral_ctx_swap(void** save_sp, void* to_sp);

#if defined(__APPLE__)
#define KORAL_ASM_SYM(name) "_" #name
#else
#define KORAL_ASM_SYM(name) #name
#endif

#if defined(__x86_64__)
#if defined(_WIN32) || defined(_WIN64)
__asm__(
    ".text\n"
    ".globl " KORAL_ASM_SYM(__koral_ctx_swap) "\n"
    KORAL_ASM_SYM(__koral_ctx_swap) ":\n"
    // Microsoft x64 ABI. Saved frame layout (low -> high), 232 bytes under
    // the entry rsp: xmm6-xmm15, mxcsr, x87 control word, rdi, rsi, rbx,
    // rbp, r12-r15; the return address the call pushed sits at 232(%rsp)
    // and is NOT part of the 232. movups: the fresh-frame base is 8 mod 16
    // (so the ret slot lands 0 mod 16 and the entry trampoline sees a
    // plain-call rsp), so the xmm stores cannot assume alignment.
    "    subq $232, %rsp\n"
    "    movups %xmm6, 0(%rsp)\n"
    "    movups %xmm7, 16(%rsp)\n"
    "    movups %xmm8, 32(%rsp)\n"
    "    movups %xmm9, 48(%rsp)\n"
    "    movups %xmm10, 64(%rsp)\n"
    "    movups %xmm11, 80(%rsp)\n"
    "    movups %xmm12, 96(%rsp)\n"
    "    movups %xmm13, 112(%rsp)\n"
    "    movups %xmm14, 128(%rsp)\n"
    "    movups %xmm15, 144(%rsp)\n"
    "    stmxcsr 160(%rsp)\n"
    "    fnstcw 164(%rsp)\n"
    "    movq %rdi, 168(%rsp)\n"
    "    movq %rsi, 176(%rsp)\n"
    "    movq %rbx, 184(%rsp)\n"
    "    movq %rbp, 192(%rsp)\n"
    "    movq %r12, 200(%rsp)\n"
    "    movq %r13, 208(%rsp)\n"
    "    movq %r14, 216(%rsp)\n"
    "    movq %r15, 224(%rsp)\n"
    "    movq %rsp, (%rcx)\n"
    "    movq %rdx, %rsp\n"
    "    movups 0(%rsp), %xmm6\n"
    "    movups 16(%rsp), %xmm7\n"
    "    movups 32(%rsp), %xmm8\n"
    "    movups 48(%rsp), %xmm9\n"
    "    movups 64(%rsp), %xmm10\n"
    "    movups 80(%rsp), %xmm11\n"
    "    movups 96(%rsp), %xmm12\n"
    "    movups 112(%rsp), %xmm13\n"
    "    movups 128(%rsp), %xmm14\n"
    "    movups 144(%rsp), %xmm15\n"
    "    ldmxcsr 160(%rsp)\n"
    "    fldcw 164(%rsp)\n"
    "    movq 168(%rsp), %rdi\n"
    "    movq 176(%rsp), %rsi\n"
    "    movq 184(%rsp), %rbx\n"
    "    movq 192(%rsp), %rbp\n"
    "    movq 200(%rsp), %r12\n"
    "    movq 208(%rsp), %r13\n"
    "    movq 216(%rsp), %r14\n"
    "    movq 224(%rsp), %r15\n"
    "    addq $232, %rsp\n"
    "    retq\n"
);
#else
__asm__(
    ".text\n"
    ".globl " KORAL_ASM_SYM(__koral_ctx_swap) "\n"
#if !defined(__APPLE__)
    ".type " KORAL_ASM_SYM(__koral_ctx_swap) ",@function\n"
#endif
    KORAL_ASM_SYM(__koral_ctx_swap) ":\n"
    // Saved frame layout (low -> high): mxcsr, r15, r14, r13, r12, rbx, rbp, ret.
    "    pushq %rbp\n"
    "    pushq %rbx\n"
    "    pushq %r12\n"
    "    pushq %r13\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    subq $8, %rsp\n"
    "    stmxcsr (%rsp)\n"
    "    movq %rsp, (%rdi)\n"
    "    movq %rsi, %rsp\n"
    "    ldmxcsr (%rsp)\n"
    "    addq $8, %rsp\n"
    "    popq %r15\n"
    "    popq %r14\n"
    "    popq %r13\n"
    "    popq %r12\n"
    "    popq %rbx\n"
    "    popq %rbp\n"
    "    retq\n"
#if !defined(__APPLE__)
    ".size " KORAL_ASM_SYM(__koral_ctx_swap) ", .-" KORAL_ASM_SYM(__koral_ctx_swap) "\n"
#endif
);
#endif  // x86_64 ABI flavor (Win64 / SysV)
#elif defined(__aarch64__)
#if defined(_WIN32) || defined(_WIN64)
#error "virtual-thread contexts: Windows arm64 is future work (AAPCS64-Windows asm + TEB via x18)"
#else
__asm__(
    ".text\n"
    ".globl " KORAL_ASM_SYM(__koral_ctx_swap) "\n"
#if !defined(__APPLE__)
    ".type " KORAL_ASM_SYM(__koral_ctx_swap) ",%function\n"
#endif
    KORAL_ASM_SYM(__koral_ctx_swap) ":\n"
    // Saved frame layout (low -> high): x19-x28, d8-d15 (low 64 bits are
    // callee-saved under AAPCS64), x29 (fp), x30 (lr). 160 bytes.
    "    stp x19, x20, [sp, #-160]!\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    stp x25, x26, [sp, #48]\n"
    "    stp x27, x28, [sp, #64]\n"
    "    stp d8,  d9,  [sp, #80]\n"
    "    stp d10, d11, [sp, #96]\n"
    "    stp d12, d13, [sp, #112]\n"
    "    stp d14, d15, [sp, #128]\n"
    "    stp x29, x30, [sp, #144]\n"
    "    mov x2, sp\n"
    "    str x2, [x0]\n"
    "    mov sp, x1\n"
    "    ldp x19, x20, [sp, #0]\n"
    "    ldp x21, x22, [sp, #16]\n"
    "    ldp x23, x24, [sp, #32]\n"
    "    ldp x25, x26, [sp, #48]\n"
    "    ldp x27, x28, [sp, #64]\n"
    "    ldp d8,  d9,  [sp, #80]\n"
    "    ldp d10, d11, [sp, #96]\n"
    "    ldp d12, d13, [sp, #112]\n"
    "    ldp d14, d15, [sp, #128]\n"
    "    ldp x29, x30, [sp, #144]\n"
    "    add sp, sp, #160\n"
    "    ret\n"
#if !defined(__APPLE__)
    ".size " KORAL_ASM_SYM(__koral_ctx_swap) ", .-" KORAL_ASM_SYM(__koral_ctx_swap) "\n"
#endif
);
#endif  // aarch64 flavor (POSIX)
#else
#error "virtual-thread contexts: unsupported architecture (need x86_64 or aarch64)"
#endif

#if defined(_WIN32) || defined(_WIN64)
// Go-style manual TEB maintenance: the kernel's stack growth reads these
// fields to grow a stack page-by-page and raise EXCEPTION_STACK_OVERFLOW at
// the bottom, so every switch hands the target's bounds to the TEB and parks
// the outgoing context's live StackLimit (the kernel slides it as the stack
// grows, so it is part of the saved context state, not a fixed bound).
static uint64_t __koral_teb_read(uint64_t off) {
    uint64_t v;
    __asm__ volatile("movq %%gs:(%1), %0" : "=r"(v) : "r"(off) : "memory");
    return v;
}
static void __koral_teb_write(uint64_t off, uint64_t val) {
    __asm__ volatile("movq %0, %%gs:(%1)" :: "r"(val), "r"(off) : "memory");
}
#else
#include <sys/mman.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#if defined(_WIN32) || defined(_WIN64)
static int __koral_stack_win_initialize(uint8_t* base, uint64_t total,
                                        uint64_t page) {
    if (VirtualAlloc(base + total - 4 * page, (SIZE_T)(4 * page),
                     MEM_COMMIT, PAGE_READWRITE) == NULL) {
        return 0;
    }
    DWORD old_prot = 0;
    return VirtualProtect(base + total - 4 * page, (SIZE_T)(3 * page),
                          PAGE_READWRITE | PAGE_GUARD, &old_prot)
               ? 1
               : 0;
}
#endif

// The carrier thread's own context: just a save slot. Created lazily; on
// POSIX the worker's stack bounds stay NULL so the overflow classifier falls
// back to the pthread query for it, while on Windows the bounds ARE the TEB
// values every switch must restore (the kernel-managed thread stack).
static _Thread_local __koral_VtCtx g_vt_worker;
static _Thread_local uint32_t g_vt_worker_ready = 0;

static __koral_VtCtx* __koral_vt_worker_ctx(void) {
    if (g_vt_worker_ready == 0) {
        g_vt_worker_ready = 1;
        memset(&g_vt_worker, 0, sizeof(g_vt_worker));
#if defined(_WIN32) || defined(_WIN64)
        // Snapshot the carrier's TEB stack fields once; every switch back to
        // this carrier restores them (StackLimit live, see __koral_vt_swap_to).
        ULONG_PTR lo = 0;
        ULONG_PTR hi = 0;
        GetCurrentThreadStackLimits(&lo, &hi);  // (DeallocationStack, StackBase)
        g_vt_worker.map_base = (void*)lo;
        g_vt_worker.stack_low = (uint8_t*)lo;
        g_vt_worker.stack_high = (uint8_t*)hi;
        g_vt_worker.teb_limit = (void*)(uintptr_t)__koral_teb_read(0x10);
#else
        // POSIX worker bounds (issue 14: ASan needs them on every switch to
        // the carrier; the overflow classifier reads them too).
#if defined(__APPLE__)
        {
            size_t sz = pthread_get_stacksize_np(pthread_self());
            void* top = pthread_get_stackaddr_np(pthread_self());
            g_vt_worker.stack_high = (uint8_t*)top;
            g_vt_worker.stack_low = (uint8_t*)top - sz;
            g_vt_worker.map_base = g_vt_worker.stack_low;
            g_vt_worker.map_size = sz;
        }
#else
        {
            pthread_attr_t attr;
            if (pthread_getattr_np(pthread_self(), &attr) == 0) {
                void* base = NULL;
                size_t sz = 0;
                if (pthread_attr_getstack(&attr, &base, &sz) == 0 &&
                    base != NULL) {
                    g_vt_worker.stack_low = (uint8_t*)base;
                    g_vt_worker.stack_high = (uint8_t*)base + sz;
                    g_vt_worker.map_base = base;
                    g_vt_worker.map_size = sz;
                }
                pthread_attr_destroy(&attr);
            }
        }
#endif
#endif
#if defined(KORAL_TSAN_FIBERS)
        // The carrier's native stack is this thread's default TSan fiber.
        g_vt_worker.sanitizer_fiber = __tsan_get_current_fiber();
#endif
        g_vt_current = &g_vt_worker;
    }
    return &g_vt_worker;
}

#if defined(_WIN32) || defined(_WIN64)
// The trampoline's SEH filter: a runaway stack unwinds to the trampoline's
// frame -- the TOP of the virtual-thread stack, all committed -- before this
// runs, which is exactly the role the system's fiber-start stub used to play
// (probed: .verify-work/tebprobe.c). Anything that is not a stack overflow
// keeps searching: real faults must keep their old fate (sanitizers, crash
// reporters, WER).
static int __koral_vt_seh_filter(uint32_t code, EXCEPTION_POINTERS* info) {
    if (__koral_exception_is_stack_overflow(code, info)) {
        __koral_report_stack_overflow();
        return EXCEPTION_EXECUTE_HANDLER;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

// Entry trampoline for a fresh context: runs fn(arg), publishes finished, and
// switches back to the creator's context. Never returns (a swapped-away frame
// has nowhere to go).
static void __koral_vt_trampoline(void) {
    __koral_VtCtx* ctx = g_vt_current;  // swap_to published it before switching
#if defined(_WIN32) || defined(_WIN64)
    __try {
        ctx->fn(ctx->arg);
    } __except (__koral_vt_seh_filter(GetExceptionCode(),
                                      GetExceptionInformation())) {
        __koral_abort_quiet();
    }
#else
    ctx->fn(ctx->arg);
#endif
    // Atomic release: the unpark/finalize guards load this with acquire. The
    // asm switch is not a C11 edge, so without the pairing a concurrent
    // unpark on another core may miss the store and re-enqueue a finished
    // context -- whose stack is parked at the end of this trampoline and must
    // never be switched into again.
    __atomic_store_n(&ctx->finished, 1u, __ATOMIC_RELEASE);
    // Back to the fixed home group's loop context. Group bodies never migrate,
    // so the creator, every resume, and the final switch-out share one carrier.
    __koral_vt_swap_to(__koral_vt_worker_ctx());
    __koral_abort_quiet();
}

static _Thread_local __koral_Group* g_group = NULL;

static int __koral_stack_slot_take(__koral_Group* g, uint64_t total,
                                   void** out_slot, uint8_t** out_base,
                                   void** out_stack_limit);
static void __koral_stack_slot_put(void* slot, void* stack_limit);

static int32_t __koral_vt_ctx_create_impl(__koral_VtCtx* ctx,
                                          uint64_t stack_size,
                                          void (*fn)(void*), void* arg,
                                          __koral_Group* stack_group) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->fn = fn;
    ctx->arg = arg;
    ctx->return_to = (g_vt_current != NULL) ? g_vt_current : __koral_vt_worker_ctx();
    uint64_t resolved = __koral_resolve_stack_size(stack_size);
#if defined(_WIN32) || defined(_WIN64)
    // A kernel-growable stack, laid out the way the system builds one (the
    // recipe was probed off a CreateFiberEx stack -- .verify-work/tebprobe.c):
    //
    //   [ grows on demand ... ][ guard ][ top page ]
    //    reserved              3 pages   1 page RW
    //                             PAGE_GUARD
    //
    // The 3-page PAGE_GUARD window below the committed floor is what makes
    // the kernel grow the stack page-by-page (a plain uncommitted page is a
    // wild write, not stack growth) and raise EXCEPTION_STACK_OVERFLOW at
    // the bottom. The map layout mirrors the POSIX one: guard accounted at
    // the low end (page 0 of the mapping), usable stack above it.
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uint64_t page = (si.dwPageSize > 0) ? si.dwPageSize : 4096;
    uint64_t usable = (resolved + page - 1) & ~(page - 1);
    uint64_t total = usable + page;
    uint8_t* base = NULL;
    void* stack_limit = NULL;
    if (stack_group != NULL && resolved == KORAL_DEFAULT_STACK_SIZE) {
        if (__koral_stack_slot_take(stack_group, total, &ctx->stack_slot,
                                    &base, &stack_limit) == 0) {
            return 1;
        }
    } else {
        base = (uint8_t*)VirtualAlloc(NULL, (SIZE_T)total, MEM_RESERVE,
                                      PAGE_READWRITE);
        if (base == NULL) {
            return 1;
        }
        if (!__koral_stack_win_initialize(base, total, page)) {
            VirtualFree(base, 0, MEM_RELEASE);
            return 1;
        }
        stack_limit = base + total - page;
    }
    ctx->map_base = base;
    ctx->map_size = total;
    ctx->stack_low = base + page;           // matches the POSIX map layout
    ctx->stack_high = base + total;         // TEB StackBase
    ctx->teb_limit = stack_limit;
    // Initial register frame at the top of the stack, laid out exactly as
    // __koral_ctx_swap's saved frame: the ret slot lands on the trampoline,
    // and the 8 bytes above it read as the trampoline's return address 0 --
    // which terminates an SEH unwind walk exactly at the stack top.
    uintptr_t* frame = (uintptr_t*)(uintptr_t)(ctx->stack_high - 248);
    memset(frame, 0, 240);
    *(uint32_t*)((char*)frame + 160) = 0x1F80;  // default MXCSR
    *(uint16_t*)((char*)frame + 164) = 0x037F;  // default x87 control word
    frame[29] = (uintptr_t)&__koral_vt_trampoline;  // ret slot (offset 232)
    ctx->sp = frame;
#else
    long page_l = sysconf(_SC_PAGESIZE);
    uint64_t page = (page_l > 0) ? (uint64_t)page_l : 4096;
    uint64_t usable = (resolved + page - 1) & ~(page - 1);
    uint64_t total = usable + page;  // one guard page at the low end
    void* base = NULL;
    if (stack_group != NULL && resolved == KORAL_DEFAULT_STACK_SIZE) {
        uint8_t* slot_base = NULL;
        if (__koral_stack_slot_take(stack_group, total, &ctx->stack_slot,
                                    &slot_base, NULL) == 0) {
            return 1;
        }
        base = slot_base;
    } else {
        base = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            return 1;
        }
        if (mprotect(base, (size_t)page, PROT_NONE) != 0) {
            munmap(base, (size_t)total);
            return 1;
        }
    }
    ctx->map_base = base;
    ctx->map_size = total;
    ctx->stack_low = (uint8_t*)base + page;
    ctx->stack_high = (uint8_t*)base + total;
    // Initial register frame at the top of the stack, laid out exactly as
    // __koral_ctx_swap's saved frame; the ret slot lands on the trampoline.
#if defined(__x86_64__)
    // Trampoline entry must look like a plain call: rsp == 8 (mod 16).
    uintptr_t* frame = (uintptr_t*)(uintptr_t)(ctx->stack_high - 72);
    frame[0] = 0x1F80;  // default MXCSR
    frame[1] = 0;       // r15
    frame[2] = 0;       // r14
    frame[3] = 0;       // r13
    frame[4] = 0;       // r12
    frame[5] = 0;       // rbx
    frame[6] = 0;       // rbp
    frame[7] = (uintptr_t)&__koral_vt_trampoline;
    ctx->sp = frame;
#else  // __aarch64__
    uintptr_t* frame = (uintptr_t*)(uintptr_t)(ctx->stack_high - 160);
    memset(frame, 0, 160);
    frame[18] = 0;                                   // x29 (fp)
    frame[19] = (uintptr_t)&__koral_vt_trampoline;   // x30 (lr)
    ctx->sp = frame;
#endif
#endif
#if defined(KORAL_TSAN_FIBERS)
    // One TSan fiber per pooled stack (issue 14).
    ctx->sanitizer_fiber = __tsan_create_fiber(0);
#endif
    return 0;
}

int32_t __koral_vt_ctx_create(__koral_VtCtx* ctx, uint64_t stack_size,
                              void (*fn)(void*), void* arg) {
    return __koral_vt_ctx_create_impl(ctx, stack_size, fn, arg, g_group);
}

static int32_t __koral_vt_ctx_create_standalone(__koral_VtCtx* ctx,
                                                uint64_t stack_size,
                                                void (*fn)(void*),
                                                void* arg) {
    return __koral_vt_ctx_create_impl(ctx, stack_size, fn, arg, NULL);
}

void __koral_vt_swap_to(__koral_VtCtx* to) {
    __koral_VtCtx* from =
        (g_vt_current != NULL) ? g_vt_current : __koral_vt_worker_ctx();
    if (to == from) {
        return;
    }
    g_vt_current = to;
#if defined(_WIN32) || defined(_WIN64)
    // Go-style TEB maintenance: park the outgoing context's live stack limit
    // (the kernel slides it during growth), then hand the target's three
    // stack fields to the TEB -- the kernel's stack growth reads them on the
    // next touch. The window between these writes and the asm switch runs no
    // code that can probe the stack.
    from->teb_limit = (void*)(uintptr_t)__koral_teb_read(0x10);
    __koral_teb_write(0x08, (uint64_t)(uintptr_t)to->stack_high);
    __koral_teb_write(0x10, (uint64_t)(uintptr_t)to->teb_limit);
    __koral_teb_write(0x1478, (uint64_t)(uintptr_t)to->map_base);
#endif
#if defined(KORAL_TSAN_FIBERS)
    // Issue 14: teach TSan the switch before the asm moves the stack.
    __tsan_switch_to_fiber(to->sanitizer_fiber, 0);
#endif
#if defined(KORAL_ASAN_FIBERS)
    // Issue 14: ASan's half is a stack-bounds hand-off; the fake-stack save
    // lives in the OUTGOING context (its stack freezes here) and is restored
    // on resume below.
    __sanitizer_start_switch_fiber(&from->asan_fake_stack, to->stack_low,
                                   (size_t)(to->stack_high - to->stack_low));
#endif
    __koral_ctx_swap(&from->sp, to->sp);
#if defined(KORAL_ASAN_FIBERS)
    __sanitizer_finish_switch_fiber(from->asan_fake_stack, NULL, NULL);
#endif
    // Resumed: whoever switched back already published us as current.
}

void __koral_vt_ctx_destroy(__koral_VtCtx* ctx) {
    if (ctx == NULL || ctx == g_vt_current) {
        return;  // never destroy the running one
    }
#if defined(KORAL_TSAN_FIBERS)
    if (ctx->sanitizer_fiber != NULL) {
        __tsan_destroy_fiber(ctx->sanitizer_fiber);
        ctx->sanitizer_fiber = NULL;
    }
#endif
    if (ctx->stack_slot != NULL) {
        __koral_stack_slot_put(ctx->stack_slot, ctx->teb_limit);
    } else {
#if defined(_WIN32) || defined(_WIN64)
        if (ctx->map_base != NULL) {
            VirtualFree(ctx->map_base, 0, MEM_RELEASE);
        }
#else
        if (ctx->map_base != NULL) {
            munmap(ctx->map_base, (size_t)ctx->map_size);
        }
#endif
    }
    memset(ctx, 0, sizeof(*ctx));
}

// --- thread group types (defined early: run_main and the spawn layer build  ---
// --- groups; the wait/kick functions live with the scheduler below) -----------

// Shared group and wait-pair layouts live in internal.h.
enum { KORAL_VT_WORKER = 0, KORAL_VT_POOLED = 1, KORAL_VT_BOUND = 2 };
static void __koral_group_lock(__koral_Group* group);
static void __koral_group_unlock(__koral_Group* group);

// Scheduler internals used by run_main and the spawn layer (defined below).
static void __koral_rq_push_locked(__koral_Group* g, __koral_VtCtx* vt);
static void __koral_group_loop(__koral_Group* g, __koral_VtCtx* entry,
                               int32_t until_entry_done);
static void __koral_vt_closure_entry(void* arg);
// Observability (issue 15, defined with the scheduler below).
static void __koral_group_register(__koral_Group* g);
static void __koral_group_unregister(__koral_Group* g);
static void __koral_group_body_add(__koral_Group* g, __koral_VtCtx* vt);
static void __koral_group_body_remove(__koral_Group* g, __koral_VtCtx* vt);
static void __koral_watchdog_ensure(void);
// ---- sanitizer fiber support (issue 14, 2026-12-05) -------------------------
// The asm stack switch is invisible to TSan/ASan without help: both tools
// track the thread's stack and would see a foreign stack as corruption. The
// fiber APIs below teach them the switch -- TSan by fiber handles, ASan by
// stack-bounds hand-offs. Auto-detected: compiling the runtime with
// -fsanitize=thread / -fsanitize=address activates them; nothing else does.
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define KORAL_TSAN_FIBERS 1
#endif
#if __has_feature(address_sanitizer)
#define KORAL_ASAN_FIBERS 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define KORAL_TSAN_FIBERS 1
#endif
#if defined(__SANITIZE_ADDRESS__)
#define KORAL_ASAN_FIBERS 1
#endif
#if defined(KORAL_TSAN_FIBERS)
void* __tsan_create_fiber(unsigned flags);
void __tsan_destroy_fiber(void* fiber);
void __tsan_switch_to_fiber(void* fiber, unsigned flags);
void* __tsan_get_current_fiber(void);
#endif
#if defined(KORAL_ASAN_FIBERS)
void __sanitizer_start_switch_fiber(void** fake_stack_save, const void* bottom,
                                    size_t size);
void __sanitizer_finish_switch_fiber(void* fake_stack_save,
                                     const void** bottom_old,
                                     size_t* size_old);
#endif

// ============================================================================
// Generated main entry: run the emitted body on a policy stack
// ============================================================================
// The generated `int main` hands its body (global initializers + the user's
// main) to __koral_run_main. The process main thread's stack is whatever the
// platform happens to give it -- rlimit -s on Linux/macOS, the PE header on
// Windows -- and that can be far below the unified policy. When it is, the
// body hops to a fresh policy-stack thread and its exit code comes back
// unchanged; when the process stack already meets the policy, the body runs
// in place with no extra thread.

static uint64_t __koral_current_thread_stack_size(void) {
#if defined(_WIN32) || defined(_WIN64)
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    return (uint64_t)(high - low);
#elif defined(__APPLE__)
    return (uint64_t)pthread_get_stacksize_np(pthread_self());
#else
    size_t size = 0;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        // glibc unconditionally dereferences both output parameters, so NULL
        // would segfault: retrieving size still requires a real base argument.
        void* base = NULL;
        (void)pthread_attr_getstack(&attr, &base, &size);
        pthread_attr_destroy(&attr);
    }
    return (uint64_t)size;
#endif
}

// The hop's result box. A program runs one main, so one static slot is
// enough; the hop closure keeps env NULL -- a non-NULL env is an ARC block
// the runtime would retain/release.
static struct {
    int (*body)(void);
    int code;
} __koral_main_hop;

static void __koral_main_hop_body(void) {
    // Wherever the body runs, that thread IS "main" for reporting purposes.
    __koral_thread_set_name((uint8_t*)"main", 4);
    __koral_main_hop.code = __koral_main_hop.body();
}

int32_t __koral_run_main(int32_t argc, uint8_t** argv, int (*body)(void)) {
    __koral_set_args(argc, argv);
    __koral_thread_set_name((uint8_t*)"main", 4);
    __koral_stack_guard_install();
#if !defined(_WIN32) && !defined(_WIN64)
    // Go-style SIGPIPE policy: never die silently mid-write. Socket sends
    // carry MSG_NOSIGNAL and the stdio writer below re-raises on an EPIPE
    // over stdout/stderr, so a broken pipe still ends the process the way
    // shells expect (`prog | head`) -- and every other fd just reports EPIPE.
    signal(SIGPIPE, SIG_IGN);
#endif

    // The main thread IS a group (2026-12-03 model): the entry body (global
    // init + user main) runs on its own policy stack inside the group loop.
    // The loop returns the moment the entry completes -- the process main's
    // return is the hard cutoff (concurrent children die with the process).
    __koral_main_hop.body = body;
    __koral_main_hop.code = 0;
    struct __koral_Closure closure;
    closure.fn = (void*)__koral_main_hop_body;
    closure.env = NULL;
    closure.drop = NULL;
    KoralThreadArgs* args = (KoralThreadArgs*)malloc(sizeof(KoralThreadArgs));
    __koral_VtCtx* ctx = (args != NULL)
                             ? (__koral_VtCtx*)malloc(sizeof(__koral_VtCtx))
                             : NULL;
    if (args == NULL || ctx == NULL) {
        free(args);
        free(ctx);
        // OOM territory (an 8MB reservation failing): run in place rather
        // than refuse to start -- pre-model behavior.
        return (int32_t)body();
    }
    args->closure = closure;
    args->handle = NULL;  // no join surface: run_main frees the ctx itself
    args->id = __koral_next_entity_id();
    if (__koral_vt_ctx_create_standalone(ctx, KORAL_DEFAULT_STACK_SIZE,
                                         __koral_vt_closure_entry, args) != 0) {
        free(args);
        free(ctx);
        return (int32_t)body();
    }
    ctx->kind = KORAL_VT_POOLED;
    ctx->id = args->id;

    __koral_Group g;
    memset(&g, 0, sizeof(g));
    __koral_wp_init(&g.sync);
    g.live = 1;  // the entry body
    g_group = &g;
    ctx->home = &g;
    __koral_group_body_add(&g, ctx);
    __koral_group_register(&g);
    __koral_group_lock(&g);
    __koral_rq_push_locked(&g, ctx);
    __koral_group_unlock(&g);
    __koral_group_loop(&g, ctx, 1);  // until the entry body completes
    __koral_group_unregister(&g);
    // The entry stack is dead (its final switch-out completed inside the
    // loop); no handle owns it, so it is retired here.
    __koral_vt_ctx_destroy(ctx);
    free(ctx);
    return (int32_t)__koral_main_hop.code;
}

// ============================================================================
// Short object lock (concurrency-design.md, object-lock semantics)
// ============================================================================

void __koral_lock_init(struct __koral_Lock* lock) {
    atomic_store_explicit(&lock->held, 0, memory_order_relaxed);
    lock->reserved = 0;
}

void __koral_lock_acquire(struct __koral_Lock* lock) {
    for (;;) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_weak_explicit(&lock->held, &expected, 1,
                memory_order_acquire, memory_order_relaxed)) {
            return;
        }
        // Short spin first (issue 8): the critical section is a handful of
        // instructions and cooperative scheduling never preempts the holder,
        // so a few pause rounds almost always win. Only a long hold pays the
        // yield round-trip (a park for group bodies).
        for (int spin = 0; spin < 64; spin++) {
#if defined(__aarch64__) || defined(_M_ARM64)
            __asm__ volatile("yield" ::: "memory");
#else
            __asm__ volatile("pause" ::: "memory");
#endif
            expected = 0;
            if (atomic_compare_exchange_weak_explicit(&lock->held, &expected, 1,
                    memory_order_acquire, memory_order_relaxed)) {
                return;
            }
        }
        __koral_thread_yield();
    }
}

void __koral_lock_release(struct __koral_Lock* lock) {
    atomic_store_explicit(&lock->held, 0, memory_order_release);
}

enum {
    KORAL_REENTRANT_LOCK_HELD = 1,
    KORAL_REENTRANT_LOCK_WAITERS = 2,
};

static void __koral_reentrant_lock_acquire_slow(
    struct __koral_ReentrantLock* lock, uint64_t tid);
static void __koral_reentrant_lock_release_slow(
    struct __koral_ReentrantLock* lock, int lock_bit_was_cleared);

static inline void __koral_reentrant_lock_own(
    struct __koral_ReentrantLock* lock, uint64_t tid) {
    atomic_store_explicit(&lock->owner, tid, memory_order_release);
    lock->depth = 1;
}

void __koral_reentrant_lock_init(struct __koral_ReentrantLock* lock) {
    atomic_store_explicit(&lock->held, 0, memory_order_relaxed);
    atomic_store_explicit(&lock->owner, 0, memory_order_relaxed);
    lock->depth = 0;
}

void __koral_reentrant_lock_acquire(struct __koral_ReentrantLock* lock) {
    uint64_t tid = __koral_thread_current_id();
    uint32_t state =
        atomic_load_explicit(&lock->held, memory_order_acquire);
    if ((state & KORAL_REENTRANT_LOCK_HELD) != 0 &&
        atomic_load_explicit(&lock->owner, memory_order_acquire) == tid) {
        lock->depth++;
        return;
    }
    if ((state & KORAL_REENTRANT_LOCK_HELD) == 0) {
        uint32_t expected = state;
        if (atomic_compare_exchange_strong_explicit(
                &lock->held, &expected,
                state | KORAL_REENTRANT_LOCK_HELD,
                memory_order_acq_rel, memory_order_acquire)) {
            __koral_reentrant_lock_own(lock, tid);
            return;
        }
    }
    for (int spin = 0; spin < 64; spin++) {
#if defined(__aarch64__) || defined(_M_ARM64)
        __asm__ volatile("yield" ::: "memory");
#else
        __asm__ volatile("pause" ::: "memory");
#endif
        state = atomic_load_explicit(&lock->held, memory_order_relaxed);
        if ((state & KORAL_REENTRANT_LOCK_HELD) == 0) {
            uint32_t expected = state;
            if (atomic_compare_exchange_strong_explicit(
                    &lock->held, &expected,
                    state | KORAL_REENTRANT_LOCK_HELD,
                    memory_order_acq_rel, memory_order_acquire)) {
                __koral_reentrant_lock_own(lock, tid);
                return;
            }
        }
    }
    __koral_reentrant_lock_acquire_slow(lock, tid);
}

void __koral_reentrant_lock_release(struct __koral_ReentrantLock* lock) {
    uint64_t tid = __koral_thread_current_id();
    uint32_t state =
        atomic_load_explicit(&lock->held, memory_order_acquire);
    if ((state & KORAL_REENTRANT_LOCK_HELD) == 0 ||
        atomic_load_explicit(&lock->owner, memory_order_acquire) != tid ||
        lock->depth == 0) {
        return;
    }
    if (lock->depth > 1) {
        lock->depth--;
        return;
    }
    lock->depth = 0;
    atomic_store_explicit(&lock->owner, 0, memory_order_relaxed);
    if (state == KORAL_REENTRANT_LOCK_HELD) {
        uint32_t previous = atomic_fetch_and_explicit(
            &lock->held,
            ~((uint32_t)KORAL_REENTRANT_LOCK_HELD),
            memory_order_release);
        if (previous == KORAL_REENTRANT_LOCK_HELD) {
            return;
        }
        if ((previous & KORAL_REENTRANT_LOCK_WAITERS) != 0) {
            __koral_reentrant_lock_release_slow(lock, 1);
        }
        return;
    }
    __koral_reentrant_lock_release_slow(lock, 0);
}

// Koral-FFI face for std/sync's SpinLock (issue 8): same lock, int32*-shaped
// prototype so it matches the generated foreign decl.
void __koral_spin_init(int32_t* lock) {
    __koral_lock_init((struct __koral_Lock*)lock);
}
void __koral_spin_acquire(int32_t* lock) {
    __koral_lock_acquire((struct __koral_Lock*)lock);
}
void __koral_spin_release(int32_t* lock) {
    __koral_lock_release((struct __koral_Lock*)lock);
}

// ============================================================================
// Scalar slot atomics (concurrency-design.md, object-lock semantics)
// ============================================================================
// ============================================================================
// Virtual-thread scheduler + park-based sync (virtual-thread-design.md P1)
// ============================================================================
// Every blocking primitive here bottoms out in park/unpark with permit
// semantics (LockSupport-style): an unpark that arrives before the park is
// not lost. A group body parks by swapping to its carrier's group-loop
// context; a BOUND context (OS-thread entry / foreign entry -- lazily bound
// on first touch) parks by blocking its own carrier on the scheduler
// condition: the carrier owns exactly one virtual thread and has nothing
// else to run, so a blocked carrier IS the parked vthread. Locks are per
// structure (2026-12-05, issue 5): each group's run queue and bodies sit
// under the group's own lock, sync-object waiter queues under their own
// micro-lock, the timer heap under the timer lock -- and a cross-group wake
// takes only the TARGET group's lock. Locks are held for nanosecond queue
// ops only, NEVER across a park (sync semantics five-level layering: waits
// are not critical sections).
//
// Switch-out protocol (the part that must not race): a context becomes
// enqueue-able only AFTER its register state is safely saved, but the savers
// (unpark, spawn) must never enqueue a context whose swap-out is still in
// flight. The park word is one atomic: phase (running/parking/parked) plus a
// NOTIFIED bit folded in (issue 5: every transition is a CAS/exchange, no
// lock). The enqueue duty falls to the side that wins the CAS:
//
//   park:      exchange(PARKING). If NOTIFIED was pending, consume it and
//              stay (re-check the condition); else switch out.
//   finalizer: exchange(PARKED) after the switch-out is complete. If
//              NOTIFIED arrived meanwhile it runs the enqueue; else the body
//              is fully parked.
//   unpark:    fetch_or(NOTIFIED). Only the side that flips a PARKED body
//              (single CAS PARKED|NOTIFIED -> RUNNING) enqueues; a PARKING
//              body's finalizer sees the bit; a RUNNING body consumes it at
//              its next park.
//
// Yield is "notify self + park": the finalizer re-enqueues at the tail, so a
// yield round-trips through the run queue with no extra machinery.
//
// Sync shape: mutex unlock uses hand-off on contention (the woken waiter owns
// the lock on resume -- no re-CAS); condvar wait is "enqueue + release +
// park, relock on resume" with spurious wakeups permitted (callers loop on
// predicates); the rwlock is a single FIFO waiter queue (readers batch at the
// head) so writers cannot starve. Timed waits register a heap entry that owns
// a ref on the waiter node -- whoever claims the outcome (signal CAS 0->1,
// timeout CAS 0->2) wakes; the loser only drops its ref, so stale heap
// entries can never touch a dead stack frame.

// --- monotonic clock ----------------------------------------------------------

uint64_t __koral_now_ms(void) {
#if defined(_WIN32) || defined(_WIN64)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
#endif
}

// --- per-structure locks (issue 5; none held across a park) ------------------

#if defined(_WIN32) || defined(_WIN64)
void __koral_wp_init(KoralWaitPair* p) {
    InitializeSRWLock(&p->srw);
    InitializeConditionVariable(&p->cv);
}
void __koral_wp_lock(KoralWaitPair* p) {
    AcquireSRWLockExclusive(&p->srw);
}
void __koral_wp_unlock(KoralWaitPair* p) {
    ReleaseSRWLockExclusive(&p->srw);
}
static void __koral_wp_wait(KoralWaitPair* p) {
    (void)SleepConditionVariableSRW(&p->cv, &p->srw, INFINITE, 0);
}
static void __koral_wp_timedwait(KoralWaitPair* p, uint64_t budget_ms) {
    DWORD ms = (budget_ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : (DWORD)budget_ms;
    (void)SleepConditionVariableSRW(&p->cv, &p->srw, ms, 0);
}
static void __koral_wp_signal(KoralWaitPair* p) {
    WakeConditionVariable(&p->cv);
}
#else
void __koral_wp_init(KoralWaitPair* p) {
    (void)pthread_mutex_init(&p->mu, NULL);
    (void)pthread_cond_init(&p->cv, NULL);
}
void __koral_wp_lock(KoralWaitPair* p) { pthread_mutex_lock(&p->mu); }
void __koral_wp_unlock(KoralWaitPair* p) { pthread_mutex_unlock(&p->mu); }
static void __koral_wp_wait(KoralWaitPair* p) {
    (void)pthread_cond_wait(&p->cv, &p->mu);
}
static void __koral_wp_timedwait(KoralWaitPair* p, uint64_t budget_ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(budget_ms / 1000u);
    ts.tv_nsec += (long)((budget_ms % 1000u) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += ts.tv_nsec / 1000000000L;
        ts.tv_nsec = ts.tv_nsec % 1000000000L;
    }
    (void)pthread_cond_timedwait(&p->cv, &p->mu, &ts);
}
static void __koral_wp_signal(KoralWaitPair* p) { pthread_cond_signal(&p->cv); }
#endif

// Park word phases (the composite atom lives in __koral_VtCtx.park_state).
enum {
    KORAL_PARK_RUNNING = 0,
    KORAL_PARK_PARKING = 1,
    KORAL_PARK_PARKED = 2,
    KORAL_PARK_PHASE_MASK = 3,
    KORAL_PARK_NOTIFIED = 4,
    KORAL_PARK_NOTIFIED_IO = 8,  // the notification came from IO readiness
};
// Issue 9: how many IO-priority dispatches may run back to back before the
// loop interleaves a normal-queue body.
enum { KORAL_IO_RUN_BUDGET = 4 };

// The timer heap's own pair; the observability registry's lock half.
static KoralWaitPair g_timer_sync = KORAL_WP_STATIC_INIT;
static KoralWaitPair g_reg_sync = KORAL_WP_STATIC_INIT;

static void __koral_group_lock(__koral_Group* g) { __koral_wp_lock(&g->sync); }
static void __koral_group_unlock(__koral_Group* g) { __koral_wp_unlock(&g->sync); }

// --- per-group stack slabs ----------------------------------------------------
// Default concurrent stacks stay in fixed slots owned by their home group.
// A slab reserves K slots at once. Windows commits only the top writable page
// plus the three guard pages on first lease; returning or re-leasing a slot
// performs no VM operation and preserves its live StackLimit.

static int __koral_stack_slot_initialize(KoralStackSlot* slot) {
    long page_l = 0;
#if defined(_WIN32) || defined(_WIN64)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    page_l = (long)((si.dwPageSize > 0) ? si.dwPageSize : 4096);
#else
    page_l = sysconf(_SC_PAGESIZE);
#endif
    uint64_t page = (page_l > 0) ? (uint64_t)page_l : 4096;
#if defined(_WIN32) || defined(_WIN64)
    if (!__koral_stack_win_initialize(slot->base, slot->size, page)) {
        return 0;
    }
    slot->stack_limit = slot->base + slot->size - page;
#else
    if (mprotect(slot->base, (size_t)page, PROT_NONE) != 0) {
        return 0;
    }
#endif
    slot->initialized = 1;
    return 1;
}

static KoralStackBucket* __koral_stack_bucket_get_locked(__koral_Group* g,
                                                         uint64_t total) {
    for (KoralStackBucket* b = g->stack_buckets; b != NULL; b = b->next) {
        if (b->slot_size == total) {
            return b;
        }
    }
    KoralStackBucket* b = (KoralStackBucket*)calloc(1, sizeof(*b));
    if (b == NULL) {
        return NULL;
    }
    b->group = g;
    b->slot_size = total;
    b->next = g->stack_buckets;
    g->stack_buckets = b;
    return b;
}

static int __koral_stack_slab_add_locked(KoralStackBucket* bucket) {
    if (bucket->slot_size > UINT64_MAX / KORAL_STACK_SLAB_SLOTS) {
        return 0;
    }
    uint64_t map_size = bucket->slot_size * KORAL_STACK_SLAB_SLOTS;
    if (map_size > (uint64_t)SIZE_MAX) {
        return 0;
    }
    KoralStackSlab* slab = (KoralStackSlab*)calloc(1, sizeof(*slab));
    KoralStackSlot* slots = (KoralStackSlot*)calloc(
        KORAL_STACK_SLAB_SLOTS, sizeof(*slots));
    if (slab == NULL || slots == NULL) {
        free(slab);
        free(slots);
        return 0;
    }
#if defined(_WIN32) || defined(_WIN64)
    void* base = VirtualAlloc(NULL, (SIZE_T)map_size, MEM_RESERVE,
                              PAGE_READWRITE);
    if (base == NULL) {
        free(slab);
        free(slots);
        return 0;
    }
#else
    void* base = mmap(NULL, (size_t)map_size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        free(slab);
        free(slots);
        return 0;
    }
#endif
    slab->base = base;
    slab->map_size = map_size;
    slab->slots = slots;
    slab->next = bucket->slabs;
    bucket->slabs = slab;
    for (int i = KORAL_STACK_SLAB_SLOTS - 1; i >= 0; i--) {
        KoralStackSlot* slot = &slots[i];
        slot->bucket = bucket;
        slot->slab = slab;
        slot->base = (uint8_t*)base +
                     (uint64_t)i * bucket->slot_size;
        slot->size = bucket->slot_size;
        slot->free_next = bucket->free_head;
        bucket->free_head = slot;
    }
    return 1;
}

static int __koral_stack_slot_take(__koral_Group* g, uint64_t total,
                                   void** out_slot, uint8_t** out_base,
                                   void** out_stack_limit) {
    __koral_group_lock(g);
    KoralStackBucket* bucket = __koral_stack_bucket_get_locked(g, total);
    if (bucket == NULL) {
        __koral_group_unlock(g);
        return 0;
    }
    if (bucket->free_head == NULL &&
        !__koral_stack_slab_add_locked(bucket)) {
        __koral_group_unlock(g);
        return 0;
    }
    KoralStackSlot* slot = bucket->free_head;
    bucket->free_head = slot->free_next;
    if (!slot->initialized && !__koral_stack_slot_initialize(slot)) {
        slot->free_next = bucket->free_head;
        bucket->free_head = slot;
        __koral_group_unlock(g);
        return 0;
    }
    slot->free_next = NULL;
    *out_slot = slot;
    *out_base = slot->base;
    if (out_stack_limit != NULL) {
        *out_stack_limit = slot->stack_limit;
    }
    __koral_group_unlock(g);
    return 1;
}

static void __koral_stack_slot_put(void* raw, void* stack_limit) {
    KoralStackSlot* slot = (KoralStackSlot*)raw;
    KoralStackBucket* bucket = slot->bucket;
    __koral_group_lock(bucket->group);
    if (stack_limit != NULL) {
        slot->stack_limit = stack_limit;
    }
    slot->free_next = bucket->free_head;
    bucket->free_head = slot;
    __koral_group_unlock(bucket->group);
}

static void __koral_stack_slabs_flush(__koral_Group* g) {
    __koral_group_lock(g);
    KoralStackBucket* bucket = g->stack_buckets;
    g->stack_buckets = NULL;
    __koral_group_unlock(g);
    while (bucket != NULL) {
        KoralStackBucket* next_bucket = bucket->next;
        KoralStackSlab* slab = bucket->slabs;
        while (slab != NULL) {
            KoralStackSlab* next_slab = slab->next;
#if defined(_WIN32) || defined(_WIN64)
            (void)VirtualFree(slab->base, 0, MEM_RELEASE);
#else
            (void)munmap(slab->base, (size_t)slab->map_size);
#endif
            free(slab->slots);
            free(slab);
            slab = next_slab;
        }
        free(bucket);
        bucket = next_bucket;
    }
}

// --- thread groups (2026-12-03 model: bodies never migrate) --------------------
// One OS thread = one group = its own runqueue + a cooperative loop. A body
// parks by swapping to its thread's loop; unpark kicks the body's HOME group
// (never another thread's queue). The group is live while any body is running
// or parked; the thread exits when its group drains. (Types and the TLS slot
// live at the top of the thread-handle section so run_main can see them.)

// --- scheduler state ----------------------------------------------------------

static uint32_t g_timer_thread_started;  // lazily: timer is the only runtime
                                         // service thread left

// --- waiter + timer heap ------------------------------------------------------

typedef struct {
    uint64_t deadline_ms;
    __koral_Waiter* w;
} KoralTimerEntry;

static KoralTimerEntry* g_timer_heap;
static uint32_t g_timer_count;
static uint32_t g_timer_cap;

__koral_Waiter* __koral_waiter_new(__koral_VtCtx* vt, int timed) {
    (void)timed;  // refs are path-accounted now (owner + queue + heap)
    __koral_Waiter* w = (__koral_Waiter*)malloc(sizeof(__koral_Waiter));
    if (w == NULL) {
        __koral_panic_print("oom", NULL);
    }
    w->next = NULL;
    w->context_next = NULL;
    w->vt = vt;
    w->outcome = 0;
    w->cancellable = 1;
    w->refs = 1;  // owner; queue and timer heap add their own
    w->enqueued_ms = __koral_now_ms();
    w->cancellation_deadline_ms = 0;
    w->cancellation_state = NULL;
    return w;
}

// Refcount is atomic: the owner, the object queue and the timer heap may
// drop their refs under different locks (2026-12-05 lock split).
void __koral_waiter_unref(__koral_Waiter* w) {
    uint32_t before =
        __atomic_fetch_sub(&w->refs, 1, __ATOMIC_ACQ_REL);
    if (before == 1) {
        KoralCancelState* cancellation =
            (KoralCancelState*)__atomic_exchange_n(
                &w->cancellation_state, NULL, __ATOMIC_ACQ_REL);
        if (cancellation != NULL) {
            __atomic_fetch_sub(&g_active_cancellation_waiters, 1,
                               __ATOMIC_ACQ_REL);
            __koral_cancel_release((uint8_t*)cancellation);
        }
        free(w);
    }
}

void __koral_timer_push_locked(__koral_Waiter* w, uint64_t deadline_ms) {
    // Always wake the timer thread: it may be sleeping on an empty heap (or
    // on a later deadline), and a push it never sees is a wait that hangs
    // forever. Waking under the lock is legal (the CV re-checks on wake), and
    // keeping it HERE means no future push site can forget it (bug class 7's
    // cousin -- three timed waits in P1a did).
    __koral_wp_signal(&g_timer_sync);
    w->refs++;  // heap entry owns a ref until it fires
    if (g_timer_count == g_timer_cap) {
        uint32_t ncap = (g_timer_cap == 0) ? 64 : g_timer_cap * 2;
        KoralTimerEntry* nh = (KoralTimerEntry*)realloc(
            g_timer_heap, (size_t)ncap * sizeof(KoralTimerEntry));
        if (nh == NULL) {
            __koral_panic_print("oom", NULL);
        }
        g_timer_heap = nh;
        g_timer_cap = ncap;
    }
    uint32_t i = g_timer_count++;
    while (i > 0) {
        uint32_t parent = (i - 1) / 2;
        if (g_timer_heap[parent].deadline_ms <= deadline_ms) {
            break;
        }
        g_timer_heap[i] = g_timer_heap[parent];
        i = parent;
    }
    g_timer_heap[i].deadline_ms = deadline_ms;
    g_timer_heap[i].w = w;
}

void __koral_timer_push(__koral_Waiter* waiter, uint64_t deadline_ms) {
    __koral_wp_lock(&g_timer_sync);
    __koral_timer_push_locked(waiter, deadline_ms);
    __koral_wp_unlock(&g_timer_sync);
}

static __koral_Waiter* __koral_timer_pop_locked(uint64_t now_ms) {
    if (g_timer_count == 0 || g_timer_heap[0].deadline_ms > now_ms) {
        return NULL;
    }
    __koral_Waiter* w = g_timer_heap[0].w;
    KoralTimerEntry last = g_timer_heap[--g_timer_count];
    if (g_timer_count > 0) {
        uint32_t i = 0;
        for (;;) {
            uint32_t l = 2 * i + 1, r = l + 1, m = i;
            if (l < g_timer_count && g_timer_heap[l].deadline_ms < last.deadline_ms) m = l;
            if (r < g_timer_count && g_timer_heap[r].deadline_ms < g_timer_heap[m].deadline_ms) m = r;
            if (m == i) break;
            g_timer_heap[i] = g_timer_heap[m];
            i = m;
        }
        g_timer_heap[i] = last;
    }
    return w;
}

// Claim a waiter's outcome: 1 = this call woke it, 0 = already claimed.
int32_t __koral_waiter_claim_locked(__koral_Waiter* w, uint32_t outcome) {
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&w->outcome, &expected, outcome, 0,
                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
               ? 1
               : 0;
}

// --- per-group run queue + park / unpark (switch-out protocol above) ----------

static void __koral_rq_push_locked(__koral_Group* g, __koral_VtCtx* vt) {
    if (vt->in_runqueue) {
        return;
    }
    vt->in_runqueue = 1;
    vt->rq_next = NULL;
    if (g->rq_tail != NULL) {
        g->rq_tail->rq_next = vt;
    } else {
        g->rq_head = vt;
    }
    g->rq_tail = vt;
    g->rq_count++;
}

// Issue 9: IO-ready parkers jump the main queue.
static void __koral_ioq_push_locked(__koral_Group* g, __koral_VtCtx* vt) {
    if (vt->in_runqueue) {
        return;
    }
    vt->in_runqueue = 1;
    vt->rq_next = NULL;
    if (g->ioq_tail != NULL) {
        g->ioq_tail->rq_next = vt;
    } else {
        g->ioq_head = vt;
    }
    g->ioq_tail = vt;
    g->ioq_count++;
}

// Dispatch policy (issue 9): the IO slot wins, but only
// KORAL_IO_RUN_BUDGET times in a row -- then a normal body runs if one is
// ready, so a hot IO stream cannot starve the CPU queue (and vice versa: the
// slot always wins the next round).
static __koral_VtCtx* __koral_rq_pop_locked(__koral_Group* g) {
    __koral_VtCtx* vt = NULL;
    if (g->ioq_count > 0 && g->io_run_streak < KORAL_IO_RUN_BUDGET) {
        vt = g->ioq_head;
    } else if (g->rq_count > 0) {
        vt = g->rq_head;
    } else if (g->ioq_count > 0) {
        vt = g->ioq_head;
    }
    if (vt == NULL) {
        return NULL;
    }
    if (vt == g->ioq_head) {
        g->ioq_head = vt->rq_next;
        if (g->ioq_head == NULL) {
            g->ioq_tail = NULL;
        }
        g->ioq_count--;
        g->io_run_streak++;
    } else {
        g->rq_head = vt->rq_next;
        if (g->rq_head == NULL) {
            g->rq_tail = NULL;
        }
        g->rq_count--;
        g->io_run_streak = 0;
    }
    vt->rq_next = NULL;
    vt->in_runqueue = 0;
    return vt;
}

// Notify: fold NOTIFIED into the park word. Exactly one side runs the
// enqueue -- the CAS that flips a PARKED body to RUNNING (issue 5: no global
// lock; the push takes only the body's HOME group lock, and a bound carrier
// gets a signal on its OWN condvar -- issue 7, never a broadcast).
static void __koral_vt_unpark_inner(__koral_VtCtx* vt, int from_io) {
    if (__atomic_load_n(&vt->finished, __ATOMIC_ACQUIRE)) {
        return;  // a completed context must never re-enter the run queue
                 // (its stack is on the way to being freed)
    }
    uint32_t bits = (uint32_t)(KORAL_PARK_NOTIFIED |
                              (from_io ? KORAL_PARK_NOTIFIED_IO : 0));
    uint32_t old = __atomic_fetch_or(&vt->park_state, bits, __ATOMIC_ACQ_REL);
    if ((old & KORAL_PARK_PHASE_MASK) != KORAL_PARK_PARKED) {
        return;  // running/parking: the body or its finalizer consumes the bit
    }
    // Fully parked: the single CAS winner makes it runnable. The expected
    // word carries the exact bits this wake set, so a racing plain/IO pair
    // cannot both win (the loser sees a mismatched word).
    uint32_t expect = (uint32_t)(KORAL_PARK_PARKED) | bits;
    if (!__atomic_compare_exchange_n(&vt->park_state, &expect,
                                     KORAL_PARK_RUNNING, 0, __ATOMIC_ACQ_REL,
                                     __ATOMIC_ACQUIRE)) {
        return;  // a concurrent finalizer/unpark won the duty
    }
    __koral_Group* home = (__koral_Group*)vt->home;
    if (home != NULL) {
        __koral_group_lock(home);
        if (from_io) {
            __koral_ioq_push_locked(home, vt);  // issue 9: jump the queue
        } else {
            __koral_rq_push_locked(home, vt);
        }
        // Kick exactly the home thread. A group that owns a poller is blocked
        // in the kernel wait, not in this condvar; post to both so the older
        // condvar-only path and the new event-driven path stay equivalent.
        __koral_group_poller_kick(home);
        __koral_wp_signal(&home->sync);
        __koral_group_unlock(home);
        return;
    }
    // Bound carrier (foreign entry): wake the carrier waiting on its own
    // condvar (issue 7 -- one condvar per bound carrier, no broadcast).
    if (vt->park_sync != NULL) {
        KoralWaitPair* ps = (KoralWaitPair*)vt->park_sync;
        __koral_wp_lock(ps);
        __koral_wp_signal(ps);
        __koral_wp_unlock(ps);
    }
}

static void __koral_vt_unpark(__koral_VtCtx* vt) {
    __koral_vt_unpark_inner(vt, 0);
}

// Issue 9: the net reactor's readiness path -- parks woken by IO go to the
// group's priority slot instead of the tail of the run queue.
void __koral_vt_unpark_io(__koral_VtCtx* vt) {
    __koral_vt_unpark_inner(vt, 1);
}

// Finalizer: runs on the body's home thread right after swap_to(ctx) returned
// (the register state is fully saved, so the context can be enqueued safely).
// The push target is the same group -- the loop calling this is the queue's
// only consumer and picks it up next iteration, no kick needed.
static void __koral_vt_finalize_out(__koral_VtCtx* vt) {
    if (__atomic_load_n(&vt->finished, __ATOMIC_ACQUIRE)) {
        return;  // completed: never enqueue again
    }
    uint32_t old = __atomic_exchange_n(&vt->park_state, KORAL_PARK_PARKED,
                                       __ATOMIC_ACQ_REL);
    if ((old & KORAL_PARK_NOTIFIED) == 0) {
        return;  // fully parked
    }
    __atomic_store_n(&vt->park_state, KORAL_PARK_RUNNING, __ATOMIC_RELEASE);
    __koral_Group* home = (__koral_Group*)vt->home;
    if (home != NULL) {
        __koral_group_lock(home);
        if ((old & KORAL_PARK_NOTIFIED_IO) != 0) {
            __koral_ioq_push_locked(home, vt);
        } else {
            __koral_rq_push_locked(home, vt);
        }
        __koral_group_unlock(home);
    }
}

// Park the current body by switching to its carrier's loop. Returns 0 when a
// notification was already pending (consume + re-check, no switch happened).
static int __koral_vt_park_switch(__koral_VtCtx* self) {
    uint32_t old = __atomic_exchange_n(&self->park_state, KORAL_PARK_PARKING,
                                       __ATOMIC_ACQ_REL);
    if ((old & KORAL_PARK_NOTIFIED) != 0) {
        __atomic_store_n(&self->park_state, KORAL_PARK_RUNNING,
                         __ATOMIC_RELEASE);
        return 0;
    }
    __koral_vt_swap_to(__koral_vt_worker_ctx());
    return 1;
}

__koral_VtCtx* __koral_vt_ensure_bound(void);  // fwd
static void __koral_sched_ensure(void);        // fwd (timer on demand)

// Bound-carrier wait face (issue 7): lazily build the carrier's own
// mutex+cond pair. The 100ms re-check remains the truth (a lost wake
// degrades to a short delay); the condvar signal makes it prompt.
static KoralWaitPair* __koral_park_sync_for(__koral_VtCtx* self) {
    if (self->park_sync == NULL) {
        KoralWaitPair* ps = (KoralWaitPair*)calloc(1, sizeof(KoralWaitPair));
        if (ps == NULL) {
            __koral_panic_print("oom", NULL);
        }
        __koral_wp_init(ps);
        self->park_sync = ps;
    }
    return (KoralWaitPair*)self->park_sync;
}

static KoralCancelState* __koral_waiter_take_cancellation(__koral_Waiter* w) {
    KoralCancelState* state =
        (KoralCancelState*)__atomic_exchange_n(
            &w->cancellation_state, NULL, __ATOMIC_ACQ_REL);
    __atomic_store_n(&w->cancellation_deadline_ms, 0, __ATOMIC_RELEASE);
    if (state != NULL) {
        __koral_lock_acquire(&state->lock);
        if (state->waiter == w) {
            state->waiter = NULL;
            __koral_waiter_unref(w);
        }
        __koral_lock_release(&state->lock);
        __atomic_fetch_sub(&g_active_cancellation_waiters, 1,
                           __ATOMIC_ACQ_REL);
    }
    return state;
}

static void __koral_waiter_clear_cancellation(__koral_Waiter* w) {
    KoralCancelState* state = __koral_waiter_take_cancellation(w);
    if (state != NULL) {
        __koral_cancel_release((uint8_t*)state);
    }
}

static int __koral_waiter_check_cancellation(__koral_Waiter* w) {
    __koral_VtCtx* current = g_vt_current;
    if (current == NULL || current->cancellation == NULL) {
        return 0;
    }
    KoralCancelState* state = (KoralCancelState*)current->cancellation;
    if (__koral_cancel_reason_inner(state) != 0) {
        __koral_waiter_claim_locked(w, 4);
        return 1;
    }
    KoralCancelState* attached =
        (KoralCancelState*)__atomic_load_n(
            &w->cancellation_state, __ATOMIC_ACQUIRE);
    if (attached == NULL) {
        __koral_cancel_retain((uint8_t*)state);
        __koral_lock_acquire(&state->lock);
        void* expected = NULL;
        if (__atomic_compare_exchange_n(
                &w->cancellation_state, &expected, state, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            state->waiter = w;
            __atomic_fetch_add(&w->refs, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_active_cancellation_waiters, 1,
                               __ATOMIC_ACQ_REL);
        }
        __koral_lock_release(&state->lock);
        if ((KoralCancelState*)expected != NULL &&
            (KoralCancelState*)expected != state) {
            __koral_cancel_release((uint8_t*)state);
            return 0;
        }
        if ((KoralCancelState*)expected == NULL) {
            attached = state;
        } else {
            __koral_cancel_release((uint8_t*)state);
            attached = (KoralCancelState*)expected;
        }
    }
    if (attached != state) {
        return 0;
    }
    if (__koral_cancel_reason_inner(state) != 0) {
        __koral_waiter_claim_locked(w, 4);
        return 1;
    }
    uint64_t deadline = __koral_cancel_deadline_inner(state);
    if (deadline == UINT64_MAX) {
        return 0;
    }
    uint64_t previous =
        __atomic_load_n(&w->cancellation_deadline_ms, __ATOMIC_ACQUIRE);
    if (previous != 0 && deadline >= previous) {
        return 0;
    }
    __atomic_store_n(&w->cancellation_deadline_ms, deadline, __ATOMIC_RELEASE);
    __koral_timer_push(w, deadline);
    return 0;
}

static void __koral_waiter_schedule_cancellation(
    __koral_Waiter* waiter, uint64_t deadline) {
    uint64_t previous = __atomic_load_n(
        &waiter->cancellation_deadline_ms, __ATOMIC_ACQUIRE);
    if (previous != 0 && deadline >= previous) {
        return;
    }
    __atomic_store_n(&waiter->cancellation_deadline_ms, deadline,
                     __ATOMIC_RELEASE);
    __koral_timer_push(waiter, deadline);
}

int32_t __koral_cancel_active_waiter_count(void) {
    return (int32_t)__atomic_load_n(&g_active_cancellation_waiters,
                                    __ATOMIC_ACQUIRE);
}

// Wait until the waiter's outcome is claimed. The claim itself is a pure
// CAS (issue 5); the park word's NOTIFIED bit closes the check-then-sleep
// gap, so no lock spans the decision.
void __koral_waiter_wait_claimed(__koral_Waiter* w) {
    // Every park-based wait needs the timer thread for timed waits -- start
    // it lazily (bug class 7: a sleep-only program never spawns).
    __koral_sched_ensure();
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    if (self->home == NULL) {
        // Foreign/ad-hoc entry: this thread runs no group loop, so the
        // carrier blocks on its own condvar with a bounded re-check.
        KoralWaitPair* ps = __koral_park_sync_for(self);
        for (;;) {
            if (__atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE) != 0) {
                __koral_waiter_clear_cancellation(w);
                return;
            }
            if (w->cancellable && __koral_waiter_check_cancellation(w)) {
                __koral_waiter_clear_cancellation(w);
                return;
            }
            uint32_t old = __atomic_exchange_n(&self->park_state,
                                               KORAL_PARK_PARKED,
                                               __ATOMIC_ACQ_REL);
            if ((old & KORAL_PARK_NOTIFIED) != 0) {
                __atomic_store_n(&self->park_state, KORAL_PARK_RUNNING,
                                 __ATOMIC_RELEASE);
                continue;
            }
            __koral_wp_lock(ps);
            if (__atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE) == 0 &&
                (__atomic_load_n(&self->park_state, __ATOMIC_ACQUIRE) &
                 KORAL_PARK_PHASE_MASK) == KORAL_PARK_PARKED) {
                __koral_wp_timedwait(ps, 100);
            }
            __koral_wp_unlock(ps);
            // Left the wait: claim ownership of the park word again.
            uint32_t expect = KORAL_PARK_PARKED;
            if (__atomic_compare_exchange_n(&self->park_state, &expect,
                                            KORAL_PARK_RUNNING, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                // still ours
            } else {
                __atomic_store_n(&self->park_state, KORAL_PARK_RUNNING,
                                 __ATOMIC_RELEASE);
            }
        }
    }
    // Group body: park by swapping to this thread's loop -- the loop runs
    // siblings and swaps back when the claim lands.
    for (;;) {
        if (__atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE) != 0) {
            __koral_waiter_clear_cancellation(w);
            return;
        }
        if (w->cancellable && __koral_waiter_check_cancellation(w)) {
            __koral_waiter_clear_cancellation(w);
            return;
        }
        if (!__koral_vt_park_switch(self)) {
            continue;  // notified before the switch: re-check the outcome
        }
    }
}

// Lazily bind a BOUND context to threads that enter without one (OS-thread
// entries, foreign entries): identity unification -- everything that touches
// a blocking primitive IS a virtual thread.
__koral_VtCtx* __koral_vt_ensure_bound(void) {
    if (g_vt_current != NULL) {
        return g_vt_current;
    }
    static _Thread_local __koral_VtCtx tls_bound;
    memset(&tls_bound, 0, sizeof(tls_bound));
    tls_bound.kind = KORAL_VT_BOUND;
#if defined(KORAL_TSAN_FIBERS)
    // A bound body runs on its carrier's native stack = the default fiber.
    tls_bound.sanitizer_fiber = __tsan_get_current_fiber();
#endif
    tls_bound.id = __koral_next_entity_id();  // atomic counter, no lock
    g_vt_current = &tls_bound;
    return &tls_bound;
}

// --- timer thread --------------------------------------------------------------

static void __koral_timer_thread_main(void) {
    __koral_wp_lock(&g_timer_sync);
    for (;;) {
        uint64_t now = __koral_now_ms();
        __koral_Waiter* due = __koral_timer_pop_locked(now);
        if (due != NULL) {
            // Claim + unpark OUTSIDE the timer lock (unpark takes the target
            // group's own lock; timer -> group is the only lock order).
            __koral_wp_unlock(&g_timer_sync);
            __koral_VtCtx* vt = due->vt;
            uint64_t cancel_deadline =
                __atomic_load_n(&due->cancellation_deadline_ms,
                                __ATOMIC_ACQUIRE);
            KoralCancelState* cancellation =
                __koral_waiter_take_cancellation(due);
            KoralCancelState* cancellation_source = NULL;
            uint64_t source_deadline = 0;
            if (cancellation != NULL && cancel_deadline != 0) {
                cancellation_source =
                    __koral_cancel_deadline_source_inner(
                        cancellation, &source_deadline);
            }
            int32_t deadline_exceeded =
                cancellation_source != NULL &&
                source_deadline != 0 && now >= source_deadline;
            uint32_t outcome = deadline_exceeded ? 4 : 2;
            int32_t claimed = __koral_waiter_claim_locked(due, outcome);
            if (claimed && deadline_exceeded) {
                __koral_cancel_request_inner(cancellation_source, 2);
            }
            if (cancellation != NULL) {
                __koral_cancel_release((uint8_t*)cancellation);
            }
            __koral_waiter_unref(due);  // heap ref
            if (claimed) {
                __koral_vt_unpark(vt);
            }
            __koral_wp_lock(&g_timer_sync);
            continue;
        }
        if (g_timer_count == 0) {
            __koral_wp_wait(&g_timer_sync);
        } else {
            uint64_t d = g_timer_heap[0].deadline_ms - now;
            if (d == 0) {
                d = 1;
            }
            __koral_wp_timedwait(&g_timer_sync, d);
        }
    }
    __koral_wp_unlock(&g_timer_sync);
}

static void __koral_timer_thread_trampoline(void) {
    __koral_timer_thread_main();
}

// --- thread groups + the group loop (2026-12-03 model) ------------------------

// The group's scheduler loop: runs on the group's own thread. Pops runnable
// bodies, swaps each in, re-queues or retires them. Exits when the group
// drains (mode 0: parallel threads) or when the entry body completes (mode 1:
// the process main -- its return is the hard cutoff, siblings die with the
// process).
static void __koral_group_loop(__koral_Group* g, __koral_VtCtx* entry,
                               int32_t until_entry_done) {
    (void)__koral_vt_worker_ctx();  // publish this carrier's identity
    for (;;) {
        __koral_group_lock(g);
        while (g->rq_count == 0 && g->ioq_count == 0) {
            if (until_entry_done &&
                __atomic_load_n(&entry->finished, __ATOMIC_ACQUIRE) != 0) {
                __koral_group_unlock(g);
                return;
            }
            if (!until_entry_done && g->live == 0) {
                __koral_group_unlock(g);
                return;
            }
            void* poller = __atomic_load_n(&g->poller, __ATOMIC_ACQUIRE);
            if (poller != NULL) {
                // The group's wake descriptor is persistent, so dropping the
                // group lock before the kernel wait cannot lose an unpark:
                // the event remains queued and the next wait returns it.
                __koral_group_unlock(g);
                __koral_group_poller_wait(g);
                __koral_group_lock(g);
                continue;
            }
            __koral_wp_wait(&g->sync);
        }
        if (__atomic_load_n(&g->poller, __ATOMIC_ACQUIRE) != NULL &&
            (g->rq_count != 0 || g->ioq_count != 0)) {
            // Yield-only/cooperative loops may keep the run queue non-empty
            // forever. Drain already-ready native events between dispatches
            // so a blocked socket/pipe/process body cannot depend on another
            // body becoming fully parked.
            __koral_group_unlock(g);
            __koral_group_poller_poll(g);
            __koral_group_lock(g);
        }
        __koral_VtCtx* vt = __koral_rq_pop_locked(g);
        if (vt != NULL) {
            // Observability (issue 15): every dispatch refreshes the stall
            // clock and clears the one-shot report flag for this episode.
            g->current = vt;
            g->last_dispatch_ms = __koral_now_ms();
            g->stall_reported = 0;
        }
        __koral_group_unlock(g);
        if (vt == NULL) {
            continue;
        }
        __koral_vt_swap_to(vt);       // returns when vt parks or finishes
        // Snapshot THIS segment's outcome before the finalizer below runs: the
        // finalizer may re-enqueue the context (yield/park cycles do), and a
        // whole new segment -- up to finish + publish -- could complete before
        // this loop reaches the check. Reading vt->finished there observes the
        // LATER segment and publishes twice (bug class 9: the double free).
        // The snapshot is race-free: at swap-return the context is neither
        // queued nor running anywhere.
        uint32_t did_finish = __atomic_load_n(&vt->finished, __ATOMIC_ACQUIRE);
        __koral_vt_finalize_out(vt);  // enqueue-if-notified / mark parked
        __koral_group_lock(g);
        g->current = NULL;
        if (did_finish) {
            g->live--;
            __koral_group_body_remove(g, vt);
        }
        __koral_group_unlock(g);
        if (did_finish && vt->completion != NULL) {
            // Runtime-owned context: wake joiners and free the stack
            // (safe -- the switch-out completed above).
            __koral_thread_publish_finished(
                (KoralThreadHandle*)vt->completion);
        } else if (did_finish && vt->detached) {
            __koral_vt_ctx_destroy(vt);
            free(vt);
        }
    }
}

static void __koral_sched_ensure(void) {
    if (__atomic_load_n(&g_timer_thread_started, __ATOMIC_ACQUIRE) != 0) {
        return;
    }
    __koral_wp_lock(&g_timer_sync);
    if (__atomic_load_n(&g_timer_thread_started, __ATOMIC_RELAXED) == 0) {
        // The scheduler's timer service is started lazily: a program that only
        // sleeps still needs it (bug class 7).
        struct __koral_Closure c;
        c.fn = (void*)__koral_timer_thread_trampoline;
        c.env = NULL;
        c.drop = NULL;
        uint8_t* handle = NULL;
        uint64_t tid = 0;
        if (__koral_spawn_parallel(&handle, &tid, c, 0) == 0) {
            __atomic_store_n(&g_timer_thread_started, 1u, __ATOMIC_RELEASE);
            __koral_thread_detach(handle);
        }
    }
    __koral_wp_unlock(&g_timer_sync);
}

// ============================================================================
// Observability: group/body dump + stall watchdog (issue 15, 2026-12-05)
// ============================================================================
// A group whose run queue is non-empty but whose loop has not dispatched for
// KORAL_STALL_REPORT_MS is starving its siblings (cooperative scheduling: one
// unyielding body blocks the queue). A watchdog service thread samples the
// registry and reports exactly that shape once per stall episode; the same
// snapshot machinery serves __koral_dump_state, the manual full dump.
// Reporting NEVER prints under the scheduler lock (stderr can block on a
// pipe): state is snapshotted under the lock, formatted after release.

static __koral_Group* g_group_registry = NULL;
static uint32_t g_watchdog_started = 0;
static uint64_t g_stall_threshold_ms = 5000;  // KORAL_STALL_REPORT_MS; 0 = off

typedef struct {
    uint64_t id;
    uint32_t kind;
    uint32_t park_state;
    uint32_t in_runqueue;
    int is_current;
    char name[64];
} KoralBodySnap;

typedef struct {
    uint64_t id;
    int32_t live;
    uint32_t rq_count;
    uint64_t last_dispatch_ms;
    KoralBodySnap* bodies;
    int body_count;
} KoralGroupSnap;

static void __koral_group_register(__koral_Group* g) {

    __koral_wp_lock(&g_reg_sync);
    static uint64_t g_next_group_id = 1;
    g->id = g_next_group_id++;
    g->last_dispatch_ms = __koral_now_ms();
    g->reg_next = g_group_registry;
    g_group_registry = g;
    __koral_wp_unlock(&g_reg_sync);
    __koral_watchdog_ensure();  // service starts with the first group
}

static void __koral_group_unregister(__koral_Group* g) {
    __koral_group_poller_destroy(g);
    __koral_stack_slabs_flush(g);
    __koral_wp_lock(&g_reg_sync);
    __koral_Group** slot = &g_group_registry;
    while (*slot != NULL) {
        if (*slot == g) {
            *slot = g->reg_next;
            break;
        }
        slot = &(*slot)->reg_next;
    }
    __koral_wp_unlock(&g_reg_sync);
}

static void __koral_group_body_add(__koral_Group* g, __koral_VtCtx* vt) {
    vt->group_prev = NULL;
    vt->group_next = g->bodies_head;
    if (g->bodies_head != NULL) {
        g->bodies_head->group_prev = vt;
    }
    g->bodies_head = vt;
}

static void __koral_group_body_remove(__koral_Group* g, __koral_VtCtx* vt) {
    if (vt->group_prev != NULL) {
        vt->group_prev->group_next = vt->group_next;
    } else {
        g->bodies_head = vt->group_next;
    }
    if (vt->group_next != NULL) {
        vt->group_next->group_prev = vt->group_prev;
    }
    vt->group_prev = NULL;
    vt->group_next = NULL;
}

// Snapshot the whole registry under the lock; the caller frees.
static KoralGroupSnap* __koral_snapshot_groups_locked(int* out_count) {
    int n = 0;
    for (__koral_Group* g = g_group_registry; g != NULL; g = g->reg_next) n++;
    if (n == 0) {
        *out_count = 0;
        return NULL;
    }
    KoralGroupSnap* snaps =
        (KoralGroupSnap*)calloc((size_t)n, sizeof(KoralGroupSnap));
    if (snaps == NULL) {
        *out_count = 0;
        return NULL;
    }
    int i = 0;
    for (__koral_Group* g = g_group_registry; g != NULL; g = g->reg_next) {
        KoralGroupSnap* s = &snaps[i++];
        s->id = g->id;
        __koral_group_lock(g);
        s->live = g->live;
        s->rq_count = g->rq_count + g->ioq_count;  // both queues are runnable
        s->last_dispatch_ms = g->last_dispatch_ms;
        int cap = (g->live > 0) ? g->live : 1;
        __koral_group_unlock(g);
        s->bodies = (KoralBodySnap*)calloc((size_t)cap, sizeof(KoralBodySnap));
        if (s->bodies == NULL) continue;
        __koral_group_lock(g);
        int bi = 0;
        for (__koral_VtCtx* vt = g->bodies_head; vt != NULL;
             vt = vt->group_next) {
            if (bi >= cap) break;
            KoralBodySnap* b = &s->bodies[bi++];
            b->id = vt->id;
            b->kind = vt->kind;
            b->park_state = __atomic_load_n(&vt->park_state, __ATOMIC_ACQUIRE);
            b->in_runqueue = vt->in_runqueue;
            b->is_current = (vt == g->current);
            for (int k = 0; k < 63; k++) {
                b->name[k] = vt->name[k];
            }
            b->name[63] = '\0';
        }
        s->body_count = bi;
        __koral_group_unlock(g);
    }
    *out_count = n;
    return snaps;
}

static const char* __koral_park_label(uint32_t p) {
    if (p == 1) return "parking";
    if (p == 2) return "parked";
    return "running";
}

static const char* __koral_kind_label(uint32_t k) {
    if (k == 0) return "worker";
    if (k == 2) return "bound";
    return "pooled";
}

static void __koral_free_snaps(KoralGroupSnap* snaps, int n) {
    for (int i = 0; i < n; i++) {
        free(snaps[i].bodies);
    }
    free(snaps);
}

void __koral_dump_state(void) {
    __koral_wp_lock(&g_reg_sync);
    int n = 0;
    KoralGroupSnap* snaps = __koral_snapshot_groups_locked(&n);
    __koral_wp_unlock(&g_reg_sync);
    fprintf(stderr, "[koral-dump] groups=%d\n", n);
    for (int i = 0; i < n; i++) {
        KoralGroupSnap* s = &snaps[i];
        uint64_t now = __koral_now_ms();
        uint64_t age = (now > s->last_dispatch_ms) ? now - s->last_dispatch_ms : 0;
        fprintf(stderr, "[koral-dump] group %llu live=%d queued=%u last_dispatch_age_ms=%llu\n",
                (unsigned long long)s->id, (int)s->live, (unsigned)s->rq_count,
                (unsigned long long)age);
        for (int bi = 0; bi < s->body_count; bi++) {
            KoralBodySnap* b = &s->bodies[bi];
            const char* where = b->is_current ? "running"
                              : (b->in_runqueue ? "queued" : "parked");
            fprintf(stderr,
                    "[koral-dump]   body id=%llu kind=%s park=%s name=\"%s\" [%s]\n",
                    (unsigned long long)b->id, __koral_kind_label(b->kind),
                    __koral_park_label(b->park_state), b->name, where);
        }
    }
    __koral_free_snaps(snaps, n);
}

// One stall report: the group, how long the queue has waited, and who is in
// it. Greppable prefix "Koral stall watchdog:" (the runtime pins assert it).
static void __koral_report_stall(KoralGroupSnap* s, uint64_t now) {
    uint64_t age = (now > s->last_dispatch_ms) ? now - s->last_dispatch_ms : 0;
    fprintf(stderr,
            "Koral stall watchdog: group %llu has %u runnable bodies but no dispatch for %llums\n",
            (unsigned long long)s->id, (unsigned)s->rq_count,
            (unsigned long long)age);
    for (int bi = 0; bi < s->body_count; bi++) {
        KoralBodySnap* b = &s->bodies[bi];
        if (b->is_current) {
            fprintf(stderr,
                    "Koral stall watchdog:   running: id=%llu kind=%s name=\"%s\"\n",
                    (unsigned long long)b->id, __koral_kind_label(b->kind),
                    b->name);
        }
    }
    for (int bi = 0; bi < s->body_count; bi++) {
        KoralBodySnap* b = &s->bodies[bi];
        if (b->in_runqueue && !b->is_current) {
            fprintf(stderr,
                    "Koral stall watchdog:   queued: id=%llu kind=%s name=\"%s\"\n",
                    (unsigned long long)b->id, __koral_kind_label(b->kind),
                    b->name);
        }
    }
}

static void __koral_os_sleep_ms(uint64_t ms) {
#if defined(_WIN32) || defined(_WIN64)
    Sleep((DWORD)((ms > 0x7FFFFFFFULL) ? 0x7FFFFFFFUL : ms));
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000L);
    while (nanosleep(&ts, &ts) != 0) {
    }
#endif
}

static void __koral_watchdog_main(void) {
    for (;;) {
        __koral_os_sleep_ms(50);
        uint64_t threshold =
            __atomic_load_n(&g_stall_threshold_ms, __ATOMIC_RELAXED);
        if (threshold == 0) {
            continue;
        }
        if (threshold < 50) {
            threshold = 50;  // never faster than the tick
        }
        uint64_t now = __koral_now_ms();
        __koral_wp_lock(&g_reg_sync);
        int n = 0;
        KoralGroupSnap* snaps = __koral_snapshot_groups_locked(&n);
        // Claim the one-shot report duty per episode; anything that does not
        // qualify has its rq_count zeroed so the print loop below is exact.
        for (int i = 0; i < n; i++) {
            int qualifies =
                (snaps[i].rq_count > 0 && snaps[i].last_dispatch_ms != 0 &&
                 now > snaps[i].last_dispatch_ms &&
                 now - snaps[i].last_dispatch_ms >= threshold);
            if (!qualifies) {
                snaps[i].rq_count = 0;
                continue;
            }
            int claimed = 0;
            for (__koral_Group* g = g_group_registry; g != NULL;
                 g = g->reg_next) {
                if (g->id == snaps[i].id) {
                    __koral_group_lock(g);
                    if (g->stall_reported) {
                        snaps[i].rq_count = 0;  // already reported this episode
                    } else {
                        g->stall_reported = 1;
                        claimed = 1;
                    }
                    __koral_group_unlock(g);
                    break;
                }
            }
            if (!claimed) {
                snaps[i].rq_count = 0;
            }
        }
        __koral_wp_unlock(&g_reg_sync);
        for (int i = 0; i < n; i++) {
            if (snaps[i].rq_count > 0) {
                __koral_report_stall(&snaps[i], now);
            }
        }
        // Dispatch clears the episode: re-check under a fresh snapshot is the
        // loop's own bookkeeping (stall_reported cleared at each pop).
        __koral_free_snaps(snaps, n);
    }
}

static void __koral_watchdog_trampoline(void* unused) {
    (void)unused;
    __koral_watchdog_main();
}

static void __koral_watchdog_ensure(void) {
    const char* env = getenv("KORAL_STALL_REPORT_MS");
    if (env != NULL) {
        char* end = NULL;
        unsigned long long v = strtoull(env, &end, 10);
        if (end != env) {
            __atomic_store_n(&g_stall_threshold_ms, (uint64_t)v,
                             __ATOMIC_RELAXED);
        }
    }
    if (__atomic_load_n(&g_stall_threshold_ms, __ATOMIC_RELAXED) == 0) {
        return;  // observation disabled
    }

    __koral_wp_lock(&g_reg_sync);
    if (g_watchdog_started == 0) {
        struct __koral_Closure c;
        c.fn = (void*)__koral_watchdog_trampoline;
        c.env = NULL;
        c.drop = NULL;
        uint8_t* handle = NULL;
        uint64_t tid = 0;
        if (__koral_spawn_parallel(&handle, &tid, c, 0) == 0) {
            g_watchdog_started = 1;
            __koral_thread_detach(handle);
        }
    }
    __koral_wp_unlock(&g_reg_sync);
}

// --- public scheduler API ------------------------------------------------------

// Create a body on its own policy stack and enqueue it into the CURRENT
// thread's group (Task.concurrent's runtime face). Bodies never migrate: the
// home group is fixed at creation. The caller must be a group body -- a
// foreign/ad-hoc entry (no group loop on this thread) cannot host siblings.
int32_t __koral_vt_spawn(__koral_VtCtx* ctx, uint64_t stack_size,
                         void (*fn)(void*), void* arg) {
    if (g_group == NULL) {
        __koral_panic_print(
            "Task.concurrent: no thread group here (foreign entries spawn "
            "with Task.parallel)",
            NULL);
    }
    if (__koral_vt_ctx_create(ctx, stack_size, fn, arg) != 0) {
        return 1;
    }
    ctx->kind = KORAL_VT_POOLED;
    __koral_sched_ensure();
    __koral_group_lock(g_group);
    ctx->id = __koral_next_entity_id();
    ctx->home = g_group;
    g_group->live++;
    __koral_group_body_add(g_group, ctx);
    __koral_rq_push_locked(g_group, ctx);
    __koral_group_unlock(g_group);
    // No kick: the spawner IS this group's thread -- its loop picks the new
    // body up when the spawner next parks, yields or finishes.
    return 0;
}

void __koral_vt_yield_now(void) {
    __koral_VtCtx* self = g_vt_current;
    if (self != NULL && self->home != NULL) {
        // Yield = "notify self + park": the finalizer re-enqueues at the tail.
        __atomic_store_n(&self->park_state,
                         (uint32_t)(KORAL_PARK_PARKING | KORAL_PARK_NOTIFIED),
                         __ATOMIC_RELEASE);
        __koral_vt_swap_to(__koral_vt_worker_ctx());
        return;
    }
#if defined(_WIN32) || defined(_WIN64)
    SwitchToThread();
#else
    sched_yield();
#endif
}

void __koral_vt_sleep_ms(uint64_t ms) {
    if (ms == 0) {
        __koral_vt_yield_now();
        return;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 1);
    __koral_wp_lock(&g_timer_sync);
    __koral_timer_push_locked(w, __koral_now_ms() + ms);
    __koral_wp_unlock(&g_timer_sync);
    __koral_waiter_wait_claimed(w);
    __koral_waiter_unref(w);  // owner ref (atomic)
}

// ============================================================================
// Timer context management (std/async Timer, Ticker)
// ============================================================================
// Any number of concurrent sleepers may share one context. Reset cancels the
// whole generation before installing a replacement. Return contract unchanged:
// 0 = elapsed, 1 = cancelled.

typedef struct {
    volatile int cancelled;
    __koral_Waiter* sleepers;
    uint32_t refs;  // owner + std guards + in-flight sleeps
} KoralTimerContext;

// Sleepers hold a reference for the whole call: a destroy() racing an in-flight
// wait must never free the context out from under the sleeper (the std layer
// keeps this by contract; the runtime enforces it anyway -- one UAF class
// less).
static void __koral_timer_ctx_ref(KoralTimerContext* ctx) {
    __atomic_fetch_add(&ctx->refs, 1, __ATOMIC_RELAXED);
}

static void __koral_timer_ctx_unref(KoralTimerContext* ctx) {
    if (__atomic_fetch_add(&ctx->refs, -1, __ATOMIC_ACQ_REL) == 1) {
        free(ctx);
    }
}

void __koral_timer_context_retain(void* raw) {
    __koral_timer_ctx_ref((KoralTimerContext*)raw);
}

void __koral_timer_context_release(void* raw) {
    __koral_timer_ctx_unref((KoralTimerContext*)raw);
}

void* __koral_timer_context_create(void) {
    KoralTimerContext* ctx = (KoralTimerContext*)malloc(sizeof(KoralTimerContext));
    if (!ctx) return NULL;
    ctx->cancelled = 0;
    ctx->sleepers = NULL;
    ctx->refs = 1;
    return (void*)ctx;
}

void __koral_timer_context_cancel(void* raw) {
    KoralTimerContext* ctx = (KoralTimerContext*)raw;
    __atomic_store_n(&ctx->cancelled, 1, __ATOMIC_RELEASE);
    __koral_wp_lock(&g_timer_sync);
    __koral_Waiter* sleepers = ctx->sleepers;
    ctx->sleepers = NULL;
    for (__koral_Waiter* w = sleepers; w != NULL;
         w = w->context_next) {
        __atomic_fetch_add(&w->refs, 1, __ATOMIC_RELAXED);
    }
    __koral_wp_unlock(&g_timer_sync);
    while (sleepers != NULL) {
        __koral_Waiter* next = sleepers->context_next;
        sleepers->context_next = NULL;
        __koral_VtCtx* vt = sleepers->vt;
        if (__koral_waiter_claim_locked(sleepers, 1)) {
            __koral_vt_unpark(vt);
        }
        __koral_waiter_unref(sleepers);
        sleepers = next;
    }
}

void __koral_timer_context_destroy(void* raw) {
    KoralTimerContext* ctx = (KoralTimerContext*)raw;
    __koral_timer_context_cancel(raw);
    __koral_timer_ctx_unref(ctx);  // free only when no sleeper is in flight
}

int32_t __koral_timer_sleep(void* raw, int64_t secs, int64_t nanos) {
    KoralTimerContext* ctx = (KoralTimerContext*)raw;
    __koral_timer_ctx_ref(ctx);  // hold the context alive for the whole call
    if (__atomic_load_n(&ctx->cancelled, __ATOMIC_ACQUIRE)) {
        __koral_timer_ctx_unref(ctx);
        return 1;
    }
    uint64_t ms = (uint64_t)secs * 1000u + (uint64_t)(nanos / 1000000);
    if (nanos % 1000000 != 0) {
        ms += 1;  // round partial milliseconds up, never short-sleep
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 1);
    __koral_wp_lock(&g_timer_sync);
    if (ctx->cancelled) {
        __koral_waiter_unref(w);
        __koral_wp_unlock(&g_timer_sync);
        __koral_timer_ctx_unref(ctx);
        return 1;
    }
    w->context_next = ctx->sleepers;
    ctx->sleepers = w;
    __koral_timer_push_locked(w, __koral_now_ms() + ms);
    __koral_wp_unlock(&g_timer_sync);
    __koral_waiter_wait_claimed(w);
    uint32_t outcome = __atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE);
    __koral_wp_lock(&g_timer_sync);
    for (__koral_Waiter** slot = &ctx->sleepers; *slot != NULL;
         slot = &(*slot)->context_next) {
        if (*slot == w) {
            *slot = w->context_next;
            w->context_next = NULL;
            break;
        }
    }
    __koral_wp_unlock(&g_timer_sync);
    __koral_waiter_unref(w);  // owner ref (atomic)
    __koral_timer_ctx_unref(ctx);
    if (__koral_cancel_current_requested()) {
        return -1;
    }
    return (outcome == 1) ? 1 : 0;
}

// ============================================================================
// Sync primitives: Mutex, SharedMutex, Condvar (park-based)
// ============================================================================
// FFI surface and return contracts unchanged: Mutex is non-reentrant with
// try_lock; condvar wait_timeout reports 1 = woken before the deadline
// (possibly spurious), 0 = deadline passed; budget <= 0 never blocks and
// never releases the lock.

typedef struct {
    __koral_Waiter* head;
    __koral_Waiter* tail;
} KoralWQueue;

static void __koral_wq_push(KoralWQueue* q, __koral_Waiter* w) {
    __atomic_fetch_add(&w->refs, 1, __ATOMIC_RELAXED);  // queue ref until pop
    w->next = NULL;
    if (q->tail != NULL) {
        q->tail->next = w;
    } else {
        q->head = w;
    }
    q->tail = w;
}

static __koral_Waiter* __koral_wq_pop(KoralWQueue* q) {
    __koral_Waiter* w = q->head;
    if (w != NULL) {
        q->head = w->next;
        if (q->head == NULL) {
            q->tail = NULL;
        }
        w->next = NULL;
    }
    return w;
}

// Remove a specific node (a barging mutex waiter reclaims its own). Drops the
// queue ref on success. Returns 0 when the node is already gone (popped by an
// unlocker) -- the popper owns the queue ref then.
static int __koral_wq_remove(KoralWQueue* q, __koral_Waiter* w) {
    __koral_Waiter* prev = NULL;
    __koral_Waiter* cur = q->head;
    while (cur != NULL) {
        if (cur == w) {
            if (prev != NULL) {
                prev->next = cur->next;
            } else {
                q->head = cur->next;
            }
            if (q->tail == cur) {
                q->tail = prev;
            }
            cur->next = NULL;
            __koral_waiter_unref(cur);
            return 1;
        }
        prev = cur;
        cur = cur->next;
    }
    return 0;
}

enum {
    KORAL_REENTRANT_WAIT_BUCKETS = 64,
    KORAL_REENTRANT_STARVE_MS = 1,
};

typedef struct KoralReentrantWaitNode {
    struct KoralReentrantWaitNode* next;
    struct __koral_ReentrantLock* lock;
    __koral_Waiter* waiter;
} KoralReentrantWaitNode;

typedef struct {
    KoralReentrantWaitNode* head;
    KoralReentrantWaitNode* tail;
    struct __koral_Lock qlock;
} KoralReentrantWaitBucket;

static KoralReentrantWaitBucket
    g_reentrant_wait_buckets[KORAL_REENTRANT_WAIT_BUCKETS];

static KoralReentrantWaitBucket* __koral_reentrant_wait_bucket(
    struct __koral_ReentrantLock* lock) {
    uintptr_t key = (uintptr_t)lock;
    key >>= 3;
    key ^= key >> 17;
    key *= (uintptr_t)0x9e3779b97f4a7c15ull;
    return &g_reentrant_wait_buckets[
        key & (KORAL_REENTRANT_WAIT_BUCKETS - 1)];
}

static void __koral_reentrant_wait_push(
    KoralReentrantWaitBucket* bucket, KoralReentrantWaitNode* node) {
    node->next = NULL;
    if (bucket->tail != NULL) {
        bucket->tail->next = node;
    } else {
        bucket->head = node;
    }
    bucket->tail = node;
}

static KoralReentrantWaitNode* __koral_reentrant_wait_pop(
    KoralReentrantWaitBucket* bucket,
    struct __koral_ReentrantLock* lock) {
    KoralReentrantWaitNode* previous = NULL;
    KoralReentrantWaitNode* node = bucket->head;
    while (node != NULL) {
        if (node->lock == lock) {
            if (previous != NULL) {
                previous->next = node->next;
            } else {
                bucket->head = node->next;
            }
            if (bucket->tail == node) {
                bucket->tail = previous;
            }
            node->next = NULL;
            return node;
        }
        previous = node;
        node = node->next;
    }
    return NULL;
}

static int __koral_reentrant_wait_has(
    KoralReentrantWaitBucket* bucket,
    struct __koral_ReentrantLock* lock) {
    for (KoralReentrantWaitNode* node = bucket->head;
         node != NULL; node = node->next) {
        if (node->lock == lock) {
            return 1;
        }
    }
    return 0;
}

static void __koral_reentrant_lock_acquire_slow(
    struct __koral_ReentrantLock* lock, uint64_t tid) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* waiter = __koral_waiter_new(self, 0);
    waiter->cancellable = 0;
    KoralReentrantWaitNode node = {
        .next = NULL,
        .lock = lock,
        .waiter = waiter,
    };
    int queued = 0;

    for (;;) {
        uint32_t state =
            atomic_load_explicit(&lock->held, memory_order_acquire);
        if ((state & KORAL_REENTRANT_LOCK_HELD) == 0) {
            uint32_t expected = state;
            if (atomic_compare_exchange_strong_explicit(
                    &lock->held, &expected,
                    state | KORAL_REENTRANT_LOCK_HELD,
                    memory_order_acq_rel, memory_order_acquire)) {
                __koral_reentrant_lock_own(lock, tid);
                __koral_waiter_unref(waiter);
                return;
            }
            continue;
        }
        if (atomic_load_explicit(&lock->owner, memory_order_acquire) == tid) {
            lock->depth++;
            __koral_waiter_unref(waiter);
            return;
        }
        if (!queued) {
            KoralReentrantWaitBucket* bucket =
                __koral_reentrant_wait_bucket(lock);
            __koral_lock_acquire(&bucket->qlock);
            state = atomic_load_explicit(&lock->held, memory_order_acquire);
            if ((state & KORAL_REENTRANT_LOCK_HELD) == 0) {
                __koral_lock_release(&bucket->qlock);
                continue;
            }
            if ((state & KORAL_REENTRANT_LOCK_WAITERS) == 0) {
                uint32_t expected = state;
                if (!atomic_compare_exchange_strong_explicit(
                        &lock->held, &expected,
                        state | KORAL_REENTRANT_LOCK_WAITERS,
                        memory_order_release, memory_order_relaxed)) {
                    __koral_lock_release(&bucket->qlock);
                    continue;
                }
            }
            __koral_reentrant_wait_push(bucket, &node);
            queued = 1;
            __koral_lock_release(&bucket->qlock);
        }

        __koral_waiter_wait_claimed(waiter);
        uint32_t outcome =
            __atomic_load_n(&waiter->outcome, __ATOMIC_ACQUIRE);
        queued = 0;
        if (outcome == 1) {
            __koral_reentrant_lock_own(lock, tid);
            __koral_waiter_unref(waiter);
            return;
        }

        __koral_waiter_unref(waiter);
        waiter = __koral_waiter_new(self, 0);
        waiter->cancellable = 0;
        node.waiter = waiter;
        node.next = NULL;
    }
}

static void __koral_reentrant_lock_release_slow(
    struct __koral_ReentrantLock* lock, int lock_bit_was_cleared) {
    KoralReentrantWaitBucket* bucket =
        __koral_reentrant_wait_bucket(lock);
    __koral_lock_acquire(&bucket->qlock);
    KoralReentrantWaitNode* node =
        __koral_reentrant_wait_pop(bucket, lock);
    int has_more = __koral_reentrant_wait_has(bucket, lock);
    if (node == NULL) {
        if (lock_bit_was_cleared) {
            for (;;) {
                uint32_t current =
                    atomic_load_explicit(&lock->held, memory_order_relaxed);
                uint32_t desired =
                    current & ~((uint32_t)KORAL_REENTRANT_LOCK_WAITERS);
                if (atomic_compare_exchange_strong_explicit(
                        &lock->held, &current, desired,
                        memory_order_release, memory_order_relaxed)) {
                    break;
                }
            }
        } else {
            atomic_store_explicit(&lock->held, 0, memory_order_release);
        }
        __koral_lock_release(&bucket->qlock);
        return;
    }

    uint64_t now = __koral_now_ms();
    int handoff =
        now - node->waiter->enqueued_ms >= KORAL_REENTRANT_STARVE_MS;
    if (lock_bit_was_cleared) {
        for (;;) {
            uint32_t current =
                atomic_load_explicit(&lock->held, memory_order_acquire);
            int holder_exists =
                (current & KORAL_REENTRANT_LOCK_HELD) != 0;
            uint32_t next_state = 0;
            if (holder_exists) {
                next_state |= KORAL_REENTRANT_LOCK_HELD;
                handoff = 0;
            } else if (handoff) {
                next_state |= KORAL_REENTRANT_LOCK_HELD;
            }
            if (has_more) {
                next_state |= KORAL_REENTRANT_LOCK_WAITERS;
            }
            uint32_t expected = current;
            if (atomic_compare_exchange_strong_explicit(
                    &lock->held, &expected, next_state,
                    memory_order_acq_rel, memory_order_acquire)) {
                break;
            }
        }
    } else {
        uint32_t next_state = has_more
                                  ? KORAL_REENTRANT_LOCK_WAITERS
                                  : 0;
        if (handoff) {
            next_state |= KORAL_REENTRANT_LOCK_HELD;
        }
        atomic_store_explicit(
            &lock->held, next_state, memory_order_release);
    }
    __koral_lock_release(&bucket->qlock);

    __koral_Waiter* waiter = node->waiter;
    __koral_VtCtx* vt = waiter->vt;
    if (__koral_waiter_claim_locked(waiter, handoff ? 1u : 3u)) {
        __koral_vt_unpark(vt);
    }
}

typedef struct {
    uint32_t state;  // bit0 = held; bits 3+ = queued-waiter count (atomics)
    KoralWQueue q;
    struct __koral_Lock qlock;  // leaf micro-lock for the waiter queue
} KoralMutexImpl;

typedef struct {
    KoralWQueue q;
    struct __koral_Lock qlock;  // leaf micro-lock for the waiter queue (issue 5)
} KoralCondvarImpl;

// rwlock queue nodes carry a writer flag.
typedef struct __koral_RwNode {
    struct __koral_RwNode* next;
    __koral_Waiter* w;
    uint32_t is_writer;
} KoralRwNode;

typedef struct {
    int32_t state;  // >= 0 = reader count, -1 = writer held
    KoralRwNode* q_head;
    KoralRwNode* q_tail;
    struct __koral_Lock qlock;  // leaf micro-lock for the waiter queue (issue 5)
} KoralSharedMutexImpl;

// ============================================================================
// Mutex
// ============================================================================

void* __koral_mutex_create(void) {
    KoralMutexImpl* mi = (KoralMutexImpl*)malloc(sizeof(KoralMutexImpl));
    if (!mi) return NULL;
    mi->state = 0;
    mi->q.head = NULL;
    mi->q.tail = NULL;
    __koral_lock_init(&mi->qlock);
    return (void*)mi;
}

void __koral_mutex_destroy(void* mutex) {
    if (!mutex) return;
    free(mutex);
}

// Spin hint for the contended lock path (arm64 `yield` / x86 `pause`).
static inline void __koral_cpu_relax(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("pause" ::: "memory");
#endif
}

// Go's sync.Mutex shape (2026-12-05, issue 8). One atomic state word: bit0 =
// held, bits 3+ = queued-waiter count. The uncontended release is a pure CAS
// -- the old form took the scheduler lock on EVERY unlock (4.2us per
// lock/increment/unlock at 8 threads). Contended policy: barging is the norm
// (a free lock is grabbable by anyone, newcomer included) and only a FIFO head
// that has already waited KORAL_MUTEX_STARVE_MS is handed the lock directly,
// so a stream of newcomers cannot starve the queue (Go's starvation mode).
// The woken waiter learns its mode from the claim outcome: 1 = hand-off (you
// own it now), 3 = released for competition (loop and re-CAS).
enum {
    KORAL_MUTEX_LOCKED = 1,
    KORAL_MUTEX_WAITER_ONE = 8,
    KORAL_MUTEX_STARVE_MS = 1,
};

static void __koral_mutex_lock_slow(KoralMutexImpl* mi);

void __koral_mutex_lock(void* mutex) {
    KoralMutexImpl* mi = (KoralMutexImpl*)mutex;
    // Fast path: free and unqueued -> take it outright.
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&mi->state, &expected, KORAL_MUTEX_LOCKED,
                                    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }
    // Short spin before parking (Go's sync.Mutex / parking_lot shape): a
    // short critical section is almost always free again within the spin
    // window, and every park is a context switch plus scheduler traffic.
    for (int spin = 0; spin < 64; spin++) {
        uint32_t st = __atomic_load_n(&mi->state, __ATOMIC_RELAXED);
        if ((st & KORAL_MUTEX_LOCKED) == 0) {
            if (__atomic_compare_exchange_n(&mi->state, &st,
                                            st | KORAL_MUTEX_LOCKED, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                return;
            }
        }
        __koral_cpu_relax();
    }
    __koral_mutex_lock_slow(mi);
}

static void __koral_mutex_lock_slow(KoralMutexImpl* mi) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 0);
    w->cancellable = 0;
    int queued = 0;
    for (;;) {
        uint32_t st = __atomic_load_n(&mi->state, __ATOMIC_RELAXED);
        if ((st & KORAL_MUTEX_LOCKED) == 0) {
            // Barge: the lock is free -- grab it, waiter count and all.
            if (__atomic_compare_exchange_n(&mi->state, &st,
                                            st | KORAL_MUTEX_LOCKED, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                if (queued) {
                    __koral_lock_acquire(&mi->qlock);
                    int removed = __koral_wq_remove(&mi->q, w);
                    __koral_lock_release(&mi->qlock);
                    if (removed) {
                        __atomic_fetch_sub(&mi->state, KORAL_MUTEX_WAITER_ONE,
                                           __ATOMIC_RELEASE);
                    }
                }
                __koral_waiter_unref(w);  // owner ref
                return;
            }
            continue;
        }
        if (!queued) {
            // Publish the waiter: push AND count under the queue lock, so a
            // concurrent unlock can never pop the node before its count
            // lands (that underflowed the count bits and sent the release
            // path spinning on an empty queue). Then re-check before
            // parking: the unlock may have freed the lock in between.
            __koral_lock_acquire(&mi->qlock);
            __koral_wq_push(&mi->q, w);
            __atomic_fetch_add(&mi->state, KORAL_MUTEX_WAITER_ONE,
                               __ATOMIC_RELEASE);
            __koral_lock_release(&mi->qlock);
            queued = 1;
            continue;
        }
        __koral_waiter_wait_claimed(w);
        uint32_t outcome = __atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE);
        if (outcome == 1) {
            // Hand-off: the unlocker left the lock held for us.
            __koral_waiter_unref(w);  // owner ref (queue ref dropped at pop)
            return;
        }
        // outcome 3: released for competition. Our node was already popped;
        // drop the owner ref and start a fresh round.
        __koral_waiter_unref(w);
        w = __koral_waiter_new(self, 0);
        w->cancellable = 0;
        queued = 0;
    }
}

int32_t __koral_mutex_try_lock(void* mutex) {
    KoralMutexImpl* mi = (KoralMutexImpl*)mutex;
    uint32_t expected = 0;
    return __atomic_compare_exchange_n(&mi->state, &expected, KORAL_MUTEX_LOCKED,
                                       0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void __koral_mutex_release_inner(KoralMutexImpl* mi) {
    for (;;) {
        __koral_lock_acquire(&mi->qlock);
        __koral_Waiter* w = __koral_wq_pop(&mi->q);
        if (w != NULL) {
            // Popped: retire the count entry under the same hold (push and
            // count are published together, so the count is always there).
            __atomic_fetch_sub(&mi->state, KORAL_MUTEX_WAITER_ONE,
                               __ATOMIC_RELEASE);
        } else {
            // No node. A waiter count with no node is impossible now (push
            // and count are one step); release when the word says unqueued.
            uint32_t st = __atomic_load_n(&mi->state, __ATOMIC_RELAXED);
            if ((st & ~((uint32_t)KORAL_MUTEX_LOCKED)) == 0) {
                __atomic_store_n(&mi->state, st & ~(uint32_t)KORAL_MUTEX_LOCKED,
                                 __ATOMIC_RELEASE);
                __koral_lock_release(&mi->qlock);
                return;
            }
        }
        __koral_lock_release(&mi->qlock);
        if (w == NULL) {
            continue;  // stale count residue: re-pop
        }
        uint64_t age = __koral_now_ms() - w->enqueued_ms;
        int handoff = (age >= KORAL_MUTEX_STARVE_MS);
        if (!handoff) {
            // Normal: release so the woken waiter and newcomers all compete.
            __atomic_fetch_and(&mi->state, ~(uint32_t)KORAL_MUTEX_LOCKED,
                               __ATOMIC_RELEASE);
        }
        // else: keep held -- direct hand-off to the long-waiting head.
        __koral_VtCtx* vt = w->vt;
        int32_t claimed = __koral_waiter_claim_locked(w, handoff ? 1u : 3u);
        __koral_waiter_unref(w);  // queue ref (popped)
        if (claimed) {
            __koral_vt_unpark(vt);
        }
        return;
    }
}

void __koral_mutex_unlock(void* mutex) {
    KoralMutexImpl* mi = (KoralMutexImpl*)mutex;
    // Fast path: pure atomic when nobody is queued.
    uint32_t st = __atomic_load_n(&mi->state, __ATOMIC_RELAXED);
    if (st == KORAL_MUTEX_LOCKED) {
        if (__atomic_compare_exchange_n(&mi->state, &st, 0, 0,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            return;
        }
    }
    __koral_mutex_release_inner(mi);
}

// ============================================================================
// Condvar
// ============================================================================

void* __koral_condvar_create(void) {
    KoralCondvarImpl* cv = (KoralCondvarImpl*)malloc(sizeof(KoralCondvarImpl));
    if (!cv) return NULL;
    cv->q.head = NULL;
    cv->q.tail = NULL;
    __koral_lock_init(&cv->qlock);
    return (void*)cv;
}

void __koral_condvar_destroy(void* raw) {
    if (!raw) return;
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    // Drop the queue's refs on any stale nodes (destroying a condvar with
    // waiters is a caller bug, but the nodes themselves must not leak).
    __koral_lock_acquire(&cv->qlock);
    for (;;) {
        __koral_Waiter* w = __koral_wq_pop(&cv->q);
        if (w == NULL) {
            break;
        }
        __koral_waiter_unref(w);
    }
    __koral_lock_release(&cv->qlock);
    free(raw);
}

static int32_t __koral_condvar_wait_inner(
    void* raw, void* mutex, int64_t budget_ms, int cancellable) {
    // budget_ms < 0 = untimed. Returns 1 = woken (possibly spurious), 0 = timed
    // out. budget_ms == 0 never blocks and never releases the lock (contract).
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    if (budget_ms == 0) {
        return 0;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    int timed = (budget_ms > 0);
    __koral_Waiter* w = __koral_waiter_new(self, timed);
    w->cancellable = cancellable;
    __koral_lock_acquire(&cv->qlock);
    __koral_wq_push(&cv->q, w);
    __koral_lock_release(&cv->qlock);
    if (timed) {
        __koral_wp_lock(&g_timer_sync);
        __koral_timer_push_locked(w, __koral_now_ms() + (uint64_t)budget_ms);
        __koral_wp_unlock(&g_timer_sync);
    }
    // Release AFTER the enqueue: the wakeup-after-enqueue order is the
    // condvar contract (spurious wakes are the caller's re-check).
    __koral_mutex_release_inner((KoralMutexImpl*)mutex);
    __koral_waiter_wait_claimed(w);
    uint32_t outcome = __atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE);
    if (outcome == 4) {
        __koral_lock_acquire(&cv->qlock);
        (void)__koral_wq_remove(&cv->q, w);
        __koral_lock_release(&cv->qlock);
    }
    __koral_waiter_unref(w);  // owner ref (atomic)
    __koral_mutex_lock(mutex);
    if (cancellable && __koral_cancel_current_requested()) {
        return -1;
    }
    return (outcome == 1) ? 1 : 0;
}

int32_t __koral_condvar_wait(void* raw, void* mutex) {
    return __koral_condvar_wait_inner(raw, mutex, -1, 1);
}

int32_t __koral_condvar_wait_unchecked(void* raw, void* mutex) {
    return __koral_condvar_wait_inner(raw, mutex, -1, 0);
}

// Wait at most `budget_ms`: 1 = woken before the deadline passed (possibly
// spuriously -- the caller re-checks its predicate), 0 = the deadline passed.
// A `budget_ms` <= 0 never blocks (and never releases the lock) and reports 0.
// The caller owns the total budget across retries: track its own deadline and
// pass the remaining time on each wait.
int32_t __koral_condvar_wait_timeout(void* raw, void* mutex, int64_t budget_ms) {
    if (budget_ms <= 0) {
        return 0;
    }
    return __koral_condvar_wait_inner(raw, mutex, budget_ms, 1);
}

void __koral_condvar_signal(void* raw) {
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    // Skip stale nodes (a timed-out waiter stays queued until popped): a
    // signal must never be dropped on a dead node. Claim + unpark run
    // outside the queue lock (unpark takes the target group's own lock).
    for (;;) {
        __koral_lock_acquire(&cv->qlock);
        __koral_Waiter* w = __koral_wq_pop(&cv->q);
        __koral_lock_release(&cv->qlock);
        if (w == NULL) {
            break;
        }
        __koral_VtCtx* vt = w->vt;
        int32_t claimed = __koral_waiter_claim_locked(w, 1);
        __koral_waiter_unref(w);
        if (claimed) {
            __koral_vt_unpark(vt);
            break;
        }
    }
}

void __koral_condvar_broadcast(void* raw) {
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    for (;;) {
        __koral_lock_acquire(&cv->qlock);
        __koral_Waiter* w = __koral_wq_pop(&cv->q);
        __koral_lock_release(&cv->qlock);
        if (w == NULL) {
            break;
        }
        __koral_VtCtx* vt = w->vt;
        int32_t claimed = __koral_waiter_claim_locked(w, 1);
        __koral_waiter_unref(w);
        if (claimed) {
            __koral_vt_unpark(vt);
        }
    }
}

// ============================================================================
// SharedMutex (single FIFO waiter queue: readers batch at the head, so
// writers cannot starve; woken waiters re-check -- no hand-off)
// ============================================================================

void* __koral_shared_mutex_create(void) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)malloc(sizeof(KoralSharedMutexImpl));
    if (!rw) return NULL;
    rw->state = 0;
    rw->q_head = NULL;
    rw->q_tail = NULL;
    __koral_lock_init(&rw->qlock);
    return (void*)rw;
}

void __koral_shared_mutex_destroy(void* shared_mutex) {
    if (!shared_mutex) return;
    free(shared_mutex);
}

static void __koral_rwq_push(KoralSharedMutexImpl* rw, __koral_Waiter* w,
                             uint32_t is_writer) {
    __atomic_fetch_add(&w->refs, 1, __ATOMIC_RELAXED);  // queue ref until pop
    KoralRwNode* n = (KoralRwNode*)malloc(sizeof(KoralRwNode));
    if (n == NULL) {
        __koral_panic_print("oom", NULL);
    }
    n->next = NULL;
    n->w = w;
    n->is_writer = is_writer;
    if (rw->q_tail != NULL) {
        rw->q_tail->next = n;
    } else {
        rw->q_head = n;
    }
    rw->q_tail = n;
}

// Pop the head node when it matches `is_writer` (2 = pop regardless).
static KoralRwNode* __koral_rwq_pop(KoralSharedMutexImpl* rw, uint32_t is_writer) {
    KoralRwNode* head = rw->q_head;
    if (head == NULL) {
        return NULL;
    }
    if (is_writer != 2 && head->is_writer != is_writer) {
        return NULL;
    }
    rw->q_head = head->next;
    if (head->next == NULL) {
        rw->q_tail = NULL;
    }
    head->next = NULL;
    return head;
}

// Wake one granted node. Runs OUTSIDE the queue lock (unpark takes the
// target group's own lock; micro-locks are leaves).
static void __koral_rwq_wake(KoralRwNode* n) {
    __koral_VtCtx* vt = n->w->vt;
    int32_t claimed = __koral_waiter_claim_locked(n->w, 1);
    __koral_waiter_unref(n->w);  // queue ref
    free(n);
    if (claimed) {
        __koral_vt_unpark(vt);
    }
}

// Grant protocol: a woken rwlock waiter OWNS its grant on resume -- the
// granter sets state before waking, so there is no re-check and no "woken
// but re-queued" deadlock. Readers batch at the queue head and are granted
// together (state = batch count). Wakes happen after the lock drops.
static void __koral_rw_release_write(KoralSharedMutexImpl* rw) {
    KoralRwNode* to_wake = NULL;
    KoralRwNode* to_wake_tail = NULL;
    __koral_lock_acquire(&rw->qlock);
    rw->state = 0;
    if (rw->q_head != NULL && rw->q_head->is_writer == 1) {
        KoralRwNode* n = __koral_rwq_pop(rw, 1);
        if (n != NULL) {
            rw->state = -1;  // grant the writer
            to_wake = n;
        }
    } else {
        // Collect the batch first: state must be granted BEFORE any wake,
        // or a woken reader can read_unlock before the grant lands.
        int32_t k = 0;
        for (;;) {
            KoralRwNode* n = __koral_rwq_pop(rw, 0);
            if (n == NULL) {
                break;
            }
            n->next = NULL;
            if (to_wake_tail != NULL) {
                to_wake_tail->next = n;
            } else {
                to_wake = n;
            }
            to_wake_tail = n;
            k++;
        }
        rw->state = k;  // grant the reader batch
    }
    __koral_lock_release(&rw->qlock);
    while (to_wake != NULL) {
        KoralRwNode* n = to_wake;
        to_wake = n->next;
        __koral_rwq_wake(n);
    }
}

void __koral_shared_mutex_read_lock(void* shared_mutex) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)shared_mutex;
    __koral_lock_acquire(&rw->qlock);
    if (rw->state >= 0 && rw->q_head == NULL) {
        rw->state++;
        __koral_lock_release(&rw->qlock);
        return;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 0);
    w->cancellable = 0;
    __koral_rwq_push(rw, w, 0);
    __koral_lock_release(&rw->qlock);
    __koral_waiter_wait_claimed(w);
    // Woken = granted (the granter set state before waking).
    __koral_waiter_unref(w);  // owner ref (atomic)
}

void __koral_shared_mutex_read_unlock(void* shared_mutex) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)shared_mutex;
    __koral_lock_acquire(&rw->qlock);
    rw->state--;
    if (rw->state == 0 && rw->q_head != NULL) {
        __koral_lock_release(&rw->qlock);
        __koral_rw_release_write(rw);
        return;
    }
    __koral_lock_release(&rw->qlock);
}

void __koral_shared_mutex_write_lock(void* shared_mutex) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)shared_mutex;
    __koral_lock_acquire(&rw->qlock);
    if (rw->state == 0 && rw->q_head == NULL) {
        rw->state = -1;
        __koral_lock_release(&rw->qlock);
        return;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 0);
    w->cancellable = 0;
    __koral_rwq_push(rw, w, 1);
    __koral_lock_release(&rw->qlock);
    __koral_waiter_wait_claimed(w);
    // Woken = granted.
    __koral_waiter_unref(w);  // owner ref (atomic)
}

void __koral_shared_mutex_write_unlock(void* shared_mutex) {
    __koral_rw_release_write((KoralSharedMutexImpl*)shared_mutex);
}

int32_t __koral_shared_mutex_try_read_lock(void* shared_mutex) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)shared_mutex;
    __koral_lock_acquire(&rw->qlock);
    int32_t ok = 0;
    if (rw->state >= 0 && rw->q_head == NULL) {
        rw->state++;
        ok = 1;
    }
    __koral_lock_release(&rw->qlock);
    return ok;
}

int32_t __koral_shared_mutex_try_write_lock(void* shared_mutex) {
    KoralSharedMutexImpl* rw = (KoralSharedMutexImpl*)shared_mutex;
    __koral_lock_acquire(&rw->qlock);
    int32_t ok = 0;
    if (rw->state == 0 && rw->q_head == NULL) {
        rw->state = -1;
        ok = 1;
    }
    __koral_lock_release(&rw->qlock);
    return ok;
}

// Shared-lock condvar waits: the contract releases the WRITE lock before
// waiting and re-acquires the WRITE lock afterwards (unchanged from the
// generation-counter emulation this replaces).
static int32_t __koral_condvar_wait_shared_inner(
    void* raw, void* shared_mutex, int64_t budget_ms, int cancellable) {
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    if (budget_ms == 0) {
        return 0;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    int timed = (budget_ms > 0);
    __koral_Waiter* w = __koral_waiter_new(self, timed);
    w->cancellable = cancellable;
    __koral_lock_acquire(&cv->qlock);
    __koral_wq_push(&cv->q, w);
    __koral_lock_release(&cv->qlock);
    __koral_rw_release_write((KoralSharedMutexImpl*)shared_mutex);
    if (timed) {
        __koral_wp_lock(&g_timer_sync);
        __koral_timer_push_locked(w, __koral_now_ms() + (uint64_t)budget_ms);
        __koral_wp_unlock(&g_timer_sync);
    }
    __koral_waiter_wait_claimed(w);
    uint32_t outcome = __atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE);
    if (outcome == 4) {
        __koral_lock_acquire(&cv->qlock);
        (void)__koral_wq_remove(&cv->q, w);
        __koral_lock_release(&cv->qlock);
    }
    __koral_waiter_unref(w);  // owner ref (atomic)
    __koral_shared_mutex_write_lock(shared_mutex);
    if (cancellable && __koral_cancel_current_requested()) {
        return -1;
    }
    return (outcome == 1) ? 1 : 0;
}

int32_t __koral_condvar_wait_shared_mutex(void* raw, void* shared_mutex) {
    return __koral_condvar_wait_shared_inner(raw, shared_mutex, -1, 1);
}

int32_t __koral_condvar_wait_shared_mutex_unchecked(void* raw, void* shared_mutex) {
    return __koral_condvar_wait_shared_inner(raw, shared_mutex, -1, 0);
}

// The shared-lock variant of __koral_condvar_wait_timeout (same contract).
int32_t __koral_condvar_wait_shared_mutex_timeout(void* raw, void* shared_mutex,
                                                  int64_t budget_ms) {
    if (budget_ms <= 0) {
        return 0;
    }
    return __koral_condvar_wait_shared_inner(raw, shared_mutex, budget_ms, 1);
}

// ============================================================================
// Thread handles (unified) + identity (virtual-thread-design.md P1b)
// ============================================================================
// One handle shape for parallel roots and concurrent group bodies. OS
// resources are reaped at spawn time; join/try_wait/detach are completion-state
// operations that park a group body instead of occupying another thread.
// Identity (id + name) rides the virtual thread's fixed-home context; every
// thread that touches the runtime is lazily bound to one.

static int32_t __koral_handle_is_self(KoralThreadHandle* h) {
    if (h->kind == 1) {
        // Atomic: publish_finished clears the slot on the finishing worker.
        void* vt = __atomic_load_n(&h->vt, __ATOMIC_ACQUIRE);
        return vt != NULL && vt == (void*)g_vt_current;
    }
#if defined(_WIN32) || defined(_WIN64)
    return h->os_tid == (uint64_t)GetCurrentThreadId();
#else
    return h->os_tid == (uint64_t)pthread_self();
#endif
}

// Last-ref reaper: drains stale waiter nodes, then frees.
static void __koral_handle_release(KoralThreadHandle* h) {
    if (__atomic_fetch_add(&h->refs, -1, __ATOMIC_ACQ_REL) != 1) {
        return;
    }
    __koral_lock_acquire(&h->wq_lock);
    __koral_Waiter* w = (__koral_Waiter*)h->waiters;
    h->waiters = NULL;
    __koral_lock_release(&h->wq_lock);
    while (w != NULL) {
        __koral_Waiter* next = w->next;
        __koral_lock_acquire(&h->wq_lock);
        __koral_waiter_unref(w);
        __koral_lock_release(&h->wq_lock);
        w = next;
    }
    free(h);
}

// Publish exit: claim+unpark every waiter, free the schedulable body (its stack
// is dead -- callers publish only after the final swap-out), drop the entity
// ref.
void __koral_thread_publish_finished(KoralThreadHandle* h) {
    if (h == NULL) {
        return;
    }
    // One publisher per entity (claim-before-act): a second publish must not
    // drain the waiter list twice, destroy the context twice, or double-drop
    // the entity ref. The exchange doubles as the finished flag store; a
    // joiner that observes it early simply collects without waiting, and a
    // waiter registered after the drain is reaped at the last handle release.
    if (__atomic_exchange_n(&h->finished, 1u, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    __koral_lock_acquire(&h->wq_lock);
    for (;;) {
        __koral_Waiter* w = (__koral_Waiter*)h->waiters;
        if (w == NULL) {
            break;
        }
        h->waiters = w->next;
        __koral_VtCtx* vt = w->vt;
        int32_t claimed = __koral_waiter_claim_locked(w, 1);
        __koral_waiter_unref(w);
        if (claimed) {
            __koral_vt_unpark(vt);
        }
    }
    __koral_lock_release(&h->wq_lock);
    if (h->kind == 1) {
        // Take the slot once (atomic against handle_is_self's read): the
        // body context's stack is dead -- the final switch-out completed
        // before the publish -- so it is safe to unmap here.
        void* vt = __atomic_exchange_n(&h->vt, NULL, __ATOMIC_ACQ_REL);
        if (vt != NULL) {
            __koral_vt_ctx_destroy((__koral_VtCtx*)vt);
            free(vt);
        }
    }
    __koral_handle_release(h);
}

// Gap-free wait for exit: register on the handle's waiter list and share one
// lock hold with the finished check -- the publish side drains under the same
// lock, so a wake is never lost (and a stale node dies at handle release).
static void __koral_handle_wait(KoralThreadHandle* h) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 0);
    __koral_lock_acquire(&h->wq_lock);
    w->refs++;  // queue ref (dropped at drain or handle release)
    w->next = (__koral_Waiter*)h->waiters;
    h->waiters = w;
    int32_t done = __atomic_load_n(&h->finished, __ATOMIC_ACQUIRE);
    __koral_lock_release(&h->wq_lock);
    if (!done) {
        __koral_waiter_wait_claimed(w);
    }
    __koral_lock_acquire(&h->wq_lock);
    if (__atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE) == 4) {
        __koral_Waiter** slot = (__koral_Waiter**)&h->waiters;
        while (*slot != NULL && *slot != w) {
            slot = &(*slot)->next;
        }
        if (*slot == w) {
            *slot = w->next;
            __koral_waiter_unref(w);
        }
    }
    __koral_waiter_unref(w);  // owner ref
    __koral_lock_release(&h->wq_lock);
}

int32_t __koral_thread_join(uint8_t* handle) {
    KoralThreadHandle* h = (KoralThreadHandle*)handle;
    if (__koral_handle_is_self(h)) {
        // Self-join blocks forever: fail but leave the handle open (the std
        // side releases its claim and the call stays retryable).
        return -1;
    }
    __koral_handle_wait(h);
    if (__atomic_load_n(&h->finished, __ATOMIC_ACQUIRE) == 0 &&
        __koral_cancel_current_requested()) {
        return -2;
    }
    __koral_handle_release(h);
    return 0;
}

// Bounded wait for exit without joining: 1 = finished within the budget (a
// later join collects immediately), 0 = still running. False for self (an
// entity's own exit is unobservable). The handle stays valid either way.
int32_t __koral_thread_try_wait_ms(uint8_t* handle, int64_t ms) {
    KoralThreadHandle* h = (KoralThreadHandle*)handle;
    if (__koral_handle_is_self(h)) {
        return 0;
    }
    if (__atomic_load_n(&h->finished, __ATOMIC_ACQUIRE)) {
        return 1;
    }
    if (ms <= 0) {
        return 0;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Waiter* w = __koral_waiter_new(self, 1);  // timed: heap owns a ref
    __koral_lock_acquire(&h->wq_lock);
    w->refs++;  // queue ref
    w->next = (__koral_Waiter*)h->waiters;
    h->waiters = w;
    __koral_wp_lock(&g_timer_sync);
    __koral_timer_push_locked(w, __koral_now_ms() + (uint64_t)ms);
    __koral_wp_unlock(&g_timer_sync);
    int32_t done = __atomic_load_n(&h->finished, __ATOMIC_ACQUIRE);
    __koral_lock_release(&h->wq_lock);
    if (!done) {
        __koral_waiter_wait_claimed(w);
    }
    if (__atomic_load_n(&h->finished, __ATOMIC_ACQUIRE) == 0 &&
        __koral_cancel_current_requested()) {
        __koral_lock_acquire(&h->wq_lock);
        __koral_Waiter** slot = (__koral_Waiter**)&h->waiters;
        while (*slot != NULL && *slot != w) {
            slot = &(*slot)->next;
        }
        if (*slot == w) {
            *slot = w->next;
            __koral_waiter_unref(w);
        }
        __koral_waiter_unref(w);
        __koral_lock_release(&h->wq_lock);
        return -2;
    }
    uint32_t outcome = __atomic_load_n(&w->outcome, __ATOMIC_ACQUIRE);
    __koral_lock_acquire(&h->wq_lock);
    __koral_waiter_unref(w);
    __koral_lock_release(&h->wq_lock);
    return (done || outcome == 1) ? 1 : 0;
}

void __koral_thread_detach(uint8_t* handle) {
    __koral_handle_release((KoralThreadHandle*)handle);
}

// Identity: the id of the running virtual thread (every thread is one).
uint64_t __koral_thread_current_id(void) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    if (self->id == 0) {
        self->id = __koral_next_entity_id();
    }
    return self->id;
}

void __koral_thread_set_name(uint8_t* name, uint64_t len) {
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    __koral_Group* group = (__koral_Group*)self->home;
    if (group != NULL) {
        __koral_group_lock(group);
    }
    if (name == NULL) {
        self->name[0] = '\0';
        if (group != NULL) {
            __koral_group_unlock(group);
        }
        return;
    }
    if (len > sizeof(self->name) - 1) {
        len = sizeof(self->name) - 1;
    }
    for (uint64_t i = 0; i < len; i++) {
        // A control byte would break the one-line report; UTF-8 continuation
        // bytes (>= 0x80) pass through untouched.
        uint8_t b = name[i];
        self->name[i] = (b < 0x20 || b == 0x7F) ? '.' : (char)b;
    }
    self->name[len] = '\0';
    if (group != NULL) {
        __koral_group_unlock(group);
    }
}

// (pin_current_thread / unpin_current_thread retired with migration,
// 2026-12-03 -- bodies never move, so there is nothing to pin.)

// --- Creating bodies: Task.parallel / Task.concurrent (2026-12-03 model) ------

static void __koral_vt_closure_entry(void* arg) {
    KoralThreadArgs* args = (KoralThreadArgs*)arg;
    g_vt_current->completion = args->handle;  // the group loop publishes at finish
    __koral_closure_invoke(&args->closure);
    __koral_closure_release(args->closure);
    free(args);
    // Completion is published by the group loop after the final switch-out.
}

// Task.parallel's thread: owns its group. The entry body (already created by
// the spawner, on its own policy stack) is enqueued, then the loop runs until
// the group drains -- the thread exits with it. Concurrent bodies spawned
// along the way join the same group and keep it (and the thread) alive.
static void __koral_parallel_group_main(void* raw) {
    __koral_VtCtx* ctx = (__koral_VtCtx*)raw;
    __koral_Group g;
    memset(&g, 0, sizeof(g));
    __koral_wp_init(&g.sync);
    g.live = 1;  // the entry body
    g_group = &g;
    ctx->home = &g;
    __koral_group_body_add(&g, ctx);
    __koral_group_register(&g);
    __koral_group_lock(&g);
    __koral_rq_push_locked(&g, ctx);
    __koral_group_unlock(&g);
    __koral_group_loop(&g, NULL, 0);  // until the group drains
    __koral_group_unregister(&g);
    // Thread exit reclaims the stack-local group with it.
}

#if defined(_WIN32) || defined(_WIN64)
static unsigned __stdcall __koral_parallel_trampoline_win(void* arg) {
    __koral_parallel_group_main(arg);
    return 0;
}
#else
static void* __koral_parallel_trampoline_posix(void* arg) {
    __koral_install_thread_altstack();
    __koral_parallel_group_main(arg);
    __koral_release_thread_altstack();
    return NULL;
}
#endif

int32_t __koral_spawn_parallel(uint8_t** out_handle, uint64_t* out_tid,
                               struct __koral_Closure closure,
                               uint64_t stack_size) {
    KoralThreadArgs* args = (KoralThreadArgs*)malloc(sizeof(KoralThreadArgs));
    if (!args) return -1;
    KoralThreadHandle* h = (KoralThreadHandle*)calloc(1, sizeof(KoralThreadHandle));
    if (!h) {
        free(args);
        return -1;
    }
    __koral_lock_init(&h->wq_lock);
    h->kind = 1;  // a group body: join/try_wait park, publish frees the ctx
    h->tid = __koral_next_entity_id();
    h->refs = 2;
    args->closure = closure;
    args->handle = h;
    args->id = h->tid;
    __koral_closure_retain(args->closure);
    __koral_stack_guard_install();
    __koral_VtCtx* ctx = (__koral_VtCtx*)malloc(sizeof(__koral_VtCtx));
    if (ctx == NULL) {
        __koral_closure_release(args->closure);
        free(args);
        free(h);
        return -1;
    }
    if (__koral_vt_ctx_create_standalone(
            ctx, stack_size, __koral_vt_closure_entry, args) != 0) {
        __koral_closure_release(args->closure);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    ctx->kind = KORAL_VT_POOLED;
    ctx->id = h->tid;
    h->vt = ctx;
#if defined(_WIN32) || defined(_WIN64)
    // _beginthreadex, not CreateThread: the thread runs CRT code (malloc/
    // free, stdio), and the CRT only cleans up its per-thread state for
    // threads it created. STACK_SIZE_PARAM_IS_A_RESERVATION keeps the size a
    // reservation -- pages commit as they are touched.
    uint64_t resolved = __koral_resolve_stack_size(stack_size);
    if (resolved > 0xFFFFFFFFu) {
        resolved = 0xFFFFFFFFu;
    }
    uintptr_t th = _beginthreadex(NULL, (unsigned)resolved,
                                  __koral_parallel_trampoline_win, ctx,
                                  STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (th == 0) {
        __koral_closure_release(args->closure);
        __koral_vt_ctx_destroy(ctx);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    h->os_tid = (uint64_t)GetThreadId((HANDLE)th);
    CloseHandle((HANDLE)th);  // reaped now: completion is the join surface
#else
    // macOS thread creation fails outright when the requested stack size is
    // not a page multiple, so the resolved size rounds UP to a page multiple.
    uint64_t resolved = __koral_round_stack_to_page(
        __koral_resolve_stack_size(stack_size));
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        __koral_closure_release(args->closure);
        __koral_vt_ctx_destroy(ctx);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    if (pthread_attr_setstacksize(&attr, (size_t)resolved) != 0) {
        pthread_attr_destroy(&attr);
        __koral_closure_release(args->closure);
        __koral_vt_ctx_destroy(ctx);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    pthread_t ptid;
    int err = pthread_create(&ptid, &attr, __koral_parallel_trampoline_posix, ctx);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        __koral_closure_release(args->closure);
        __koral_vt_ctx_destroy(ctx);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    h->os_tid = (uint64_t)ptid;
    pthread_detach(ptid);  // reaped at exit: completion is the join surface
#endif
    *out_handle = (uint8_t*)h;
    *out_tid = h->tid;
    return 0;
}

// Task.concurrent's body: a policy-stack body in the CURRENT thread's group.
// Bodies never migrate -- the home group is fixed at creation -- and the
// group (and its thread) outlives the spawner's body whenever children do.
int32_t __koral_spawn_concurrent(uint8_t** out_handle, uint64_t* out_tid,
                                 struct __koral_Closure closure,
                                 uint64_t stack_size) {
    if ((out_handle == NULL) != (out_tid == NULL)) {
        return -1;
    }
    int detached = (out_handle == NULL);
    KoralThreadArgs* args = (KoralThreadArgs*)malloc(sizeof(KoralThreadArgs));
    if (!args) return -1;
    KoralThreadHandle* h = detached
                               ? NULL
                               : (KoralThreadHandle*)calloc(
                                    1, sizeof(KoralThreadHandle));
    if (!detached && h == NULL) {
        free(args);
        return -1;
    }
    if (!detached) {
        __koral_lock_init(&h->wq_lock);
        h->kind = 1;
        h->refs = 2;
    }
    args->closure = closure;
    args->handle = h;
    args->id = 0;
    __koral_closure_retain(args->closure);
    __koral_stack_guard_install();
    __koral_VtCtx* ctx = (__koral_VtCtx*)malloc(sizeof(__koral_VtCtx));
    if (ctx == NULL) {
        __koral_closure_release(args->closure);
        free(args);
        free(h);
        return -1;
    }
    if (!detached) {
        h->vt = ctx;
    }
    if (__koral_vt_spawn(ctx, stack_size, __koral_vt_closure_entry, args) != 0) {
        __koral_closure_release(args->closure);
        free(args);
        free(h);
        free(ctx);
        return -1;
    }
    ctx->detached = detached;
    if (!detached) {
        h->tid = ctx->id;
        args->id = ctx->id;
        *out_handle = (uint8_t*)h;
        *out_tid = h->tid;
    }
    return 0;
}

// ============================================================================
// Global-initializer support (accessor + state model)
// ============================================================================
// Each global has its own once-only initialization, rather than sharing one
// process-wide lock. A claimant CASes the state byte from 0 to 1, runs the
// initializer, then release-publishes 2. Initializers run while **unlocked**,
// so touching other globals or acquiring other locks cannot create lock-order
// deadlocks. Same-thread re-entry is an initialization cycle: the current
// thread's initialization stack recognizes the name and reports
// `global initialization cycle: a -> b -> a`; other threads merely wait for
// publication, spinning and yielding. The eager sequence runs every global
// before the main body, so this wait path is rarely reached.

void __koral_global_state_finish(uint8_t* state) {
    __atomic_store_n(state, 2, __ATOMIC_RELEASE);
}

// Claim initialization: exactly one caller changes 0 to 1; losers enter the
// wait/cycle path.
int32_t __koral_global_init_claim(uint8_t* state) {
    uint8_t expected = 0;
    return __atomic_compare_exchange_n(state, &expected, 1, 0, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE) ? 1 : 0;
}

// The per-process hash seed. KORAL_HASH_SEED pins it (reproducible runs);
// otherwise the runtime draws one from the platform entropy source, once.
// Unseeded table hashing is invertible end to end: crafted keys map to
// chosen buckets and a table walk becomes a denial of service.
// The seed value lives at file scope so a tool can pin it before first
// use (see __koral_hash_seed_pin). Non-static on purpose: std's hash_mix
// reads it through a foreign global for a call-free hot path (see the
// header note on `__koral_hash_seed_value`).
uintptr_t __koral_hash_seed_value = 0;

void __koral_hash_seed_pin(uintptr_t v) {
    if (v == 0) v = (uintptr_t)0x9E3779B97F4A7C15ull;
    uintptr_t expected = 0;
    (void)__atomic_compare_exchange_n(
        &__koral_hash_seed_value, &expected, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

uintptr_t __koral_hash_seed(void) {
    uintptr_t* seed = &__koral_hash_seed_value;
    uintptr_t s = __atomic_load_n(seed, __ATOMIC_ACQUIRE);
    if (s != 0) return s;
    uintptr_t v = 0;
    const char* pinned = getenv("KORAL_HASH_SEED");
    if (pinned && pinned[0]) {
        for (const char* p = pinned; *p; p++) {
            if (*p >= '0' && *p <= '9') {
                v = v * 10 + (uintptr_t)(*p - '0');
            }
        }
    } else {
        __koral_random_fill((uint8_t*)&v, (int32_t)sizeof(v));
    }
    if (v == 0) v = (uintptr_t)0x9E3779B97F4A7C15ull;
    uintptr_t expected = 0;
    if (__atomic_compare_exchange_n(seed, &expected, v, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return v;
    }
    return expected;
}

// The initialization chain follows the virtual thread (migration-safe):
// an initialization cycle is re-entry by the current execution context.
// P1b: moved from thread-local storage into __koral_VtCtx's ginit fields.

// Initialization was not claimed. If this name is already in the current
// thread's initialization chain, report a cycle and its path. Otherwise another
// thread is running the initializer, so spin and yield until it publishes
// state == 2 with release ordering.
void __koral_global_init_wait_or_cycle(uint8_t* state, const char* name) {
    __koral_VtCtx* gself = __koral_vt_ensure_bound();
    const char** __koral_global_init_stack = (const char**)gself->ginit_stack;
    size_t __koral_global_init_depth = gself->ginit_depth;
    for (size_t i = 0; i < __koral_global_init_depth; i++) {
        if (strcmp(__koral_global_init_stack[i], name) == 0) {
            __koral_global_init_cycle(name);
        }
    }
    while (__atomic_load_n(state, __ATOMIC_ACQUIRE) != 2) {
        __koral_thread_yield();
    }
}

void __koral_global_init_push(const char* name) {
    __koral_VtCtx* gself = __koral_vt_ensure_bound();
    if (gself->ginit_depth == gself->ginit_cap) {
        uint32_t new_cap = gself->ginit_cap == 0 ? 16 : gself->ginit_cap * 2;
        const char** grown =
            (const char**)realloc((void*)gself->ginit_stack, new_cap * sizeof(const char*));
        if (grown == NULL) {
            __koral_panic_print("out of memory while tracking global initialization", NULL);
        }
        gself->ginit_stack = grown;
        gself->ginit_cap = new_cap;
    }
    ((const char**)gself->ginit_stack)[gself->ginit_depth] = name;
    gself->ginit_depth += 1;
}

void __koral_global_init_pop(void) {
    __koral_VtCtx* gself = __koral_vt_ensure_bound();
    if (gself->ginit_depth > 0) {
        gself->ginit_depth -= 1;
    }
}

void __koral_global_init_cycle(const char* name) {
    __koral_VtCtx* gself = __koral_vt_ensure_bound();
    const char** __koral_global_init_stack = (const char**)gself->ginit_stack;
    size_t __koral_global_init_depth = gself->ginit_depth;
    size_t start = 0;
    for (size_t i = 0; i < __koral_global_init_depth; i++) {
        if (strcmp(__koral_global_init_stack[i], name) == 0) {
            start = i;
            break;
        }
    }
    size_t len = strlen("global initialization cycle: ") + strlen(name) + 1;
    for (size_t i = start; i < __koral_global_init_depth; i++) {
        len += strlen(__koral_global_init_stack[i]) + 4;
    }
    char* msg = (char*)malloc(len);
    if (msg == NULL) {
        __koral_panic_print("out of memory while reporting a global initialization cycle", NULL);
    }
    size_t off = (size_t)snprintf(msg, len, "global initialization cycle: ");
    for (size_t i = start; i < __koral_global_init_depth; i++) {
        off += (size_t)snprintf(msg + off, len - off, "%s -> ", __koral_global_init_stack[i]);
    }
    snprintf(msg + off, len - off, "%s", name);
    __koral_panic_print(msg, NULL);
}

