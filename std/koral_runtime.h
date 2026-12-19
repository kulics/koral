#ifndef KORAL_RUNTIME_H
#define KORAL_RUNTIME_H

// v9: 非原子 RC 族与 codegen 守卫析构入口。
#define KORAL_RUNTIME_ABI_VERSION 9

#include <stdatomic.h>
#include <stdint.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

// 含 alloc_memory 的函数（缓冲增长、创建辅助）由 codegen 发这个属性：
// 内联进调用方后，冷路径（增长/创建）会把调用方撑过 C 内联器的阈值——热
// 循环里的 push 之类就再也内联不进去，每个元素付一次调用（实测 5M push
// 11ms vs 2ms）。保持不内联，容量检查留在内联后的调用方热路径上。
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
    void* ptr;   // 指向目标值；所属 control 块在 ptr - 1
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
    void* ptr;          // 指向目标值；所属 control 块在 ptr - 1
    const void* vtable; // 静态 vtable 实例，第一个成员是 struct __koral_VTableHeader _Base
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

// vtable 的公共前缀。每个 trait 的 vtable 结构体第一个成员必须是
// `struct __koral_VTableHeader _Base;`，于是 trait object 的类型擦除销毁可以
// 把 vtable 起始处直接转成本类型、取 `destroy`，而不用知道具体 trait。
// 对应 Swift 的 value witness table 被塞进 metadata 头的做法
// （但 Koral 的 trait object 一律装箱，不走扁平布局）。
//
// 字段名取 `_Base` 而不是 `base`：`base` 会和任何声明了 `base` 方法的 trait
// 撞出 duplicate member。`_Base` 落在 C 标识符转义区（`_` 开头 + 大写），
// Koral 方法名经转义后不可能落成这个名字。见 `escape_codegen_keyword`。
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
// 头只有两个引用计数（8 字节）。析构函数**不**存在头里 —— drop glue 在释放
// 调用点单态化，由调用方作为 `__koral_Dtor` 传进来；类型擦除的场景（trait
// object）改走 vtable 的 base.destroy。这与 Rust `RcBox { strong, weak, value }`
// 同构：头里没有 dtor，drop glue 在 `Rc::drop::<T>` 处单态化。
//
// 强弱生命周期协议（RcBox 形状）：weak_count 含一个**隐式 +1** ——「payload
// 还活着」本身持有一个 weak，显式弱句柄各自再 +1（因此新分配的块 weak_count
// 从 1 起，由 codegen 发射）。free 只有一个判定点：weak_count 递减到 0 的那次
// fetch_sub 的胜者释放整块；强路径在析构完成后释放隐式 weak，从不直接 free。
// 两个计数器互查（强看 weak、weak 看 strong）会给出两个释放者，并发下 double
// free —— 判定必须收敛到单一计数器的零穿越。
struct __koral_Control {
    _Atomic int strong_count;
    _Atomic int weak_count;
};

// Payload <-> control conversion for the merged [Control | payload] layout.
#define __koral_payload_of(control) \
    ((void*)((char*)(control) + sizeof(struct __koral_Control)))
#define __koral_control_of(payload) \
    ((struct __koral_Control*)((char*)(payload) - sizeof(struct __koral_Control)))

// ── Short object lock (concurrency-design.md §对象锁语义) ───────────────────
//
// 紧凑非重入互斥，作为 safe `type sendable mutable` 对象 payload 的隐藏首字段
// 与 `let mutable` 全局槽的保护锁。临界区只有一处机器级访问（一次字段读、
// 一次句柄换写）：RHS 在锁外求值、旧值在解锁后释放，任何时刻至多持一把锁，
// 所以**不需要可重入**（同线程重取即死锁 = 协议违约的响亮信号）。快路径一次
// CAS；慢路径平台 yield 退避（临界区短，不引 futex 依赖）。
//
// 契约：持锁者必须在退出临界区前释放（codegen 的 lock/unlock 成对发射保证）；
// 不得在持锁期间退出线程；锁内不跑用户代码（析构在解锁之后）。
struct __koral_Lock {
    _Atomic uint32_t held;
    uint32_t reserved;
};

