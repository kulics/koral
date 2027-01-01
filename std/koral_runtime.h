#ifndef KORAL_RUNTIME_H
#define KORAL_RUNTIME_H

// v9: non-atomic RC family and the codegen guarded-destruction entry point.
// Every generated translation unit checks this value against the compiler's
// expected version before C compilation can proceed.
#define KORAL_RUNTIME_ABI_VERSION 9

#include <stdatomic.h>
#include <stdint.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

// Codegen emits this attribute for functions containing `alloc_memory`
// (buffer growth and creation helpers). If they are inlined into callers,
// their cold paths (growth/creation) push the caller over the C inliner's
// threshold, so hot-loop operations such as `push` no longer inline and pay
// a call per element (measured at 11 ms versus 2 ms for 5M pushes). Keep them
// out of line so that the inlined caller still contains the capacity check on
// its hot path.
#ifdef _MSC_VER
#define KORAL_NOINLINE __declspec(noinline)
#define KORAL_COLD
#define KORAL_NORETURN __declspec(noreturn)
#else
#define KORAL_NOINLINE __attribute__((noinline))
#define KORAL_COLD __attribute__((cold))
#define KORAL_NORETURN __attribute__((noreturn))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Internal system-error classification used by the future std error wrapper.
// These values are runtime/C pins, not a public Koral API or wire ABI promise.
#define KORAL_SYSTEM_ERROR_OTHER 0
#define KORAL_SYSTEM_ERROR_NOT_FOUND 1
#define KORAL_SYSTEM_ERROR_PERMISSION_DENIED 2
#define KORAL_SYSTEM_ERROR_ALREADY_EXISTS 3
#define KORAL_SYSTEM_ERROR_INVALID_INPUT 4
#define KORAL_SYSTEM_ERROR_INTERRUPTED 5
#define KORAL_SYSTEM_ERROR_TIMED_OUT 6
#define KORAL_SYSTEM_ERROR_WOULD_BLOCK 7
#define KORAL_SYSTEM_ERROR_CONNECTION_REFUSED 8
#define KORAL_SYSTEM_ERROR_CONNECTION_RESET 9
#define KORAL_SYSTEM_ERROR_BROKEN_PIPE 10
#define KORAL_SYSTEM_ERROR_ADDRESS_IN_USE 11
#define KORAL_SYSTEM_ERROR_UNSUPPORTED 12
#define KORAL_SYSTEM_ERROR_DOMAIN_NONE 0
#define KORAL_SYSTEM_ERROR_DOMAIN_CUSTOM 1
#define KORAL_SYSTEM_ERROR_DOMAIN_ERRNO 2
#define KORAL_SYSTEM_ERROR_DOMAIN_WIN32 3
#define KORAL_SYSTEM_ERROR_DOMAIN_WINSOCK 4
#define KORAL_SYSTEM_ERROR_DOMAIN_RESOLVER 5

int32_t __koral_system_error_kind_errno(int32_t code);
int32_t __koral_system_error_kind_resolver(int32_t code);
#if defined(_WIN32) || defined(_WIN64)
int32_t __koral_system_error_kind_win32(int32_t code);
int32_t __koral_system_error_kind_winsock(int32_t code);
#endif
int64_t __koral_system_error_capture_errno(void);
int64_t __koral_system_error_capture_resolver(void);
int32_t __koral_system_error_latest_domain(void);
uint8_t* __koral_last_error_text(void);
#if defined(_WIN32) || defined(_WIN64)
int64_t __koral_system_error_capture_win32(void);
int64_t __koral_system_error_capture_winsock(void);
#endif
uint8_t* __koral_system_error_snapshot_text(void);
#ifdef KORAL_SYSTEM_ERROR_TEST
void __koral_system_error_test_record_custom(const char* detail);
void __koral_system_error_test_record_errno(int32_t code);
#if defined(_WIN32) || defined(_WIN64)
void __koral_system_error_test_record_win32(uint32_t code);
void __koral_system_error_test_record_winsock(uint32_t code);
#endif
#endif

struct __koral_Ref {
    void* ptr;   // Points to the target value; its control block is at ptr - 1.
};

typedef void (*__koral_Dtor)(void*);

// Codegen uses this out-of-line helper for tracked-local cleanup. Keeping the
// guard and dtor call in one runtime translation unit prevents every cleanup
// site from inflating the caller's C body and inliner work.
void __koral_guarded_drop(_Bool* initialized, void* value, __koral_Dtor dtor);

struct __koral_WeakRef {
    void* control;
};

struct __koral_TraitRef {
    void* ptr;          // Points to the target value; its control block is at ptr - 1.
    const void* vtable; // Static vtable whose first member is struct __koral_VTableHeader _Base.
    void* identity;     // stable erased handle identity, independent of payload equality/vtable
};

struct __koral_TraitWeakRef {
    void* control;
    const void* vtable;
    void* identity;
};

struct __koral_Closure {
    void* fn;
    void* env;
    void (*drop)(void*);
};

// Common prefix of a vtable. Each trait's vtable structure must start with
// `struct __koral_VTableHeader _Base;`, allowing type-erased trait-object
// destruction to cast the start of the vtable directly to this type and read
// `destroy` without knowing the concrete trait. This corresponds to packing a
// Swift value witness table into the metadata header, except Koral trait
// objects are always boxed and do not use a flat layout.
//
// The field is named `_Base` rather than `base`, because `base` would collide
// with any trait declaring a `base` method and produce a duplicate member.
// `_Base` lies in the C identifier escape region (starts with `_` followed by
// uppercase), where an escaped Koral method name cannot land. See
// `escape_codegen_keyword`.
struct __koral_VTableHeader {
    __koral_Dtor destroy;
};

// Merged layout convention: the control block and payload are allocated as one
// contiguous block via a single malloc(sizeof(Control) + sizeof(T)).
// Memory: [ __koral_Control | payload data ... ]
//          ^                 ^
//          control           payload (= control + 1)
// The payload address is derivable from the control block and vice versa, so the
// control block does not store a back-pointer. Every handle stores the payload
// address; the owning control block is always at payload - 1.
//
// The header contains only two reference counts (8 bytes). The destructor
// does **not** live in the header: the drop glue is monomorphized at the
// release call site and passed by the caller as `__koral_Dtor`. Type-erased
// values (trait objects) use the vtable's `base.destroy` instead. This matches
// Rust's `RcBox { strong, weak, value }`: no dtor is stored in the header, and
// drop glue is monomorphized at `Rc::drop::<T>`.
//
// Strong/weak lifetime protocol (RcBox form): weak_count includes an
// **implicit +1** because the fact that the payload "is alive" itself holds a
// weak reference; each explicit weak handle adds one more. Consequently a
// newly allocated block starts with weak_count 1, as emitted by codegen.
// There is only one free decision point: the fetch_sub that brings
// weak_count to 0 wins and frees the whole block. The strong path releases
// the implicit weak reference after destruction and never frees directly.
// Cross-checking the two counters (strong reads weak and weak reads strong)
// would permit two releasers and a concurrent double free, so the decision
// must converge on one counter's zero crossing.
struct __koral_Control {
    _Atomic int strong_count;
    _Atomic int weak_count;
};

// Payload <-> control conversion for the merged [Control | payload] layout.
#define __koral_payload_of(control) \
    ((void*)((char*)(control) + sizeof(struct __koral_Control)))
#define __koral_control_of(payload) \
    ((struct __koral_Control*)((char*)(payload) - sizeof(struct __koral_Control)))

// ── Short object lock (concurrency-design.md, object-lock semantics) ─────────
//
// Compact non-reentrant mutex used as the hidden first field of safe
// `type sendable mutable` object payloads and as the guard for `let mutable`
// global slots. A critical section contains only one machine-level access (a
// field read or handle replacement): the RHS is evaluated outside the lock
// and the old value is released after unlocking, so at most one lock is held
// at any time. It therefore **does not need to be reentrant**; same-thread
// reacquisition deadlocks as a loud protocol violation. The fast path uses
// one CAS; the slow path backs off by platform yield because critical
// sections are short and must not introduce a futex dependency.
//
// Contract: the holder must release before leaving the critical section
// (codegen emits paired lock/unlock operations), must not exit the thread
// while holding it, and must run no user code under the lock (destruction
// occurs after unlocking).
struct __koral_Lock {
    _Atomic uint32_t held;
    uint32_t reserved;
};