void __koral_lock_init(struct __koral_Lock* lock);
void __koral_lock_acquire(struct __koral_Lock* lock);
void __koral_lock_release(struct __koral_Lock* lock);
// std/sync's SpinLock face (issue 8): the same lock behind a Koral-FFI
// signature -- a `struct __koral_Lock*` prototype would conflict with the
// generated `(*Int32) -> Void` decl in the case's translation unit.
void __koral_spin_init(int32_t* lock);
void __koral_spin_acquire(int32_t* lock);
void __koral_spin_release(int32_t* lock);

// ── Scalar slot atomics (concurrency-design.md §对象锁语义) ──────────────────
//
// safe `type sendable mutable` 的 `mutable` 标量字段（整数族/浮点/Bool/裸指针）
// 用这些做原子 load/store，顺序一致性。generated code 传 `sizeof(slot)`；
// 1/2/4/8 字节是全部标量字段形状，值按位拷贝（浮点与指针同样适用）。
//
// 这一族与下面的 atomic 整数族都是 `static inline` 住在头里：它们是每次
// 字段访问/计数器操作的全部成本，跨翻译单元的外联调用让优化器看不见这一层。
// 运行时只用 C11 `__atomic_*`（本文件的其余部分同样无条件依赖它，见
// `__koral_global_state_ready`），所以头里不需要平台分支。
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
// AtomicBool / AtomicInt / AtomicUInt 的 load/store/swap/CAS/fetch_add/fetch_sub，
// 顺序一致性。同样 `static inline` 住头里；Koral 侧是 `let foreign`，生成代码
// 会再发一份 `extern` 原型——C11 6.2.2p4：后一个 `extern` 声明沿用先前可见的
// `static` 声明的内部链接，两份声明共存且调用一律走这里的内联体。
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

// String 字节块的堆载荷布局。与 std/string.koral 的 `type mutable Bytes(data,
// 统一存储块的 payload 头（slice-design）：{len, cap, transient_depth}，元素区
// 内联其后（payload+24 = align_up(32, alignof(T))==32 处）。字面量发射
// （generate_string_literal ×2 编译器）与 __koral_string_alloc 同按此形组织
// 静态/动态块——三处一致是 ABI，改动要同步。
struct __koral_BlockPayload {
    uintptr_t len;
    uintptr_t cap;
    uintptr_t transient_depth;
};

// 单块 String 对象：一次分配
// [Control | payload{len,cap,transient_depth} | bytes(len + 1)]，
// 字节未初始化、仅 [len] 置 0（NUL 尾占 cap 的一格）。返回 payload 地址
// （即句柄里的 ptr）。strong=1 / weak=1 与 codegen 的受管构造一致。
// alloc_bytes intrinsic 的运行时侧。
void* __koral_string_alloc(uintptr_t len);

// The checked array allocator behind `alloc_memory`: a size that overflows
// the address space or cannot be served ends the process cleanly instead of
// handing back NULL (Rust's handle_alloc_error).
void* __koral_alloc_array(uint64_t count, uint64_t elem_size);

// memcmp 垫片：签名必须与 codegen 按 `let foreign` 声明生成的原型逐字一致
// （uint8_t* 而不是 const void*），否则同一翻译单元里两份声明冲突。
// 结果同 memcmp：首个差异字节的无符号序；0 表示前 n 字节相等。
int32_t __koral_memcmp(uint8_t* a, uint8_t* b, uintptr_t n);

void __koral_set_args(int32_t argc, uint8_t** argv);
// 运行生成 main 的函数体：__koral_set_args 之后，若当前线程的栈已达统一策略
// 默认（KORAL_DEFAULT_STACK_SIZE，8MB）就地执行 body；不足（ulimit -s 收紧的
// Linux 主栈、Windows PE 默认 1MB）则跳到一条 8MB 策略栈线程执行并回传退出码。
// 跳线程只是栈预算问题：body 里的全局初始化与用户 main 语义（含顺序）不变。
int32_t __koral_run_main(int32_t argc, uint8_t** argv, int (*body)(void));
// 设置当前线程的名字（线程栈溢出报告用）。名字存进线程本地 64 字节缓冲，
// 超长截断到 63 字节；控制字符（< 0x20、0x7F）存成 '.'，保证报告恒为单行。
// 未设过名字的线程在报告里显示 unnamed；__koral_run_main 把执行 body 的线程
// 命名为 main。签名与 codegen 按 `let unsafe foreign` 生成的原型逐字一致。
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