// Reentrant object lock used by `locked ... as name in { ... }`. The
// uncontended path uses one state CAS to acquire and a waiter-bit-preserving
// atomic RMW to release; contention parks through the runtime wait-queue
// machinery so a long user critical section does not burn carrier time
// spinning. Bits in `held`: bit 0 is locked, bit 1 says at least one waiter is
// queued for this object. The owner and depth stay payload-local, while the
// slow-path queue is striped by lock address in the runtime.
struct __koral_ReentrantLock {
    _Atomic uint32_t held;
    _Atomic uint64_t owner;
    uint32_t depth;
};

void __koral_lock_init(struct __koral_Lock* lock);
void __koral_lock_acquire(struct __koral_Lock* lock);
void __koral_lock_release(struct __koral_Lock* lock);
void __koral_reentrant_lock_init(struct __koral_ReentrantLock* lock);
void __koral_reentrant_lock_acquire(struct __koral_ReentrantLock* lock);
void __koral_reentrant_lock_release(struct __koral_ReentrantLock* lock);
// std/sync's SpinLock face (issue 8): the same lock behind a Koral-FFI
// signature -- a `struct __koral_Lock*` prototype would conflict with the
// generated `(*Int32) -> Void` decl in the case's translation unit.
void __koral_spin_init(int32_t* lock);
void __koral_spin_acquire(int32_t* lock);
void __koral_spin_release(int32_t* lock);

// ── Scalar slot atomics (concurrency-design.md, object-lock semantics) ───────
//
// `mutable` scalar fields in safe `type sendable mutable` values (integer
// families, floating point, `Bool`, and raw pointers) use these sequentially
// consistent atomic loads/stores. Generated code passes `sizeof(slot)`;
// 1/2/4/8 bytes cover every scalar field shape, and values are copied bitwise
// (including floating-point values and pointers).
//
// This family and the atomic integer family below are `static inline` in the
// header because they are the full cost of every field access/counter
// operation; out-of-line calls across translation units hide this layer from
// the optimizer. The runtime uses only C11 `__atomic_*` (as does the rest of
// this file, unconditionally; see `__koral_global_state_ready`), so no
// platform branch is needed in the header.
static inline void __koral_atomic_load_n(void* dst, const void* src, uintptr_t size) {
    switch (size) {
        case 1: *(uint8_t*)dst = __atomic_load_n((const uint8_t*)src, __ATOMIC_SEQ_CST); break;
        case 2: *(uint16_t*)dst = __atomic_load_n((const uint16_t*)src, __ATOMIC_SEQ_CST); break;
        case 4: *(uint32_t*)dst = __atomic_load_n((const uint32_t*)src, __ATOMIC_SEQ_CST); break;
        case 8: *(uint64_t*)dst = __atomic_load_n((const uint64_t*)src, __ATOMIC_SEQ_CST); break;
        default: memcpy(dst, src, (size_t)size); break;
    }
}

static inline void __koral_atomic_store_n(void* dst, const void* src, uintptr_t size) {
    switch (size) {
        case 1: __atomic_store_n((uint8_t*)dst, *(const uint8_t*)src, __ATOMIC_SEQ_CST); break;
        case 2: __atomic_store_n((uint16_t*)dst, *(const uint16_t*)src, __ATOMIC_SEQ_CST); break;
        case 4: __atomic_store_n((uint32_t*)dst, *(const uint32_t*)src, __ATOMIC_SEQ_CST); break;
        case 8: __atomic_store_n((uint64_t*)dst, *(const uint64_t*)src, __ATOMIC_SEQ_CST); break;
        default: memcpy(dst, src, (size_t)size); break;
    }
}