// ARC 快路径内联。
// Swift/LLVM 的 ARC 优化（`ARCOptimizer`、ARC contraction）能消掉冗余的
// retain/release 对，前提是优化器看得见这两个函数。原先它们是外部函数，
// 生成的 C 只能把每次引用计数都当成不透明调用——一对都消不掉，还多一层调用开销。
// 与 Swift 运行时的做法一致：快路径内联、慢路径（析构 + 释放）外联，
// 避免把每个调用点的体积撑大。
//
// Immortal（静态字面量）：control 块的 strong_count 为 -1，永不释放。
// 与 Swift 的 immortal object 同一做法，用来取代「control == NULL」哨兵。
// immortal 的 weak_count 同为哨兵值 -1；weak 操作读到 strong == -1 早退，
// 所以一次 downgrade/release 不会把静态块送进 free 路径。
#define KORAL_IMMORTAL_REFCOUNT (-1)

// 析构窗口哨兵（destroying）：强引用归零进入析构时把 strong_count 置 -2，
// 析构结束后恢复 0。retain/release 读到**任何**负数都早退（析构期间
// `drop(self)` 的 retain/release 是空操作，防析构递归），但 weak 操作只对
// immortal（-1）早退 —— 析构期间隐式 weak 仍在，weak 计数照常递减。
#define KORAL_DESTROYING_REFCOUNT (-2)

// 慢路径：强引用归零后调 dtor 销毁 payload，再释放「payload 存活」持有的
// 隐式 weak。free 由 weak_count 到 0 的唯一判定点决定（见 __koral_weak_release）。
void __koral_release_slow(struct __koral_Control* control, __koral_Dtor dtor);

// ---- 统一存储块（slice design）------------------------------------------
// 块布局：[ Control | len | cap | transient_depth | 元素区… ]，32B 头
// （全部三项是 Koral Int = uintptr_t），元素区基址 =
// 块地址 + align_up(32, 元素对齐)，步长 elem_size。
// 句柄 = payload（&len），与瘦指针约定一致。
//
// immortal 空块：strong = weak = -1、len = cap = transient_depth = 0 的静态
// 常量，空 owner/空窗持用——合成释放走负数早退，杜绝 release(NULL)
// （会算出 NULL - sizeof(Control)）。
// 常量落**可写段**（.data，非 .rodata）：增长/放块路径对负数哨兵跳过 len 写是
// 承重条款，可写段是双保险——.rodata 上写 len 会让空列表首次 push segfault。
void* __koral_empty_block(void);

// 分配统一存储块：容量 cap 个元素（步长 elem_size、元素区按 elem_align 对齐）、
// len = 0；strong = 1 / weak = 1（含隐式 weak，与 codegen 受管构造一致）。
// elem_align 取 1..8 的 2 次幂；块总开销 = align_up(32, elem_align) + cap×elem_size。
void* __koral_block_alloc(uint64_t cap, uint64_t elem_size, uint64_t elem_align);

// 强引用计数只读观测（slice design 的逃逸检查用）：不动计数；负数哨兵
// （immortal -1 / 析构窗口 -2）照常返回，判读归调用方。
int32_t __koral_strong_count(uint8_t* payload);

// Internal block state shared by owners and slices. It lives in its own
// payload word and is orthogonal to the complete-width len/cap fields:
// metadata remains readable while slots are temporarily uninitialized, but
// element observers must not proceed.
void __koral_block_transient_enter(uint8_t* payload);
void __koral_block_transient_leave(uint8_t* payload);
int32_t __koral_block_transient_depth(uint8_t* payload);

// ---- control 层原语 ----
// 入参是 control 块指针。仅供 `_value` 包装和弱引用内部使用；
// 生成代码一律走下面的 `_value` 形式（瘦指针句柄保存的是 payload 地址）。
// 弱引用为什么走 control 而不是 payload：weak 存的是 control 地址，
// 因为 payload 可能已经销毁，weak 仍要能查 strong_count 判断能否 upgrade。
//
// 内存序（Swift/Rust 的 Arc 协议）：retain 是 relaxed 增量——它不发布任何
// 数据，只抬计数；release 是 release 减量——它发布「此前对 payload 的写」；
// 计数归零的一方在析构前补一道 acquire fence，与所有更早的 release 减量同步，
// 从而安全地读到各线程留下的 payload 状态。seq_cst 对这两个操作是纯开销。
static inline void __koral_retain(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int count = atomic_load_explicit(&control->strong_count, memory_order_relaxed);
    if (count >= 0) {
        atomic_fetch_add_explicit(&control->strong_count, 1, memory_order_relaxed);
        return;
    }
    if (count == KORAL_IMMORTAL_REFCOUNT) return;  // 静态字面量：无操作
    // 析构窗口：不许复活，但**要记账**。计数朝 -2 以下走，析构体结束后
    // strong_count 不再是 -2 就说明有句柄逃出了 drop 体（`self` 被存进
    // 别处），__koral_release_slow 据此报错而不是让那个句柄变成悬垂指针。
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
    // 析构窗口：与 retain 的记账对称，把计数收回 -2。
    atomic_fetch_add_explicit(&control->strong_count, 1, memory_order_relaxed);
}