// ── Atomic integer family (std/sync/atomic.koral) ───────────────────────────
//
// Sequentially consistent load/store/swap/CAS/fetch_add/fetch_sub for
// `AtomicBool`, `AtomicInt`, and `AtomicUInt`. These also live in the header
// as `static inline`. The Koral side is `let foreign`, so generated code emits
// another `extern` prototype: under C11 6.2.2p4, that later `extern`
// declaration adopts the internal linkage of the earlier visible `static`
// declaration. The two declarations coexist and calls use the inline body
// here.
static inline int32_t __koral_atomic_load_i32(int32_t* ptr) {
    return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

static inline void __koral_atomic_store_i32(int32_t* ptr, int32_t value) {
    __atomic_store_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline int32_t __koral_atomic_swap_i32(int32_t* ptr, int32_t value) {
    return __atomic_exchange_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline int32_t __koral_atomic_cas_i32(int32_t* ptr, int32_t expected, int32_t desired) {
    return __atomic_compare_exchange_n(ptr, &expected, desired, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static inline intptr_t __koral_atomic_load_iptr(intptr_t* ptr) {
    return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

static inline void __koral_atomic_store_iptr(intptr_t* ptr, intptr_t value) {
    __atomic_store_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline intptr_t __koral_atomic_swap_iptr(intptr_t* ptr, intptr_t value) {
    return __atomic_exchange_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline int32_t __koral_atomic_cas_iptr(intptr_t* ptr, intptr_t expected, intptr_t desired) {
    return __atomic_compare_exchange_n(ptr, &expected, desired, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static inline intptr_t __koral_atomic_fetch_add_iptr(intptr_t* ptr, intptr_t delta) {
    return __atomic_fetch_add(ptr, delta, __ATOMIC_SEQ_CST);
}

static inline intptr_t __koral_atomic_fetch_sub_iptr(intptr_t* ptr, intptr_t delta) {
    return __atomic_fetch_sub(ptr, delta, __ATOMIC_SEQ_CST);
}

static inline intptr_t __koral_atomic_fetch_and_iptr(intptr_t* ptr, intptr_t value) {
    return __atomic_fetch_and(ptr, value, __ATOMIC_SEQ_CST);
}

static inline intptr_t __koral_atomic_fetch_or_iptr(intptr_t* ptr, intptr_t value) {
    return __atomic_fetch_or(ptr, value, __ATOMIC_SEQ_CST);
}

static inline intptr_t __koral_atomic_fetch_xor_iptr(intptr_t* ptr, intptr_t value) {
    return __atomic_fetch_xor(ptr, value, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_load_uptr(uintptr_t* ptr) {
    return __atomic_load_n(ptr, __ATOMIC_SEQ_CST);
}

static inline void __koral_atomic_store_uptr(uintptr_t* ptr, uintptr_t value) {
    __atomic_store_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_swap_uptr(uintptr_t* ptr, uintptr_t value) {
    return __atomic_exchange_n(ptr, value, __ATOMIC_SEQ_CST);
}

static inline int32_t __koral_atomic_cas_uptr(uintptr_t* ptr, uintptr_t expected, uintptr_t desired) {
    return __atomic_compare_exchange_n(ptr, &expected, desired, 0,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ? 1 : 0;
}

static inline uintptr_t __koral_atomic_fetch_add_uptr(uintptr_t* ptr, uintptr_t delta) {
    return __atomic_fetch_add(ptr, delta, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_fetch_sub_uptr(uintptr_t* ptr, uintptr_t delta) {
    return __atomic_fetch_sub(ptr, delta, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_fetch_and_uptr(uintptr_t* ptr, uintptr_t value) {
    return __atomic_fetch_and(ptr, value, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_fetch_or_uptr(uintptr_t* ptr, uintptr_t value) {
    return __atomic_fetch_or(ptr, value, __ATOMIC_SEQ_CST);
}

static inline uintptr_t __koral_atomic_fetch_xor_uptr(uintptr_t* ptr, uintptr_t value) {
    return __atomic_fetch_xor(ptr, value, __ATOMIC_SEQ_CST);
}

// Heap-payload layout for a String byte block. Together with
// `type mutable Bytes(data,` in std/string.koral, this is the payload header
// of the unified storage block (slice design):
// `{len, cap, transient_depth}`, followed by the inlined element region at
// payload+24 (= align_up(32, alignof(T)) == 32). Literal emission
// (`generate_string_literal` in both compilers) and __koral_string_alloc use
// the same form for static/dynamic blocks. All three must match because this
// is ABI; update them together.
struct __koral_BlockPayload {
    uintptr_t len;
    uintptr_t cap;
    uintptr_t transient_depth;
};

// Single-block String object: one allocation of
// [Control | payload{len,cap,transient_depth} | bytes(len + 1)],
// with bytes uninitialized except that `[len]` is set to 0 (the NUL tail
// occupies one slot in `cap`). Returns the payload address (the handle's
// `ptr`). `strong=1` / `weak=1` matches managed construction in codegen.
// Runtime side of the `alloc_bytes` intrinsic.
void* __koral_string_alloc(uintptr_t len);

// The checked array allocator behind `alloc_memory`: a size that overflows
// the address space or cannot be served ends the process cleanly instead of
// handing back NULL (Rust's handle_alloc_error).
void* __koral_alloc_array(uint64_t count, uint64_t elem_size);

// `memcmp` shim: the signature must exactly match the prototype generated by
// codegen from the `let foreign` declaration (`uint8_t*`, not `const void*`),
// or the two declarations conflict in the same translation unit. The result
// matches memcmp: the unsigned ordering of the first differing byte, or 0
// when the first `n` bytes are equal.
int32_t __koral_memcmp(uint8_t* a, uint8_t* b, uintptr_t n);

void __koral_set_args(int32_t argc, uint8_t** argv);
// Run the generated main body. After __koral_set_args, execute `body` on the
// current thread when its stack already meets the uniform policy default
// (`KORAL_DEFAULT_STACK_SIZE`, 8 MB). If it does not (for example, a Linux
// main stack constrained by `ulimit -s` or the Windows PE default of 1 MB),
// run it on an 8 MB policy-stack thread and return the exit code. Switching
// threads is only a stack-budget concern: global initialization and user-main
// semantics, including ordering, remain unchanged.
int32_t __koral_run_main(int32_t argc, uint8_t** argv, int (*body)(void));
// Set the current thread's name for thread-stack-overflow reports. The name is
// stored in a thread-local 64-byte buffer, truncated to 63 bytes when needed;
// control characters (< 0x20 and 0x7F) become '.', keeping the report on one
// line. A thread with no assigned name appears as `unnamed`; __koral_run_main
// names the body thread `main`. The signature must exactly match the prototype
// generated by codegen from `let unsafe foreign`.
void __koral_thread_set_name(uint8_t* name, uint64_t len);
KORAL_COLD KORAL_NORETURN void __koral_panic_numeric_conversion_overflow(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_division_by_zero(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_remainder_by_zero(const char* loc);

// Global-initializer support (accessor + state model): every global runs its
// initializer at most once, claimed by a CAS on its OWN state byte -- there is
// no process-wide init lock, so initializing one global never serializes
// another. The initializer runs with no lock held. State values:
// 0 = uninitialized, 1 = initializing, 2 = done.
// The ready check is inline: it is the hot half of every global read.
static inline uint8_t __koral_global_state_ready(uint8_t* state) {
    return __atomic_load_n(state, __ATOMIC_ACQUIRE) == 2;
}

// The per-process hash seed: KORAL_HASH_SEED pins it, otherwise the runtime
// draws one from the platform entropy source once. A tool whose output must
// be reproducible (the compiler) pins it explicitly at startup instead --
// user programs keep the random seed.
// `__koral_hash_seed_value` is the seed's storage, exposed so table hashing
// can take a plain load instead of a call (std's `hash_mix` reads it as a
// foreign global). Zero means "not drawn yet" -- a reader that sees zero
// falls back to the function below, which draws and publishes the seed.
// The word-sized aligned read is deliberately plain, not atomic: the value
// transitions 0 -> nonzero exactly once, so a reader sees either zero (the
// slow path corrects via the function's CAS) or the final value. Pins keep
// working unchanged -- `__koral_hash_seed_pin` CASes 0 -> v, so whoever
// writes first (a pin or the lazy draw) wins.
extern uintptr_t __koral_hash_seed_value;
uintptr_t __koral_hash_seed(void);
void __koral_hash_seed_pin(uintptr_t v);
void __koral_global_state_finish(uint8_t* state);
// Claim the init slot (0 -> 1); 1 = this caller runs the initializer.
int32_t __koral_global_init_claim(uint8_t* state);
// Lost the claim: a re-entrant access from inside the current initializer is a
// cycle (reports the path and panics); otherwise wait for the publish.
void __koral_global_init_wait_or_cycle(uint8_t* state, const char* name);
void __koral_global_init_push(const char* name);
void __koral_global_init_pop(void);
void __koral_global_init_cycle(const char* name);

// Float -> wrapping-integer conversion (numeric-families design): step one is
// the domain check -- NaN and +-inf have no truncatable integer value and
// panic -- step two takes the truncated-toward-zero value's low `width_bits`
// bits in two's complement. Never panics after the domain step.
uint64_t __koral_wrapping_bits_from_f64(double v, unsigned width_bits, const char* loc);

// Unified thread stack policy (Windows/macOS/Linux): a requested stack_size of
// 0 selects KORAL_DEFAULT_STACK_SIZE -- one default everywhere, instead of the
// platform's idea of one (macOS pthreads get 512KB, Linux 8MB, Windows 1MB).
// Requests below KORAL_MIN_STACK_SIZE clamp up to it (plus any higher
// PTHREAD_STACK_MIN on POSIX) so a tiny request never silently falls back to
// the default. The resolved size then rounds UP to the system page size on
// POSIX -- macOS thread creation fails outright on a non-page-multiple stack.
// On Windows the size is a RESERVATION (`STACK_SIZE_PARAM_IS_A_RESERVATION`),
// not commit: 8MB committed per thread times many threads exhausts the commit
// limit, a reservation does not. A stack overflow aborts with
// `Panic: stack overflow (thread: NAME)` on stderr -- the same report shape a
// panic makes, identically on every platform; NAME is the thread's Task name,
// `main` for the thread running the program's main body, `unnamed` otherwise.
#define KORAL_DEFAULT_STACK_SIZE ((uint64_t)8 * 1024 * 1024)
#define KORAL_MIN_STACK_SIZE ((uint64_t)64 * 1024)

// Task.parallel's runtime face (2026-12-03 model): a NEW OS thread whose
// group hosts one body running the closure, plus any concurrent bodies it
// spawns. The thread exits when its group drains. Returns 0 on success.
int32_t __koral_spawn_parallel(uint8_t** out_handle, uint64_t* out_tid,
                               struct __koral_Closure closure, uint64_t stack_size);
// Task.concurrent's runtime face: a body in the CURRENT thread's group (bodies
// never migrate -- the home group is fixed at creation). Same handle/semantics
// as spawn_parallel: join/try_wait/detach park. Passing NULL for both output
// pointers creates a detached body reclaimed by its home group; one NULL and
// one non-NULL is invalid. Returns 0 on success.
int32_t __koral_spawn_concurrent(uint8_t** out_handle, uint64_t* out_tid,
                                 struct __koral_Closure closure, uint64_t stack_size);
int32_t __koral_thread_join(uint8_t* handle);
void __koral_thread_detach(uint8_t* handle);
uint64_t __koral_thread_current_id(void);
void __koral_thread_yield(void);
uint32_t __koral_hardware_concurrency(void);
uint8_t* __koral_signal_receiver_create(
    int32_t* signals,
    uintptr_t count
);
int32_t __koral_signal_receiver_recv(
    uint8_t* receiver,
    int64_t timeout_ms,
    int32_t* out_signal
);
void __koral_signal_receiver_close(uint8_t* receiver);

// Cooperative cancellation state. Each execution owns one state; child
// states link to their creator so scope/request cancellation propagates.
uint8_t* __koral_cancel_create(void);
uint8_t* __koral_cancel_create_child(uint8_t* parent);
void __koral_cancel_retain(uint8_t* state);
void __koral_cancel_release(uint8_t* state);
void __koral_cancel_bind(uint8_t* state);
void __koral_cancel_unbind(void);
void __koral_cancel_request(uint8_t* state, int32_t reason);
void __koral_cancel_after(uint8_t* state, int64_t secs, int64_t nanos);
int64_t __koral_cancel_remaining_ms(uint8_t* state);
int32_t __koral_cancel_current_requested(void);
int32_t __koral_cancel_current_reason(void);
int32_t __koral_cancel_requested(uint8_t* state);
int32_t __koral_cancel_reason(uint8_t* state);

// ---- Virtual-thread execution contexts (virtual-thread-design.md P0 core) --
// One virtual thread = one full policy-sized stack + a saved register context;
// parking/resuming lands at blocking points (the P0 core here is just the
// switch). Platform backends: per-arch assembly everywhere -- x86_64 SysV on
// POSIX, x86_64 Microsoft ABI + manual TEB maintenance on Windows (Go-style;
// the kernel's stack growth reads TEB StackBase/StackLimit/DeallocationStack),
// arm64 AAPCS64 on POSIX (shared by Linux and macOS). The context carries its
// stack bounds because the overflow classifier needs them: once the stack has
// switched, the pthread query answers for the carrier thread's stack.
typedef struct __koral_VtCtx {
    void* sp;                        // saved-stack-pointer slot (asm switch)
    uint8_t* stack_low;              // usable-stack low bound (guard below)
    uint8_t* stack_high;             // one past the top (TEB StackBase)
    void* map_base;                  // stack allocation base (guard pages
                                     // included); Windows: the TEB
                                     // DeallocationStack while running here
    uint64_t map_size;               // stack allocation length
    void* stack_slot;                // per-group slab slot, or NULL for a
                                     // standalone policy-stack mapping
    void* teb_limit;                 // Windows: live TEB StackLimit. The
                                     // kernel slides it down as the stack
                                     // grows, so it rides the context: saved
                                     // on switch-out, restored on switch-in
    struct __koral_VtCtx* return_to; // where the entry function returns to
    void (*fn)(void*);
    void* arg;
    uint32_t finished;
    uint32_t detached;                // no completion handle: group loop reclaims
    // ---- P1 scheduler fields (virtual-thread-design.md) ----
    uint64_t id;                      // virtual-thread id (0 = worker carrier)
    uint32_t kind;                    // 0 = worker carrier, 1 = pooled, 2 = bound
    // Composite park word (issue 5, 2026-12-05): phase in bits [1:0] --
    // 0 = running, 1 = parking (switch out in flight), 2 = parked -- and a
    // NOTIFIED bit (4) folded in (the old separate `permit`). Every
    // transition is an atomic CAS/exchange: no lock protects it.
    uint32_t park_state;
    void* park_sync;                  // KoralParkSync*: bound carriers only
                                      // (their own condvar, issue 7)
    void* home;                       // this body's thread group (2026-12-03
                                      // model); NULL = foreign/ad-hoc entry
    uint32_t in_runqueue;
    struct __koral_VtCtx* rq_next;    // run-queue link
    struct __koral_VtCtx* group_prev; // home group's all-bodies back-link
    struct __koral_VtCtx* group_next; // home group's all-bodies link (dump)
    void* completion;                 // thread-handle to publish finish (or NULL)
    // ---- sanitizer fiber bookkeeping (issue 14; live only under TSan/ASan)
    void* sanitizer_fiber;            // TSan fiber handle for this stack
    void* asan_fake_stack;            // ASan fake-stack save across a swap
    // ---- P1b identity (carried by the fixed-home body) ----
    char name[64];                    // thread name for the overflow report
    void* cancellation;               // task-local cancellation state
    void* cancellation_binding_top;   // stack for nested structured scopes
    void* ginit_stack;                // global-init chain (was thread-local)
    uint32_t ginit_depth;
    uint32_t ginit_cap;
} __koral_VtCtx;

// Lazily bind a BOUND context to a thread that enters the runtime without one
// (OS-thread entries, foreign entries): identity unification -- everything
// that touches the runtime IS a virtual thread.
__koral_VtCtx* __koral_vt_ensure_bound(void);

// The currently running execution context (virtual thread, or the carrier
// thread's own worker context). NULL until the first switch on this thread.
__koral_VtCtx* __koral_vt_current(void);

// Create a virtual-thread context: policy stack (stack_size 0 = 8MB default;
// floor and page rounding exactly like threads) + one guard page, entry frame
// set up so the first switch-in runs fn(arg) and returns to the creator's
// context. Returns 0 on success.
int32_t __koral_vt_ctx_create(__koral_VtCtx* ctx, uint64_t stack_size,
                              void (*fn)(void*), void* arg);
// Switch in `to` (the caller's context is saved; it resumes when someone
// switches back to it).
void __koral_vt_swap_to(__koral_VtCtx* to);
// Free a finished (or never-switched) context. Never destroys the running one.
void __koral_vt_ctx_destroy(__koral_VtCtx* ctx);

// ---- Virtual-thread scheduler (virtual-thread-design.md P1) ----------------
// Park-based waiting: every blocking primitive bottoms out in park/unpark
// with LockSupport-style permit semantics. A group body parks by swapping to
// its group's loop; a foreign/ad-hoc entry without a group parks by blocking
// its carrier.

// Spawn a body with its own policy stack into the current thread's group.
// Bodies never migrate; a caller without a group must use Task.parallel.
// Returns 0 on success.
int32_t __koral_vt_spawn(struct __koral_VtCtx* ctx, uint64_t stack_size,
                         void (*fn)(void*), void* arg);
// Yield the current virtual thread (queued behind whatever else is runnable).
// Carrier threads without a schedulable context fall back to an OS yield.
void __koral_vt_yield_now(void);
// Observability (2026-12-05): print every thread group and its execution
// bodies (running / queued / parked) to stderr. Best-effort debug dump -- the
// stall watchdog prints one automatically when a group has runnable bodies
// but no dispatch for KORAL_STALL_REPORT_MS (default 5000; 0 disables).
void __koral_dump_state(void);
// Timed sleep on the scheduler timer (parks; does not block the carrier).
void __koral_vt_sleep_ms(uint64_t ms);

// Pollable kernel sources. eventfd/inotify/pidfd are Linux surfaces; on other
// platforms they return ENOSYS. All blocking reads/waits park on the current
// thread group's native poller rather than occupying its carrier.
int64_t __koral_eventfd_create(uint64_t initial, int32_t flags);
int64_t __koral_eventfd_read(int64_t fd, uint64_t* value);
int64_t __koral_eventfd_write(int64_t fd, uint64_t value);
int32_t __koral_eventfd_close(int64_t fd);
int64_t __koral_inotify_init(int32_t flags);
int32_t __koral_inotify_add_watch(
    int64_t fd, const uint8_t* path, uint32_t mask);
int32_t __koral_inotify_rm_watch(int64_t fd, int32_t watch);
int64_t __koral_inotify_read(
    int64_t fd, uint8_t* buffer, uint64_t capacity);
int32_t __koral_inotify_close(int64_t fd);
int64_t __koral_pidfd_open(uint32_t pid, int32_t flags);
int32_t __koral_pidfd_wait(int64_t fd, int64_t timeout_ms);
int32_t __koral_pidfd_close(int64_t fd);
// (run_blocking compensation retired with the worker pool, 2026-12-03:
// blocking a body stalls its thread group by contract -- long blocking calls
// belong in Task.parallel.)

// Inline the ARC fast paths. Swift/LLVM ARC optimizations (`ARCOptimizer` and
// ARC contraction) can remove redundant retain/release pairs only when the
// optimizer sees these functions. When they were external, generated C had to
// treat every reference-count operation as an opaque call, so no pair could be
// removed and each also paid a call cost. Following the Swift runtime, keep
// fast paths inline and slow paths (destruction + release) out of line to
// avoid bloating every call site.
//
// Immortal (static literal): the control block's `strong_count` is -1 and is
// never freed. This is the same technique as Swift's immortal objects and
// replaces the `control == NULL` sentinel. An immortal block's `weak_count`
// uses the same -1 sentinel; weak operations return early when they read
// `strong == -1`, so a downgrade/release cannot send a static block to free.
#define KORAL_IMMORTAL_REFCOUNT (-1)

// Destruction-window sentinel: when strong references reach zero and
// destruction begins, `strong_count` becomes -2 and returns to 0 afterward.
// retain/release return early for **any** negative count (their operations on
// `drop(self)` during destruction are no-ops that prevent recursive
// destruction), but weak operations return early only for immortal (-1); the
// implicit weak remains during destruction and its count still decrements.
#define KORAL_DESTROYING_REFCOUNT (-2)

// Slow path: after strong references reach zero, call the dtor to destroy the
// payload, then release the implicit weak held while the "payload is alive".
// Freeing is determined solely by weak_count crossing zero (see
// __koral_weak_release).
void __koral_release_slow(struct __koral_Control* control, __koral_Dtor dtor);

// ---- Unified storage block (slice design) ---------------------------------
// Block layout: [ Control | len | cap | transient_depth | element region... ],
// with a 32-byte header (all three fields are Koral `Int` = `uintptr_t`).
// The element region starts at block address +
// align_up(32, element alignment), with stride elem_size. The handle is the
// payload (`&len`), matching the thin-pointer convention.
//
// The immortal empty block is a static constant with strong = weak = -1 and
// len = cap = transient_depth = 0, held by empty owners/windows. Synthesized
// release returns early on the negative sentinel, preventing
// `release(NULL)` (which would compute NULL - sizeof(Control)). The constant
// lives in a **writable section** (`.data`, not `.rodata`): growth/block-release
// paths must skip length writes for negative sentinels, and writability is a
// second safeguard; writing `len` in `.rodata` would make an empty list
// segfault on its first push.
void* __koral_empty_block(void);

// Allocate a unified storage block with capacity for `cap` elements (stride
// elem_size, element region aligned to elem_align) and `len = 0`;
// strong = 1 / weak = 1, including the implicit weak and matching managed
// construction in codegen. elem_align is a power of two from 1 through 8;
// total block overhead is align_up(32, elem_align) + cap × elem_size.
void* __koral_block_alloc(uint64_t cap, uint64_t elem_size, uint64_t elem_align);

// Read-only observation of the strong reference count for slice-design
// escape checks: does not modify the count. Negative sentinels (immortal -1 /
// destruction window -2) are returned unchanged for the caller to interpret.
int32_t __koral_strong_count(uint8_t* payload);

// Internal block state shared by owners and slices. It lives in its own
// payload word and is orthogonal to the complete-width len/cap fields:
// metadata remains readable while slots are temporarily uninitialized, but
// element observers must not proceed.
void __koral_block_transient_enter(intptr_t* payload);
void __koral_block_transient_leave(intptr_t* payload);
int32_t __koral_block_transient_depth(intptr_t* payload);

// ---- Control-layer primitives ----
// Inputs are control-block pointers. These are only for `_value` wrappers and
// weak-reference internals; generated code always uses the `_value` form
// below because thin-pointer handles store the payload address. Weak
// references use control rather than payload because payload may already be
// destroyed while the weak reference must still inspect strong_count to
// determine whether upgrade is possible.
//
// Memory ordering (the Swift/Rust Arc protocol): retain is a relaxed
// increment, publishing no data and only raising the count. Release is a
// release decrement, publishing "earlier writes to the payload". The thread
// that reaches zero inserts an acquire fence before destruction, synchronizing
// with all earlier release decrements so it can safely observe payload state
// left by other threads. Seq_cst is pure overhead for these operations.
static inline void __koral_retain(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int count = atomic_load_explicit(&control->strong_count, memory_order_relaxed);
    if (count >= 0) {
        atomic_fetch_add_explicit(&control->strong_count, 1, memory_order_relaxed);
        return;
    }
    if (count == KORAL_IMMORTAL_REFCOUNT) return;  // Static literal: no-op.
    // Destruction window: resurrection is forbidden, but operations **must
    // be accounted**. The count moves below -2; if strong_count is no longer
    // -2 when the destructor body ends, a handle escaped the drop body (for
    // example, `self` was stored elsewhere). __koral_release_slow reports the
    // error instead of allowing that handle to become a dangling pointer.
    atomic_fetch_add_explicit(&control->strong_count, -1, memory_order_relaxed);
}

static inline void __koral_release(void* raw_control, __koral_Dtor dtor) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int count = atomic_load_explicit(&control->strong_count, memory_order_relaxed);
    if (count >= 0) {
        int prev = atomic_fetch_sub_explicit(&control->strong_count, 1, memory_order_release);
        if (prev == 1) {
            atomic_thread_fence(memory_order_acquire);
            __koral_release_slow(control, dtor);
        }
        return;
    }
    if (count == KORAL_IMMORTAL_REFCOUNT) return;
    // Destruction window: symmetrically to retain accounting, move the count
    // back toward -2.
    atomic_fetch_add_explicit(&control->strong_count, 1, memory_order_relaxed);
}

// ---- RC observation (testing exact retain/release counts) ------------------
// **Removed from the release surface**: the entire block is wrapped in
// KORAL_RC_STATS, leaving normal builds (`koralc build` and all release
// artifacts) untouched: the four value-layer RC entries add no branches,
// globals, or symbols. The test surface compiles this separately with
// -DKORAL_RC_STATS in verify.sh's "rc counter pins" stage and manually links
// it after C emission; that stage's "release surface OK" inverse pin ensures
// normal builds cannot find this block. When enabled, calls through the four
// value-layer RC entries accumulate in two counters (single-thread precision),
// allowing tests to pin exact counts for "one copy, one retain/release pair"
// and "last move omits one pair."
#ifdef KORAL_RC_STATS
extern int __koral_rc_stats_enabled;
extern uint64_t __koral_rc_stats_retain_total;
extern uint64_t __koral_rc_stats_release_total;
void __koral_rc_stats_enable(void);
uint64_t __koral_rc_stats_retains(void);
uint64_t __koral_rc_stats_releases(void);
#define __KORAL_RC_COUNT(field)     do { if (__koral_rc_stats_enabled) __koral_rc_stats_##field++; } while (0)
#else
#define __KORAL_RC_COUNT(field) ((void)0)
#endif

// ---- Value-layer API (generated code uses this pair) -----------------------
// The input is a payload pointer, and its reference-count block is always at
// ptr - 1. A release dtor is drop glue for "destroying this payload in place",
// monomorphized at the release call site. Types with no drop glue pass NULL;
// trait objects pass the vtable's base.destroy.
static inline void __koral_retain_value(void* payload) {
    if (!payload) return;
    __KORAL_RC_COUNT(retain_total);
    __koral_retain(__koral_control_of(payload));
}
static inline void __koral_release_value(void* payload, __koral_Dtor dtor) {
    if (!payload) return;
    __KORAL_RC_COUNT(release_total);
    __koral_release(__koral_control_of(payload), dtor);
}

void __koral_weak_retain(void* raw_control);
void __koral_weak_release(void* raw_control);
// Reusable drop glue for "destroying a C value in place". All three are
// independent of the concrete type and can be passed directly as
// __koral_Dtor to __koral_release_value. Drop for a normal reference
// (`struct __koral_Ref`) depends on its inner type and therefore is not type
// independent; codegen monomorphizes the thunk for that inner type.
void __koral_weakref_drop(void* raw_weak_ref);
void __koral_traitref_drop(void* raw_trait_ref);
void __koral_closure_drop(void* raw_closure);

struct __koral_WeakRef __koral_downgrade_ref(struct __koral_Ref r);
struct __koral_Ref __koral_upgrade_ref(struct __koral_WeakRef w, int* success);

void __koral_closure_retain(struct __koral_Closure closure);
void __koral_closure_release(struct __koral_Closure closure);
void __koral_closure_drop(void* raw_closure);

// ---- Non-atomic RC family (concurrency-design.md, RC routing) --------------
//
// Managed objects whose static types are **non-sendable** do not cross threads
// (or cross only under a developer's `unsafe sendable` promise, with RC races
// inside the promised scope), so their counters reduce to ordinary integer
// operations: load/add/store, without RMW. Sendable types, including
// `unsafe sendable`, still use the atomic family above.
//
// Both families share the same `struct __koral_Control`; **one block is
// touched by only one family**. The family's selection comes from the
// object's static type at each codegen call site (`uses_nonatomic_rc`), and
// the families are never mixed for one block. The non-atomic family reads and
// writes `_Atomic int` storage as ordinary `int` (lock-free atomics have the
// same representation and alignment as `int`) to gain a lock-free-instruction
// fast path.
//
// Sentinel semantics match the atomic family one for one:
//   - Immortal (strong = -1): retain/release return early, and weak operations
//     return early after reading -1. downgrade/upgrade do not touch the
//     sentinel (upgrade always fails for -1).
//   - Destruction window (strong = -2): retain/release preserve the sign to
//     prevent `drop(self)` resurrection and recursive destruction, while
//     accounting toward -2 (retain decrements, release increments). If the
//     count is not -2 after the destructor body, `self` escaped the drop body
//     on balance and the slow path reports it; the weak count still
//     decrements normally.
//   - The sole free decision point is still the decrement that brings
//     weak_count to 0 (the RcBox protocol).
void __koral_release_slow_nonatomic(struct __koral_Control* control, __koral_Dtor dtor);

static inline void __koral_retain_nonatomic(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int* strong = (int*)&control->strong_count;
    if (*strong >= 0) {
        *strong += 1;
        return;
    }
    if (*strong == KORAL_IMMORTAL_REFCOUNT) return;
    *strong -= 1;  // Destruction-window accounting.
}

static inline void __koral_release_nonatomic(void* raw_control, __koral_Dtor dtor) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int* strong = (int*)&control->strong_count;
    if (*strong >= 0) {
        int prev = *strong;
        *strong = prev - 1;
        if (prev == 1) {
            __koral_release_slow_nonatomic(control, dtor);
        }
        return;
    }
    if (*strong == KORAL_IMMORTAL_REFCOUNT) return;
    *strong += 1;  // Destruction-window accounting.
}

// ---- Non-atomic value-layer API (generated code uses this pair) ------------
// Inputs match the atomic family: a payload pointer whose count block is
// fixed at ptr - 1.
static inline void __koral_retain_value_nonatomic(void* payload) {
    if (!payload) return;
    __KORAL_RC_COUNT(retain_total);
    __koral_retain_nonatomic(__koral_control_of(payload));
}
static inline void __koral_release_value_nonatomic(void* payload, __koral_Dtor dtor) {
    if (!payload) return;
    __KORAL_RC_COUNT(release_total);
    __koral_release_nonatomic(__koral_control_of(payload), dtor);
}

void __koral_weak_retain_nonatomic(void* raw_control);
void __koral_weak_release_nonatomic(void* raw_control);
void __koral_weakref_drop_nonatomic(void* raw_weak_ref);
void __koral_traitref_drop_nonatomic(void* raw_trait_ref);
void __koral_closure_drop_nonatomic(void* raw_closure);

struct __koral_WeakRef __koral_downgrade_ref_nonatomic(struct __koral_Ref r);
struct __koral_Ref __koral_upgrade_ref_nonatomic(struct __koral_WeakRef w, int* success);

void __koral_closure_retain_nonatomic(struct __koral_Closure closure);
void __koral_closure_release_nonatomic(struct __koral_Closure closure);

KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_add(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_sub(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_mul(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_div(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_mod(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_neg(const char* loc);
KORAL_COLD KORAL_NORETURN void __koral_panic_overflow_shift(const char* loc);
uint8_t* __koral_format_float64(double value, uint8_t type_char, intptr_t precision, int alt_form);

/* Unicode case mapping and character classification (generated range tables). */
uint32_t __koral_rune_upper(uint32_t cp);
uint32_t __koral_rune_lower(uint32_t cp);
uint32_t __koral_rune_simple_case_fold(uint32_t cp);
uint32_t __koral_rune_properties(uint32_t cp);
int32_t __koral_rune_is_alpha(uint32_t cp);
int32_t __koral_rune_is_numeric(uint32_t cp);
int32_t __koral_rune_is_upper(uint32_t cp);
int32_t __koral_rune_is_lower(uint32_t cp);
int32_t __koral_unicode_transform(
    uint8_t* input,
    size_t input_length,
    int32_t mode,
    uint8_t** output,
    uint64_t* output_length
);
void __koral_unicode_release(uint8_t* output);

#ifdef __cplusplus
}
#endif

// ============================================================================
// Checked arithmetic: add, sub, mul for all 10 integer types
// ============================================================================

// Checked-arithmetic capability probe. __builtin_*_overflow exists on Clang
// (every target -- clang-cl and the MSVC ABI define _MSC_VER too) and on GCC
// 5+. __has_builtin is the reliable probe; the __GNUC__ arm covers GCC < 10,
// where __has_builtin itself is missing. _MSC_VER must NOT be read as "no
// builtins": Clang defines it when targeting the MSVC ABI, and gating on it
// sent every Windows Clang build down the division-based fallback.
#if defined(__has_builtin)
#  if __has_builtin(__builtin_add_overflow) && __has_builtin(__builtin_sub_overflow) && __has_builtin(__builtin_mul_overflow)
#    define KORAL_HAS_BUILTIN_OVERFLOW 1
#  endif
#elif defined(__GNUC__)
#  define KORAL_HAS_BUILTIN_OVERFLOW 1
#endif

#if defined(KORAL_HAS_BUILTIN_OVERFLOW)
// ---- GCC/Clang path using __builtin_*_overflow ----

#define KORAL_DEFINE_CHECKED_ADD(type, suffix) \
    static inline type koral_checked_add_##suffix(type a, type b, const char* loc) { \
        type result; \
        if (__builtin_add_overflow(a, b, &result)) { \
            __koral_panic_overflow_add(loc); \
        } \
        return result; \
    }

#define KORAL_DEFINE_CHECKED_SUB(type, suffix) \
    static inline type koral_checked_sub_##suffix(type a, type b, const char* loc) { \
        type result; \
        if (__builtin_sub_overflow(a, b, &result)) { \
            __koral_panic_overflow_sub(loc); \
        } \
        return result; \
    }

#define KORAL_DEFINE_CHECKED_MUL(type, suffix) \
    static inline type koral_checked_mul_##suffix(type a, type b, const char* loc) { \
        type result; \
        if (__builtin_mul_overflow(a, b, &result)) { \
            __koral_panic_overflow_mul(loc); \
        } \
        return result; \
    }

#else
// ---- MSVC fallback ----

#define KORAL_DEFINE_CHECKED_SIGNED_ADD(type, suffix, type_min, type_max) \
    static inline type koral_checked_add_##suffix(type a, type b, const char* loc) { \
        if ((b > 0 && a > (type_max) - b) || (b < 0 && a < (type_min) - b)) { \
            __koral_panic_overflow_add(loc); \
        } \
        return a + b; \
    }

#define KORAL_DEFINE_CHECKED_SIGNED_SUB(type, suffix, type_min, type_max) \
    static inline type koral_checked_sub_##suffix(type a, type b, const char* loc) { \
        if ((b < 0 && a > (type_max) + b) || (b > 0 && a < (type_min) + b)) { \
            __koral_panic_overflow_sub(loc); \
        } \
        return a - b; \
    }

#define KORAL_DEFINE_CHECKED_SIGNED_MUL_WIDE(type, suffix, wide_type, type_min, type_max) \
    static inline type koral_checked_mul_##suffix(type a, type b, const char* loc) { \
        wide_type result = (wide_type)a * (wide_type)b; \
        if (result > (wide_type)(type_max) || result < (wide_type)(type_min)) { \
            __koral_panic_overflow_mul(loc); \
        } \
        return (type)result; \
    }

#define KORAL_DEFINE_CHECKED_SIGNED_MUL_NARROW(type, suffix, type_min, type_max) \
    static inline type koral_checked_mul_##suffix(type a, type b, const char* loc) { \
        if (a > 0) { \
            if (b > 0) { \
                if (a > (type_max) / b) __koral_panic_overflow_mul(loc); \
            } else { \
                if (b < (type_min) / a) __koral_panic_overflow_mul(loc); \
            } \
        } else { \
            if (b > 0) { \
                if (a < (type_min) / b) __koral_panic_overflow_mul(loc); \
            } else { \
                if (a != 0 && b < (type_max) / a) __koral_panic_overflow_mul(loc); \
            } \
        } \
        return a * b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_ADD(type, suffix, type_max) \
    static inline type koral_checked_add_##suffix(type a, type b, const char* loc) { \
        if (a > (type_max) - b) { \
            __koral_panic_overflow_add(loc); \
        } \
        return a + b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_SUB(type, suffix) \
    static inline type koral_checked_sub_##suffix(type a, type b, const char* loc) { \
        if (a < b) { \
            __koral_panic_overflow_sub(loc); \
        } \
        return a - b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_MUL(type, suffix, type_max) \
    static inline type koral_checked_mul_##suffix(type a, type b, const char* loc) { \
        if (a != 0 && b > (type_max) / a) { \
            __koral_panic_overflow_mul(loc); \
        } \
        return a * b; \
    }

#endif // KORAL_HAS_BUILTIN_OVERFLOW

#if defined(KORAL_HAS_BUILTIN_OVERFLOW)
KORAL_DEFINE_CHECKED_ADD(int8_t, i8)
KORAL_DEFINE_CHECKED_SUB(int8_t, i8)
KORAL_DEFINE_CHECKED_MUL(int8_t, i8)
KORAL_DEFINE_CHECKED_ADD(int16_t, i16)
KORAL_DEFINE_CHECKED_SUB(int16_t, i16)
KORAL_DEFINE_CHECKED_MUL(int16_t, i16)
KORAL_DEFINE_CHECKED_ADD(int32_t, i32)
KORAL_DEFINE_CHECKED_SUB(int32_t, i32)
KORAL_DEFINE_CHECKED_MUL(int32_t, i32)
KORAL_DEFINE_CHECKED_ADD(int64_t, i64)
KORAL_DEFINE_CHECKED_SUB(int64_t, i64)
KORAL_DEFINE_CHECKED_MUL(int64_t, i64)
KORAL_DEFINE_CHECKED_ADD(intptr_t, isize)
KORAL_DEFINE_CHECKED_SUB(intptr_t, isize)
KORAL_DEFINE_CHECKED_MUL(intptr_t, isize)
KORAL_DEFINE_CHECKED_ADD(uint8_t, u8)
KORAL_DEFINE_CHECKED_SUB(uint8_t, u8)
KORAL_DEFINE_CHECKED_MUL(uint8_t, u8)
KORAL_DEFINE_CHECKED_ADD(uint16_t, u16)
KORAL_DEFINE_CHECKED_SUB(uint16_t, u16)
KORAL_DEFINE_CHECKED_MUL(uint16_t, u16)
KORAL_DEFINE_CHECKED_ADD(uint32_t, u32)
KORAL_DEFINE_CHECKED_SUB(uint32_t, u32)
KORAL_DEFINE_CHECKED_MUL(uint32_t, u32)
KORAL_DEFINE_CHECKED_ADD(uint64_t, u64)
KORAL_DEFINE_CHECKED_SUB(uint64_t, u64)
KORAL_DEFINE_CHECKED_MUL(uint64_t, u64)
KORAL_DEFINE_CHECKED_ADD(uintptr_t, usize)
KORAL_DEFINE_CHECKED_SUB(uintptr_t, usize)
KORAL_DEFINE_CHECKED_MUL(uintptr_t, usize)
#else
KORAL_DEFINE_CHECKED_SIGNED_ADD(int8_t, i8, INT8_MIN, INT8_MAX)
KORAL_DEFINE_CHECKED_SIGNED_SUB(int8_t, i8, INT8_MIN, INT8_MAX)
KORAL_DEFINE_CHECKED_SIGNED_MUL_WIDE(int8_t, i8, int16_t, INT8_MIN, INT8_MAX)
KORAL_DEFINE_CHECKED_SIGNED_ADD(int16_t, i16, INT16_MIN, INT16_MAX)
KORAL_DEFINE_CHECKED_SIGNED_SUB(int16_t, i16, INT16_MIN, INT16_MAX)
KORAL_DEFINE_CHECKED_SIGNED_MUL_WIDE(int16_t, i16, int32_t, INT16_MIN, INT16_MAX)
KORAL_DEFINE_CHECKED_SIGNED_ADD(int32_t, i32, INT32_MIN, INT32_MAX)
KORAL_DEFINE_CHECKED_SIGNED_SUB(int32_t, i32, INT32_MIN, INT32_MAX)
KORAL_DEFINE_CHECKED_SIGNED_MUL_WIDE(int32_t, i32, int64_t, INT32_MIN, INT32_MAX)
KORAL_DEFINE_CHECKED_SIGNED_ADD(int64_t, i64, INT64_MIN, INT64_MAX)
KORAL_DEFINE_CHECKED_SIGNED_SUB(int64_t, i64, INT64_MIN, INT64_MAX)
KORAL_DEFINE_CHECKED_SIGNED_MUL_NARROW(int64_t, i64, INT64_MIN, INT64_MAX)
KORAL_DEFINE_CHECKED_SIGNED_ADD(intptr_t, isize, INTPTR_MIN, INTPTR_MAX)
KORAL_DEFINE_CHECKED_SIGNED_SUB(intptr_t, isize, INTPTR_MIN, INTPTR_MAX)
KORAL_DEFINE_CHECKED_SIGNED_MUL_NARROW(intptr_t, isize, INTPTR_MIN, INTPTR_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_ADD(uint8_t, u8, UINT8_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_SUB(uint8_t, u8)
KORAL_DEFINE_CHECKED_UNSIGNED_MUL(uint8_t, u8, UINT8_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_ADD(uint16_t, u16, UINT16_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_SUB(uint16_t, u16)
KORAL_DEFINE_CHECKED_UNSIGNED_MUL(uint16_t, u16, UINT16_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_ADD(uint32_t, u32, UINT32_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_SUB(uint32_t, u32)
KORAL_DEFINE_CHECKED_UNSIGNED_MUL(uint32_t, u32, UINT32_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_ADD(uint64_t, u64, UINT64_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_SUB(uint64_t, u64)
KORAL_DEFINE_CHECKED_UNSIGNED_MUL(uint64_t, u64, UINT64_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_ADD(uintptr_t, usize, UINTPTR_MAX)
KORAL_DEFINE_CHECKED_UNSIGNED_SUB(uintptr_t, usize)
KORAL_DEFINE_CHECKED_UNSIGNED_MUL(uintptr_t, usize, UINTPTR_MAX)
#endif

#define KORAL_DEFINE_CHECKED_SIGNED_DIV(type, suffix, type_min) \
    static inline type koral_checked_div_##suffix(type a, type b, const char* loc) { \
        if (b == 0) { \
            __koral_panic_division_by_zero(loc); \
        } \
        if (a == (type_min) && b == -1) { \
            __koral_panic_overflow_div(loc); \
        } \
        return a / b; \
    }

#define KORAL_DEFINE_CHECKED_SIGNED_MOD(type, suffix, type_min) \
    static inline type koral_checked_mod_##suffix(type a, type b, const char* loc) { \
        if (b == 0) { \
            __koral_panic_remainder_by_zero(loc); \
        } \
        if (a == (type_min) && b == -1) { \
            __koral_panic_overflow_mod(loc); \
        } \
        return a % b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_DIV(type, suffix) \
    static inline type koral_checked_div_##suffix(type a, type b, const char* loc) { \
        if (b == 0) { \
            __koral_panic_division_by_zero(loc); \
        } \
        return a / b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_MOD(type, suffix) \
    static inline type koral_checked_mod_##suffix(type a, type b, const char* loc) { \
        if (b == 0) { \
            __koral_panic_remainder_by_zero(loc); \
        } \
        return a % b; \
    }

KORAL_DEFINE_CHECKED_SIGNED_DIV(int8_t, i8, INT8_MIN)
KORAL_DEFINE_CHECKED_SIGNED_MOD(int8_t, i8, INT8_MIN)
KORAL_DEFINE_CHECKED_SIGNED_DIV(int16_t, i16, INT16_MIN)
KORAL_DEFINE_CHECKED_SIGNED_MOD(int16_t, i16, INT16_MIN)
KORAL_DEFINE_CHECKED_SIGNED_DIV(int32_t, i32, INT32_MIN)
KORAL_DEFINE_CHECKED_SIGNED_MOD(int32_t, i32, INT32_MIN)
KORAL_DEFINE_CHECKED_SIGNED_DIV(int64_t, i64, INT64_MIN)
KORAL_DEFINE_CHECKED_SIGNED_MOD(int64_t, i64, INT64_MIN)
KORAL_DEFINE_CHECKED_SIGNED_DIV(intptr_t, isize, INTPTR_MIN)
KORAL_DEFINE_CHECKED_SIGNED_MOD(intptr_t, isize, INTPTR_MIN)
KORAL_DEFINE_CHECKED_UNSIGNED_DIV(uint8_t, u8)
KORAL_DEFINE_CHECKED_UNSIGNED_MOD(uint8_t, u8)
KORAL_DEFINE_CHECKED_UNSIGNED_DIV(uint16_t, u16)
KORAL_DEFINE_CHECKED_UNSIGNED_MOD(uint16_t, u16)
KORAL_DEFINE_CHECKED_UNSIGNED_DIV(uint32_t, u32)
KORAL_DEFINE_CHECKED_UNSIGNED_MOD(uint32_t, u32)
KORAL_DEFINE_CHECKED_UNSIGNED_DIV(uint64_t, u64)
KORAL_DEFINE_CHECKED_UNSIGNED_MOD(uint64_t, u64)
KORAL_DEFINE_CHECKED_UNSIGNED_DIV(uintptr_t, usize)
KORAL_DEFINE_CHECKED_UNSIGNED_MOD(uintptr_t, usize)

#define KORAL_DEFINE_CHECKED_SIGNED_SHL(type, unsigned_type, suffix, bit_width) \
    static inline type koral_checked_shl_##suffix(type a, type b, const char* loc) { \
        if (b < 0 || b >= (bit_width)) { \
            __koral_panic_overflow_shift(loc); \
        } \
        return (type)((unsigned_type)a << b); \
    }

#define KORAL_DEFINE_CHECKED_SIGNED_SHR(type, suffix, bit_width) \
    static inline type koral_checked_shr_##suffix(type a, type b, const char* loc) { \
        if (b < 0 || b >= (bit_width)) { \
            __koral_panic_overflow_shift(loc); \
        } \
        return a >> b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_SHL(type, suffix, bit_width) \
    static inline type koral_checked_shl_##suffix(type a, type b, const char* loc) { \
        if (b >= (bit_width)) { \
            __koral_panic_overflow_shift(loc); \
        } \
        return a << b; \
    }

#define KORAL_DEFINE_CHECKED_UNSIGNED_SHR(type, suffix, bit_width) \
    static inline type koral_checked_shr_##suffix(type a, type b, const char* loc) { \
        if (b >= (bit_width)) { \
            __koral_panic_overflow_shift(loc); \
        } \
        return a >> b; \
    }

KORAL_DEFINE_CHECKED_SIGNED_SHL(int8_t, uint8_t, i8, 8)
KORAL_DEFINE_CHECKED_SIGNED_SHR(int8_t, i8, 8)
KORAL_DEFINE_CHECKED_SIGNED_SHL(int16_t, uint16_t, i16, 16)
KORAL_DEFINE_CHECKED_SIGNED_SHR(int16_t, i16, 16)
KORAL_DEFINE_CHECKED_SIGNED_SHL(int32_t, uint32_t, i32, 32)
KORAL_DEFINE_CHECKED_SIGNED_SHR(int32_t, i32, 32)
KORAL_DEFINE_CHECKED_SIGNED_SHL(int64_t, uint64_t, i64, 64)
KORAL_DEFINE_CHECKED_SIGNED_SHR(int64_t, i64, 64)
KORAL_DEFINE_CHECKED_SIGNED_SHL(intptr_t, uintptr_t, isize, (int)(sizeof(intptr_t) * 8))
KORAL_DEFINE_CHECKED_SIGNED_SHR(intptr_t, isize, (int)(sizeof(intptr_t) * 8))
KORAL_DEFINE_CHECKED_UNSIGNED_SHL(uint8_t, u8, 8)
KORAL_DEFINE_CHECKED_UNSIGNED_SHR(uint8_t, u8, 8)
KORAL_DEFINE_CHECKED_UNSIGNED_SHL(uint16_t, u16, 16)
KORAL_DEFINE_CHECKED_UNSIGNED_SHR(uint16_t, u16, 16)
KORAL_DEFINE_CHECKED_UNSIGNED_SHL(uint32_t, u32, 32)
KORAL_DEFINE_CHECKED_UNSIGNED_SHR(uint32_t, u32, 32)
KORAL_DEFINE_CHECKED_UNSIGNED_SHL(uint64_t, u64, 64)
KORAL_DEFINE_CHECKED_UNSIGNED_SHR(uint64_t, u64, 64)
KORAL_DEFINE_CHECKED_UNSIGNED_SHL(uintptr_t, usize, (uintptr_t)(sizeof(uintptr_t) * 8))
KORAL_DEFINE_CHECKED_UNSIGNED_SHR(uintptr_t, usize, (uintptr_t)(sizeof(uintptr_t) * 8))

// Wrapping-family shifts: the amount is reduced modulo the width instead of
// panicking. A wrapped answer exists -- `WrappingInt8(1) << 9` masks 9 to 1
// and yields 2 -- so the family wraps; the plain family keeps the checked
// panic above. Both shift out bits are discarded the same way.
#define KORAL_DEFINE_WRAPPING_SIGNED_SHL(type, unsigned_type, suffix, bit_width) \
    static inline type koral_wrapping_shl_##suffix(type a, type b, const char* loc) { \
        return (type)((unsigned_type)a << (((unsigned_type)b) & (unsigned_type)((bit_width) - 1))); \
    }

#define KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(type, unsigned_type, suffix, bit_width) \
    static inline type koral_wrapping_shl_##suffix(type a, type b, const char* loc) { \
        return (type)(a << (((unsigned_type)b) & (unsigned_type)((bit_width) - 1))); \
    }

#define KORAL_DEFINE_WRAPPING_SHR(type, unsigned_type, suffix, bit_width) \
    static inline type koral_wrapping_shr_##suffix(type a, type b, const char* loc) { \
        return (type)(a >> (((unsigned_type)b) & (unsigned_type)((bit_width) - 1))); \
    }

KORAL_DEFINE_WRAPPING_SIGNED_SHL(int8_t, uint8_t, i8, 8)
KORAL_DEFINE_WRAPPING_SHR(int8_t, uint8_t, i8, 8)
KORAL_DEFINE_WRAPPING_SIGNED_SHL(int16_t, uint16_t, i16, 16)
KORAL_DEFINE_WRAPPING_SHR(int16_t, uint16_t, i16, 16)
KORAL_DEFINE_WRAPPING_SIGNED_SHL(int32_t, uint32_t, i32, 32)
KORAL_DEFINE_WRAPPING_SHR(int32_t, uint32_t, i32, 32)
KORAL_DEFINE_WRAPPING_SIGNED_SHL(int64_t, uint64_t, i64, 64)
KORAL_DEFINE_WRAPPING_SHR(int64_t, uint64_t, i64, 64)
KORAL_DEFINE_WRAPPING_SIGNED_SHL(intptr_t, uintptr_t, isize, (int)(sizeof(intptr_t) * 8))
KORAL_DEFINE_WRAPPING_SHR(intptr_t, uintptr_t, isize, (int)(sizeof(intptr_t) * 8))
KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(uint8_t, uint8_t, u8, 8)
KORAL_DEFINE_WRAPPING_SHR(uint8_t, uint8_t, u8, 8)
KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(uint16_t, uint16_t, u16, 16)
KORAL_DEFINE_WRAPPING_SHR(uint16_t, uint16_t, u16, 16)
KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(uint32_t, uint32_t, u32, 32)
KORAL_DEFINE_WRAPPING_SHR(uint32_t, uint32_t, u32, 32)
KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(uint64_t, uint64_t, u64, 64)
KORAL_DEFINE_WRAPPING_SHR(uint64_t, uint64_t, u64, 64)
KORAL_DEFINE_WRAPPING_UNSIGNED_SHL(uintptr_t, uintptr_t, usize, (uintptr_t)(sizeof(uintptr_t) * 8))
KORAL_DEFINE_WRAPPING_SHR(uintptr_t, uintptr_t, usize, (uintptr_t)(sizeof(uintptr_t) * 8))

#define KORAL_DEFINE_CHECKED_NEG(type, suffix, type_min) \
    static inline type koral_checked_neg_##suffix(type a, const char* loc) { \
        if (a == (type_min)) { \
            __koral_panic_overflow_neg(loc); \
        } \
        return -a; \
    }

KORAL_DEFINE_CHECKED_NEG(int8_t, i8, INT8_MIN)
KORAL_DEFINE_CHECKED_NEG(int16_t, i16, INT16_MIN)
KORAL_DEFINE_CHECKED_NEG(int32_t, i32, INT32_MIN)
KORAL_DEFINE_CHECKED_NEG(int64_t, i64, INT64_MIN)
KORAL_DEFINE_CHECKED_NEG(intptr_t, isize, INTPTR_MIN)

#endif // KORAL_RUNTIME_H