// ---- RC 观测（测试用：钉精确 retain/release 数）--------------------------
// **发布面剔除**：整块包在 KORAL_RC_STATS 里——普通构建（koralc build 与
// 一切发布产物）零痕迹：四个值层 RC 入口不加分支、无全局量、无符号。测试
// 面由 verify.sh 的 "rc counter pins" 站用 -DKORAL_RC_STATS 单独编出（emit-c
// 后手动链接），同站的 "release surface OK" 反钉保证普通构建搜不到这块。
// 打开后四个值层 RC 入口的调用计入两个计数器（单线程精度），测试用例据此
// 把「一次复制一对 retain/release」「末次移动省一对」钉成精确数字。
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

// ---- 值层 API（生成代码用这一对）----
// 入参是 payload 指针，引用计数块固定在 ptr - 1。
// release 的 dtor 是「原地销毁该 payload」的 drop glue，在释放调用点单态化；
// 没有 drop glue 的类型传 NULL。trait object 传 vtable 的 base.destroy。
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
// 「原地销毁一个 C 值」的可复用 drop glue。三者都与具体类型无关，
// 所以能直接当 __koral_Dtor 传给 __koral_release_value。
// 普通引用（struct __koral_Ref）的 drop 依赖内层类型，不是类型无关的，
// 因此不提供通用函数 —— 由 codegen 按内层类型单态化出 thunk。
void __koral_weakref_drop(void* raw_weak_ref);
void __koral_traitref_drop(void* raw_trait_ref);
void __koral_closure_drop(void* raw_closure);

struct __koral_WeakRef __koral_downgrade_ref(struct __koral_Ref r);
struct __koral_Ref __koral_upgrade_ref(struct __koral_WeakRef w, int* success);

void __koral_closure_retain(struct __koral_Closure closure);
void __koral_closure_release(struct __koral_Closure closure);
void __koral_closure_drop(void* raw_closure);

// ---- 非原子 RC 族（concurrency-design.md §RC 分流）--------------------------
//
// 静态类型确定为**非 sendable** 的受管对象不跨线程（或只经 `unsafe sendable`
// 的开发者承诺跨界，RC 竞态在承诺范围内），计数器退化为普通整数操作：
// load/add/store，无 RMW。sendable（含 `unsafe sendable`）仍走上面的原子族。
//
// 同一个 `struct __koral_Control` 两族共用；**一个块只由一族碰**——族由对象
// 的静态类型在每个 codegen 调用点决定（`uses_nonatomic_rc`），两族绝不混用
// 于同一块。非原子族以普通 `int` 读写 `_Atomic int` 存储（lock-free 原子与
// `int` 同表示同对齐），换取无锁指令的快路径。
//
// 哨兵语义与原子族逐一相同：
//   - immortal（strong = -1）：retain/release 早退，weak 操作读到 -1 早退，
//     downgrade/upgrade 不碰哨兵（upgrade 对 -1 一律失败）；
//   - 析构窗口（strong = -2）：retain/release 不改符号（防 `drop(self)` 复活
//     与析构递归）但朝 -2 记账（retain 减、release 加），析构体结束后计数
//     不是 -2 就是 `self` 净逃出了 drop 体，慢路径据此报错；weak 计数照常递减；
//   - free 唯一判定点仍是 weak_count 到 0 的那次递减（RcBox 协议）。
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
    *strong -= 1;  // 析构窗口记账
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
    *strong += 1;  // 析构窗口记账
}

// ---- 非原子族的值层 API（生成代码用这一对）----
// 入参与原子族一致：payload 指针，计数块固定在 ptr - 1。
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
