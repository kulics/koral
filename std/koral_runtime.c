// Koral runtime helpers (platform shims)

// glibc 只在 _GNU_SOURCE 下声明 pthread_getattr_np（线程栈界限查询用）。
// 必须在任何 include 之前定义；macOS/Windows 各自走 _np / Win32 路径，不受影响。
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include <ctype.h>
#include <signal.h>
#include "koral_runtime.h"

typedef struct CFile CFile;

static int32_t __koral_argc_storage = 0;
static uint8_t** __koral_argv_storage = NULL;

void __koral_set_args(int32_t argc, uint8_t** argv) {
    __koral_argc_storage = argc;
    __koral_argv_storage = argv;
}

int32_t __koral_argc(void) {
    return __koral_argc_storage;
}

uint8_t** __koral_argv(void) {
    return __koral_argv_storage;
}

// ── 小块 String 缓存 ──────────────────────────────────────────────────────
// malloc+free 一对 ≈14ns，是小串（to_string、字典键、插值）的成本大头。
// __koral_string_alloc 的小块（64B 槽 = Control + StringPayload + ≤39B 尾巴）
// 改从一块预留区分槽复用；回收判定 = 地址区间成员（O(1) 免查表），RC 协议、
// 块布局与 ABI 全部原样。区外块（大字符串、其它受管类型）照旧 malloc/free。
// 槽分配：线程本地 freelist（单线程访问，无 ABA）+ 线程本地 slab（slab 从区
// 内全局 bump 原子划取）；死块头 8 字节（strong/weak 槽已死）串 freelist。
// 区是一次性 malloc（POSIX 上大块 mmap 按需分页，未触碰页不占 RSS）；耗尽
// 后回落 malloc。
#define KORAL_STR_SLOT 64
#define KORAL_STR_SLAB_BYTES ((uintptr_t)256 * KORAL_STR_SLOT)
#define KORAL_STR_REGION_BYTES ((uintptr_t)32 * 1024 * 1024)

// 区指针与区界是**跨线程共享**的：每个线程在每个块 free 时都会读一次区间
// 判定（__koral_str_in_region），不是一次性读。全部原子读写（2026-11-12）：
// 发布序 top/end 先写、region 指针最后 release 发布；读侧先 acquire 读
// region、再读 end（thin-pointer-design.md §并发下的内存序）。
static _Atomic(char*) __koral_str_region = NULL;
static _Atomic(uintptr_t) __koral_str_region_end = 0;
static _Atomic(uintptr_t) __koral_str_region_top = 0;

static _Thread_local void* __koral_str_freelist = NULL;
static _Thread_local char* __koral_str_slab_next = NULL;
static _Thread_local char* __koral_str_slab_end = NULL;

// 惰性建区：CAS 竞争者自旋等发布。发布序（top/end 先于 region 指针）保证
// 看见 region 的线程一定看得见区界。
static void __koral_str_region_init(void) {
    static _Atomic int state = 0;
    int expected = 0;
    if (atomic_compare_exchange_strong(&state, &expected, 1)) {
        char* region = (char*)malloc(KORAL_STR_REGION_BYTES);
        if (region) {
            atomic_store_explicit(&__koral_str_region_end,
                (uintptr_t)region + KORAL_STR_REGION_BYTES, memory_order_relaxed);
            atomic_store_explicit(&__koral_str_region_top,
                (uintptr_t)region, memory_order_relaxed);
            atomic_store_explicit(&__koral_str_region, region, memory_order_release);
        } else {
            atomic_store(&state, 2);
        }
    } else {
        while (atomic_load(&state) == 1
            && !atomic_load_explicit(&__koral_str_region, memory_order_acquire)) {
            /* spin until the winner publishes (or fails) */
        }
    }
}

static inline int __koral_str_in_region(const void* p) {
    char* region = atomic_load_explicit(&__koral_str_region, memory_order_acquire);
    if (!region) return 0;
    uintptr_t end = atomic_load_explicit(&__koral_str_region_end, memory_order_relaxed);
    return (const char*)p >= region && (const char*)p < (const char*)end;
}

static void* __koral_str_slot_alloc(void) {
    if (__koral_str_freelist) {
        void* slot = __koral_str_freelist;
        __koral_str_freelist = *(void**)slot;
        return slot;
    }
    if (__koral_str_slab_next == __koral_str_slab_end) {
        uintptr_t base = atomic_fetch_add(&__koral_str_region_top, KORAL_STR_SLAB_BYTES);
        uintptr_t end = atomic_load_explicit(&__koral_str_region_end, memory_order_relaxed);
        if (base == 0 || base + KORAL_STR_SLAB_BYTES > end) {
            return NULL; /* 区耗尽/未建：回落 malloc */
        }
        __koral_str_slab_next = (char*)base;
        __koral_str_slab_end = (char*)base + KORAL_STR_SLAB_BYTES;
    }
    void* slot = __koral_str_slab_next;
    __koral_str_slab_next += KORAL_STR_SLOT;
    return slot;
}

// RC 协议的唯一 free 接缝（release_slow 与 weak_release 共用）：区内的块回
// 线程本地 freelist，其余照旧 free。
static void __koral_control_free(struct __koral_Control* control) {
    if (__koral_str_in_region(control)) {
        *(void**)control = __koral_str_freelist;
        __koral_str_freelist = control;
        return;
    }
    free(control);
}

// Defined further down with the other panic surfaces; declared here so the
// allocation paths can fail cleanly instead of dereferencing NULL.
static KORAL_NORETURN void __koral_panic_print(const char* msg, const char* loc);

// 单块 String 分配（见 koral_runtime.h 的声明注释）。计数初始化与 codegen 的
// 受管构造一致（strong=1 / weak=1，含隐式 weak）。
void* __koral_string_alloc(uintptr_t len) {
    // 长度溢出闸：`len` 走 unchecked 路径（foreign / unchecked 算术）进来时，
    // `overhead + len` 会回绕成小 need，随后 `tail[len] = 0` 越界写。先按最大
    // 开销收口再算 need——Koral 层的 `+` 自带溢出 panic，这里是 C 侧最后一道。
    // 统一块形（slice-design）：[Control | payload{len,cap} | 字节区]，字节区
    // 内联在 payload+16（与 Block[T].elements() 同一公式）。
    const uintptr_t overhead =
        sizeof(struct __koral_Control) + sizeof(struct __koral_BlockPayload) + 1;
    if (len > UINTPTR_MAX - overhead) {
        __koral_panic_print("string length overflow while allocating a string block", NULL);
    }
    // 实现上限闸（与 std/string.koral 的 `string_length_limit()` 同数 2^31-1）：
    // 插值等不经 Koral 侧构造器的分配路径在这里收口。
    if (len > (uintptr_t)2147483647) {
        __koral_panic_print("string length exceeds implementation limit", NULL);
    }
    uintptr_t need = overhead + len;
    struct __koral_Control* control = NULL;
    if (need <= KORAL_STR_SLOT) {
        if (!atomic_load_explicit(&__koral_str_region, memory_order_acquire)) {
            __koral_str_region_init();
        }
        if (atomic_load_explicit(&__koral_str_region, memory_order_acquire)) {
            control = (struct __koral_Control*)__koral_str_slot_alloc();
        }
    }
    if (control) {
        /* 区槽：零初始化计数由下面的显式赋值覆盖，字节尾不保证为零。 */
    } else {
        control = (struct __koral_Control*)malloc(need);
        if (control == NULL) {
            __koral_panic_print("out of memory while allocating a string block", NULL);
        }
    }
    control->strong_count = 1;
    control->weak_count = 1;
    struct __koral_BlockPayload* payload =
        (struct __koral_BlockPayload*)__koral_payload_of(control);
    uint8_t* tail = (uint8_t*)payload + sizeof(struct __koral_BlockPayload);
    tail[len] = 0;
    payload->len = len;
    payload->cap = len + 1;
    return payload;
}

int32_t __koral_memcmp(uint8_t* a, uint8_t* b, uintptr_t n) {
    return (int32_t)memcmp(a, b, (size_t)n);
}

// ---- 统一存储块（布局与哨兵契约见 koral_runtime.h）----

// immortal 空块：strong = weak = -1、len = cap = 0。放**可写段**（非 const）——
// 增长/放块路径对负数哨兵跳过 len 写是承重条款，可写段是双保险。
static struct __koral_EmptyBlockStorage {
    struct __koral_Control control;
    uintptr_t len;
    uintptr_t cap;
} __koral_empty_block_storage = {
    { KORAL_IMMORTAL_REFCOUNT, KORAL_IMMORTAL_REFCOUNT }, 0, 0
};

void* __koral_empty_block(void) {
    return __koral_payload_of(&__koral_empty_block_storage.control);
}

void* __koral_block_alloc(uint64_t cap, uint64_t elem_size, uint64_t elem_align) {
    // Alignment cap 8 = the Koral side's element-area formula (payload + 16)
    // assumes align_up(24, alignof(T)) == 24, true exactly for alignof <= 8.
    // Every Koral type's alignment is <= 8 (pointers/Int/Float64).
    if (elem_align == 0 || elem_align > 8 || (elem_align & (elem_align - 1)) != 0) {
        __koral_panic_print("block element alignment must be a power of two in 1..8", NULL);
    }
    const uint64_t offset = (24u + elem_align - 1u) & ~(elem_align - 1u);
    // 容量闸与 __koral_alloc_array 同口径（panic 词汇严格区分）：请求的**元素
    // 字节**超过 Int.max = caller bug，报 `capacity overflow`；上限之内而机器
    // 发不出报 `oom`。头开销不占索引上限（24B 是块的固定开销，不是请求）。
    if (elem_size != 0 && cap > (uint64_t)INT64_MAX / elem_size) {
        __koral_panic_print("capacity overflow", NULL);
    }
    const uint64_t need = offset + cap * elem_size;
    if (need > (uint64_t)SIZE_MAX) {
        __koral_panic_print("oom", NULL);
    }
    // len/cap 在 payload 头 16B（块偏移 8..24），offset ≥ 24 恒不重叠。
    struct __koral_Control* control = (struct __koral_Control*)malloc((size_t)need);
    if (control == NULL) {
        __koral_panic_print("oom", NULL);
    }
    control->strong_count = 1;
    control->weak_count = 1;
    uintptr_t* payload = (uintptr_t*)__koral_payload_of(control);
    payload[0] = 0;                  // len
    payload[1] = (uintptr_t)cap;     // cap
    return payload;
}

int32_t __koral_strong_count(uint8_t* payload) {
    return atomic_load_explicit(&__koral_control_of(payload)->strong_count,
                                memory_order_relaxed);
}

// 慢路径：强引用归零后的析构与释放。快路径在 koral_runtime.h 里内联。
// dtor 由释放调用点单态化后传进来，头里不再存析构函数。
// ---- RC 观测计数（见 koral_runtime.h 的说明；发布面剔除）----
#ifdef KORAL_RC_STATS
int __koral_rc_stats_enabled = 0;
uint64_t __koral_rc_stats_retain_total = 0;
uint64_t __koral_rc_stats_release_total = 0;

void __koral_rc_stats_enable(void) {
    __koral_rc_stats_enabled = 1;
    __koral_rc_stats_retain_total = 0;
    __koral_rc_stats_release_total = 0;
}

uint64_t __koral_rc_stats_retains(void) {
    return __koral_rc_stats_retain_total;
}

uint64_t __koral_rc_stats_releases(void) {
    return __koral_rc_stats_release_total;
}
#endif

void __koral_release_slow(struct __koral_Control* control, __koral_Dtor dtor) {
    if (dtor) {
        // 析构期间对象处于「不可复活」状态：`drop(self)` 里的 `self` 是同一个
        // payload 的句柄，方法调用按值传接收者就会 retain 一次、在方法结束时
        // release 一次。若走正常计数，retain 会把 0 抬回 1，随后的 release
        // 又会以 prev == 1 重新进入本函数——析构递归。
        // `strong_count = -2`（destroying）：retain/release 不改符号（不会复活、
        // 不会重入），但**朝 -2 记账**（retain 减、release 加），weak 的 upgrade
        // 也要求 > 0。析构体结束后计数若不再是 -2，就是有句柄净逃出了 drop 体
        // （`self` 被存进别处）——报错，而不是放它变成悬垂指针。随后恢复 0。
        // 注意 immortal 哨兵是 -1，两个哨兵不共享：weak 操作只对 -1 早退，
        // 析构期间 weak 递减必须照常进行。
        atomic_store(&control->strong_count, KORAL_DESTROYING_REFCOUNT);
        dtor(__koral_payload_of(control));
        if (atomic_load(&control->strong_count) != KORAL_DESTROYING_REFCOUNT) {
            __koral_panic_print("self escaped a drop body", NULL);
        }
        atomic_store(&control->strong_count, 0);
    }
    // Merged layout: control block and payload are in the same allocation.
    // 「payload 还活着」持有的隐式 weak 在这里释放，且**必须**在 dtor 跑完
    // 之后——析构期间块不得被 free。free 的唯一判定点是 weak_count 到 0 的
    // 那次 fetch_sub（RcBox 协议）：强路径与弱路径都走同一判定，胜者恰好
    // 一个。早先「强看 weak、weak 看 strong」的互查是两个释放者，两线程并发
    // 各释放一个引用计数时双双看到 0，double free。
    // release 减量：发布 dtor 的写。与 Rust `Arc::drop_slow` 同形——赢下弱
    // 计数递减的一方**自己**取 acquire fence 再 free：不能只靠对面
    // （__koral_weak_release）来 fence，因为赢的可能是本线程（弱计数归隐式
    // +1 时），那就没有对面来同步（2026-11-12 补齐）。
    if (atomic_fetch_sub_explicit(&control->weak_count, 1, memory_order_release) == 1) {
        atomic_thread_fence(memory_order_acquire);
        __koral_control_free(control);
    }
}

void __koral_weak_retain(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    if (atomic_load_explicit(&control->strong_count, memory_order_relaxed) == KORAL_IMMORTAL_REFCOUNT) return;
    atomic_fetch_add_explicit(&control->weak_count, 1, memory_order_relaxed);
}

void __koral_weak_release(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    if (atomic_load_explicit(&control->strong_count, memory_order_relaxed) == KORAL_IMMORTAL_REFCOUNT) return;
    // 唯一的 free 判定点：weak 计数（含隐式 +1）递减到 0 的这一方释放整块。
    // 不看 strong_count —— 互查会给出两个释放者（见 __koral_release_slow）。
    if (atomic_fetch_sub_explicit(&control->weak_count, 1, memory_order_release) == 1) {
        // 与析构线程的隐式 weak 释放（release 减量）同步：free 之前必须看得见
        // dtor 对 payload 的全部写。RMW 链构成 release sequence，这一道
        // acquire fence 把析构线程的写并入本线程。
        atomic_thread_fence(memory_order_acquire);
        __koral_control_free(control);
    }
}

void __koral_weakref_drop(void* raw_weak_ref) {
    if (!raw_weak_ref) return;
    struct __koral_WeakRef* weak_ref = (struct __koral_WeakRef*)raw_weak_ref;
    __koral_weak_release(weak_ref->control);
}

// 类型无关的 trait object 销毁：把 vtable 起始处转成 `__koral_VTableHeader`，
// 从那里取具体类型的 drop glue。这是头里去掉 dtor 之后，类型擦除场景唯一的析构入口。
void __koral_traitref_drop(void* raw_trait_ref) {
    if (!raw_trait_ref) return;
    struct __koral_TraitRef* ref = (struct __koral_TraitRef*)raw_trait_ref;
    if (!ref->ptr) return;
    __koral_Dtor destroy = NULL;
    if (ref->vtable) {
        destroy = ((const struct __koral_VTableHeader*)ref->vtable)->destroy;
    }
    __koral_release_value(ref->ptr, destroy);
}

struct __koral_WeakRef __koral_downgrade_ref(struct __koral_Ref r) {
    struct __koral_WeakRef w;
    w.control = r.ptr ? __koral_control_of(r.ptr) : NULL;
    if (w.control) {
        __koral_weak_retain(w.control);
    }
    return w;
}

struct __koral_Ref __koral_upgrade_ref(struct __koral_WeakRef w, int* success) {
    struct __koral_Ref r;
    r.ptr = NULL;
    *success = 0;

    if (!w.control) return r;

    struct __koral_Control* control = (struct __koral_Control*)w.control;
    int old_count = atomic_load_explicit(&control->strong_count, memory_order_relaxed);
    // immortal（-1）不是活计数：upgrade 一律失败（见
    // tests/runtime-cases/refcount_release_race.c 钉住的契约）。
    while (old_count > 0) {
        // acquire：成功升级要与「把计数减到 old_count 的那次 release」同步，
        // 保证 payload 的写对本线程可见。失败侧 relaxed 足够。
        if (atomic_compare_exchange_weak_explicit(
                &control->strong_count, &old_count, old_count + 1,
                memory_order_acquire, memory_order_relaxed)) {
            r.ptr = __koral_payload_of(control);
            *success = 1;
            return r;
        }
    }

    return r;
}

void __koral_closure_retain(struct __koral_Closure closure) {
    if (!closure.env) return;
    _Atomic intptr_t* refcount = (_Atomic intptr_t*)closure.env;
    atomic_fetch_add_explicit(refcount, 1, memory_order_relaxed);
}

void __koral_closure_release(struct __koral_Closure closure) {
    if (!closure.env) return;
    _Atomic intptr_t* refcount = (_Atomic intptr_t*)closure.env;
    intptr_t prev = atomic_fetch_sub_explicit(refcount, 1, memory_order_release);
    if (prev == 1) {
        // 与 control 层同协议：归零方补 acquire fence，再走析构/释放。
        atomic_thread_fence(memory_order_acquire);
        if (closure.drop) {
            closure.drop(closure.env);
        } else {
            free(closure.env);
        }
    }
}

void __koral_closure_drop(void* raw_closure) {
    if (!raw_closure) return;
    struct __koral_Closure* closure = (struct __koral_Closure*)raw_closure;
    __koral_closure_release(*closure);
}

// ── 非原子 RC 族（concurrency-design.md §RC 分流）────────────────────────────
//
// 与上面的原子族逐入口一一对应，计数改普通整数操作（经 `int*` 访问同一个
// `_Atomic int` 存储）。协议、哨兵、free 判定点完全一致；区别只在内存序：
// 单线程（或经 `unsafe sendable` 承诺自管同步的跨界）语义不变。一个块只由
// 一族碰——族由静态类型在 codegen 调用点决定，绝不混用。

// 慢路径：强引用归零后的析构与释放。与 __koral_release_slow 同协议
// （析构窗口 -2、隐式 weak 释放在 dtor 之后、free 只看 weak 的零穿越）。
void __koral_release_slow_nonatomic(struct __koral_Control* control, __koral_Dtor dtor) {
    if (dtor) {
        int* strong = (int*)&control->strong_count;
        *strong = KORAL_DESTROYING_REFCOUNT;
        dtor(__koral_payload_of(control));
        if (*strong != KORAL_DESTROYING_REFCOUNT) {
            __koral_panic_print("self escaped a drop body", NULL);
        }
        *strong = 0;
    }
    int* weak = (int*)&control->weak_count;
    int prev_weak = *weak;
    *weak = prev_weak - 1;
    if (prev_weak == 1) {
        free(control);
    }
}

void __koral_weak_retain_nonatomic(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int* strong = (int*)&control->strong_count;
    if (*strong == KORAL_IMMORTAL_REFCOUNT) return;
    int* weak = (int*)&control->weak_count;
    *weak += 1;
}

void __koral_weak_release_nonatomic(void* raw_control) {
    if (!raw_control) return;
    struct __koral_Control* control = (struct __koral_Control*)raw_control;
    int* strong = (int*)&control->strong_count;
    if (*strong == KORAL_IMMORTAL_REFCOUNT) return;
    // 唯一的 free 判定点：weak 计数递减到 0 的这一方释放整块（同原子族）。
    int* weak = (int*)&control->weak_count;
    int prev_weak = *weak;
    *weak = prev_weak - 1;
    if (prev_weak == 1) {
        free(control);
    }
}

void __koral_weakref_drop_nonatomic(void* raw_weak_ref) {
    if (!raw_weak_ref) return;
    struct __koral_WeakRef* weak_ref = (struct __koral_WeakRef*)raw_weak_ref;
    __koral_weak_release_nonatomic(weak_ref->control);
}

// 类型无关的 trait object 销毁（非原子族）：vtable 头里取具体类型的 drop glue。
void __koral_traitref_drop_nonatomic(void* raw_trait_ref) {
    if (!raw_trait_ref) return;
    struct __koral_TraitRef* ref = (struct __koral_TraitRef*)raw_trait_ref;
    if (!ref->ptr) return;
    __koral_Dtor destroy = NULL;
    if (ref->vtable) {
        destroy = ((const struct __koral_VTableHeader*)ref->vtable)->destroy;
    }
    __koral_release_value_nonatomic(ref->ptr, destroy);
}

struct __koral_WeakRef __koral_downgrade_ref_nonatomic(struct __koral_Ref r) {
    struct __koral_WeakRef w;
    w.control = r.ptr ? __koral_control_of(r.ptr) : NULL;
    if (w.control) {
        __koral_weak_retain_nonatomic(w.control);
    }
    return w;
}

struct __koral_Ref __koral_upgrade_ref_nonatomic(struct __koral_WeakRef w, int* success) {
    struct __koral_Ref r;
    r.ptr = NULL;
    *success = 0;

    if (!w.control) return r;

    struct __koral_Control* control = (struct __koral_Control*)w.control;
    int* strong = (int*)&control->strong_count;
    // immortal（-1）不是活计数：upgrade 一律失败（与原子族同契约）。
    // 非原子升级就是普通「查 > 0 再 +1」——单线程内与 CAS 循环语义相同。
    if (*strong > 0) {
        *strong += 1;
        r.ptr = __koral_payload_of(control);
        *success = 1;
    }
    return r;
}

void __koral_closure_retain_nonatomic(struct __koral_Closure closure) {
    if (!closure.env) return;
    intptr_t* refcount = (intptr_t*)closure.env;
    *refcount += 1;
}

void __koral_closure_release_nonatomic(struct __koral_Closure closure) {
    if (!closure.env) return;
    intptr_t* refcount = (intptr_t*)closure.env;
    intptr_t prev = *refcount;
    *refcount = prev - 1;
    if (prev == 1) {
        // 单线程归零方自己跑析构/释放，无需 fence（同协议、同 free 判定点）。
        if (closure.drop) {
            closure.drop(closure.env);
        } else {
            free(closure.env);
        }
    }
}

void __koral_closure_drop_nonatomic(void* raw_closure) {
    if (!raw_closure) return;
    struct __koral_Closure* closure = (struct __koral_Closure*)raw_closure;
    __koral_closure_release_nonatomic(*closure);
}

CFile* __koral_stdin(void) {
    return (CFile*)stdin;
}

CFile* __koral_stdout(void) {
    return (CFile*)stdout;
}

CFile* __koral_stderr(void) {
    return (CFile*)stderr;
}

KORAL_NORETURN void __koral_abort_quiet(void);

// The checked allocator every allocation goes through: `alloc_memory`'s
// emission and every managed reference object (control block + payload) alike.
// Two failure surfaces, kept distinct the way Rust splits them: capacity
// arithmetic that overflows -- or asks past Int.max (2^63-1) bytes, the
// indexing cap -- is a caller bug and panics `capacity overflow`; a size
// inside the cap that the machine cannot serve panics `oom`. Either way the
// process ends cleanly instead of handing back NULL -- a null or wrapped
// buffer is memory corruption the moment anything writes through it.
void* __koral_alloc_array(uint64_t count, uint64_t elem_size) {
    if (elem_size != 0 && count > (uint64_t)-1 / elem_size) {
        __koral_panic_print("capacity overflow", NULL);
    }
    uint64_t bytes = count * elem_size;
    if (bytes > (uint64_t)INT64_MAX) {
        __koral_panic_print("capacity overflow", NULL);
    }
    if (bytes > (uint64_t)SIZE_MAX) {
        // Inside the cap but past the addressable byte count (32-bit
        // `size_t`): no allocation this large can ever be served.
        __koral_panic_print("oom", NULL);
    }
    if (bytes == 0) {
        bytes = 1; // malloc(0) may legally return NULL
    }
    void* p = malloc((size_t)bytes);
    if (p == NULL) {
        __koral_panic_print("oom", NULL);
    }
    return p;
}

// The stdio writer every `print`-family write goes through: one locked
// write, then the Go-style broken-pipe rule. stdout/stderr keep the shell
// convention -- a write over a closed pipe ends the process by SIGPIPE
// (re-raised with the default disposition, since init ignores it) -- while
// everything else just gets an EPIPE error.
void __koral_stdio_write(CFile* file, const uint8_t* data, uint64_t len) {
#if defined(_WIN32) || defined(_WIN64)
    fwrite(data, 1, (size_t)len, (FILE*)file);
    fflush((FILE*)file);
#else
    size_t n = fwrite(data, 1, (size_t)len, (FILE*)file);
    // Small writes land in the stdio buffer and the real write happens in
    // fflush -- its failure must feed the broken-pipe rule too, or a tiny
    // line into a closed pipe silently "succeeds" and the process lives on.
    int flushed = fflush((FILE*)file);
    if ((n < (size_t)len || flushed != 0) && errno == EPIPE) {
        signal(SIGPIPE, SIG_DFL);
        raise(SIGPIPE);
    }
#endif
}

// abort() on Windows triggers the WER/JIT-debugger fault dialog and can hang
// or take seconds to die -- a panic must die immediately. _set_abort_behavior
// turns off both the CRT "abnormal program termination" message and the fault
// report dialog first, so abort() is just the process death. POSIX abort() is
// already immediate; the helper keeps every panic/overflow death site on one
// spelling. EXPORTED: std's `panic()` calls it too (the bare CRT `abort()`
// would put every Koral panic back in the WER dialog's 6-9s path).
KORAL_NORETURN void __koral_abort_quiet(void) {
#if defined(_WIN32) || defined(_WIN64)
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    abort();
}

// Every panic is terminal (this helper ends in abort): marked noreturn so
// the C backend stops treating a failed check as a memory clobber on the
// success path -- a call in the loop otherwise forces per-iteration reloads.
static KORAL_NORETURN void __koral_panic_print(const char* msg, const char* loc) {
    if (loc != NULL && loc[0] != '\0') {
        fprintf(stderr, "Panic: %s at %s\n", msg, loc);
    } else {
        fprintf(stderr, "Panic: %s\n", msg);
    }
    __koral_abort_quiet();
}

void __koral_panic_numeric_conversion_overflow(const char* loc) {
    __koral_panic_print("numeric conversion overflow", loc);
}

void __koral_panic_division_by_zero(const char* loc) {
    __koral_panic_print("division by zero", loc);
}

void __koral_panic_remainder_by_zero(const char* loc) {
    __koral_panic_print("remainder by zero", loc);
}

uint64_t __koral_wrapping_bits_from_f64(double v, unsigned width_bits, const char* loc) {
    if (!isfinite(v)) {
        __koral_panic_numeric_conversion_overflow(loc);
    }
    // fmod is exact in IEEE 754: the remainder of the value modulo 2^N is the
    // two's-complement low bits of the truncated integer. The C cast below
    // truncates the remaining fraction toward zero.
    double modulus = (width_bits >= 64)
        ? 18446744073709551616.0
        : (double)((uint64_t)1 << width_bits);
    double r = fmod(v, modulus);
    if (r < 0.0) {
        return 0ull - (uint64_t)(-r);
    }
    return (uint64_t)r;
}

void __koral_panic_overflow_add(const char* loc) {
    __koral_panic_print("integer overflow in addition", loc);
}

void __koral_panic_overflow_sub(const char* loc) {
    __koral_panic_print("integer overflow in subtraction", loc);
}

void __koral_panic_overflow_mul(const char* loc) {
    __koral_panic_print("integer overflow in multiplication", loc);
}

void __koral_panic_overflow_div(const char* loc) {
    __koral_panic_print("integer overflow in division", loc);
}

void __koral_panic_overflow_mod(const char* loc) {
    __koral_panic_print("integer overflow in modulo", loc);
}

void __koral_panic_overflow_neg(const char* loc) {
    __koral_panic_print("integer overflow in negation", loc);
}

void __koral_panic_overflow_shift(const char* loc) {
    __koral_panic_print("integer overflow in shift", loc);
}

uint8_t* __koral_format_float64(double value, uint8_t type_char, intptr_t precision, int alt_form) {
    // Grown on demand: a fixed-notation rendering of 1e308 needs ~320 integer
    // digits, and the caller may request any precision. snprintf is correctly
    // rounded for %f/%e/%g, which is the conversion contract this helper
    // exists to provide. The buffer is thread-local scratch; the Koral side
    // copies the result out immediately.
    static _Thread_local char* out_buf = NULL;
    static _Thread_local size_t out_cap = 0;
    static _Thread_local char fmt_buf[32];

    if (precision < 0) precision = 0;

    char tc = (char)type_char;
    if (tc != 'f' && tc != 'F' && tc != 'e' && tc != 'E' && tc != 'g' && tc != 'G') {
        tc = 'g';
    }

    if (alt_form) {
        snprintf(fmt_buf, sizeof(fmt_buf), "%%#.%d%c", (int)precision, tc);
    } else {
        snprintf(fmt_buf, sizeof(fmt_buf), "%%.%d%c", (int)precision, tc);
    }

    size_t need = (size_t)precision + 400;
    if (need + 1 > out_cap) {
        char* grown = (char*)realloc(out_buf, need + 1);
        if (!grown) {
            // Out of memory: keep the old buffer and let snprintf truncate
            // rather than crash the formatter.
            if (!out_buf) return (uint8_t*)"";
        } else {
            out_buf = grown;
            out_cap = need + 1;
        }
    }
    snprintf(out_buf, out_cap, fmt_buf, value);
    return (uint8_t*)out_buf;
}

// Correctly-rounded decimal -> double. The Koral side has already validated
// the syntax; strtod supplies the rounding (Clinger's algorithm in libc) that
// hand-rolled digit accumulation gets wrong. Strings are NUL-terminated.
double __koral_parse_float64(uint8_t* bytes, uintptr_t len) {
    // Length-based: the caller's buffer is a `String` window and promises no
    // trailing NUL (the window may end mid-block), so copy into NUL-terminated
    // scratch before strtod -- which would otherwise read past the window.
    // Stack scratch for the common short literal, heap beyond that.
    char stack_buf[128];
    char* buf = stack_buf;
    if (len + 1 > sizeof(stack_buf)) {
        buf = (char*)malloc(len + 1);
        if (buf == NULL) {
            __koral_panic_print("out of memory while parsing a float", NULL);
        }
    }
    memcpy(buf, bytes, (size_t)len);
    buf[len] = 0;
    double result = strtod(buf, NULL);
    if (buf != stack_buf) {
        free(buf);
    }
    return result;
}

// Define Koral-side timespec layout (must match generated struct in C output)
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

static void __koral_clear_error_snapshots(void) {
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

static void __koral_win_record_error(DWORD code) {
    __koral_prepare_error_snapshot();
    if (code == 0) return;
    s_win32_last_error = code;
    __koral_win_render_error(
        code, s_win32_last_error_detail,
        sizeof(s_win32_last_error_detail));
}

// Socket calls cannot use the Win32 last-error slot: WSAGetLastError owns a
// separate namespace. Keep its value in TLS so reactor cleanup and socket
// close calls cannot make a Winsock code look like a CRT errno.
static void __koral_winsock_record_error(DWORD code) {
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
static wchar_t* __koral_utf8_to_wide(const char* s) {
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

static char* __koral_wide_to_utf8(const wchar_t* w) {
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

static void __koral_record_error_text(const char* msg) {
    __koral_prepare_error_snapshot();
    size_t i = 0;
    for (; msg && msg[i] && i + 1 < sizeof(s_custom_error_text); i++) {
        s_custom_error_text[i] = msg[i];
    }
    s_custom_error_text[i] = '\0';
}

static void __koral_errno_record_error(int code) {
    __koral_prepare_error_snapshot();
    s_errno_last_error = (int32_t)code;
    const char* text = strerror(code);
    size_t i = 0;
    for (; text[i] && i + 1 < sizeof(s_errno_last_error_text); i++) {
        s_errno_last_error_text[i] = text[i];
    }
    s_errno_last_error_text[i] = '\0';
}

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

static void __koral_system_error_record_resolver(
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

static wchar_t* koral_win_wcsdup(const wchar_t* s) {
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
    if (root_len == 0) return koral_win_wcsdup(abs);

    wchar_t* root = (wchar_t*)malloc((root_len + 1) * sizeof(wchar_t));
    if (!root) return koral_win_wcsdup(abs);
    memcpy(root, abs, root_len * sizeof(wchar_t));
    root[root_len] = L'\0';

    // The stack owns every component it holds; `..` frees the top.
    size_t cap = wcslen(abs) + 2;
    wchar_t** stack = (wchar_t**)malloc(cap * sizeof(wchar_t*));
    if (!stack) { free(root); return koral_win_wcsdup(abs); }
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
                        abs_target = koral_win_wcsdup(target);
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
                    root = koral_win_wcsdup(L"");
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
    return out ? out : koral_win_wcsdup(abs);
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

// __koral_environ 的每线程快照（指针表 + blob）：count 从**同一张表**走——
// 两次 GetEnvironmentStrings 快照在并发 set_env 下会尺寸漂移，按另一份快照
// 的 count 遍历这张表就是越界读（2026-12-04 修）。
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
    // 数的是 __koral_environ() 交出的那张表（同一快照、按 NULL 终止符走）。
    // 不再另取一份快照：并发 set_env 下两份快照尺寸不一致，调用方按这份
    // count 遍历那张表会越界读（2026-12-04 修）。没交过表 = 0。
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

static int64_t __koral_io_pipe_read_timed(
    int32_t fd, uint8_t* buf, uint64_t count, int64_t timeout_ms);
static int64_t __koral_io_pipe_read(int32_t fd, uint8_t* buf, uint64_t count);
static int64_t __koral_io_pipe_write(int32_t fd, const uint8_t* buf,
                                     uint64_t count);
static int32_t __koral_io_pipe_close(int32_t fd);
static int32_t __koral_process_wait(uint32_t pid, int64_t timeout_ms);
static int32_t __koral_process_release_poll_source(uint32_t pid);
static uint64_t __koral_now_ms(void);
#if defined(_WIN32) || defined(_WIN64)
static int32_t __koral_win_wait_handle(HANDLE handle, int64_t timeout_ms);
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
            wpathext = koral_win_wcsdup(L".COM;.EXE;.BAT;.CMD");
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
        wpathext = koral_win_wcsdup(L".COM;.EXE;.BAT;.CMD");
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

static HANDLE koral_process_handle_duplicate(DWORD pid) {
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

// CommandLineToArgvW 规则的单参引用：N 个反斜杠 + 引号 → 2N+1 反斜杠 + 引号
// （结尾则 2N）。返回写入后的偏移。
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

// 全参逐个引用成一条命令行（每参都带引号），返回写入后的偏移。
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
            wchar_t* wentry = koral_wtf8_to_wide((const char*)envp[i]);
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
            wchar_t* wentry = koral_wtf8_to_wide((const char*)envp[i]);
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

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;

    // stdin
    if (stdin_mode == 1) si.hStdInput = stdin_read;
    else if (stdin_mode == 2) si.hStdInput = INVALID_HANDLE_VALUE;
    else if (stdin_mode == 3) si.hStdInput = stdin_file;
    else si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

    // stdout
    if (stdout_mode == 1) si.hStdOutput = stdout_write;
    else if (stdout_mode == 2) si.hStdOutput = INVALID_HANDLE_VALUE;
    else if (stdout_mode == 3) si.hStdOutput = stdout_file;
    else si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);

    // stderr
    if (stderr_mode == 1) si.hStdError = stderr_write;
    else if (stderr_mode == 2) si.hStdError = INVALID_HANDLE_VALUE;
    else if (stderr_mode == 3) si.hStdError = stderr_file;
    else if (stderr_mode == 4) si.hStdError = si.hStdOutput;
    else si.hStdError = GetStdHandle(STD_ERROR_HANDLE);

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
    // 解析后的 UTF-8 路径留一份（.bat/.cmd 的 /c 体首参用它——cmd 自己的
    // CWD 搜索序不参与，同 #18 的搜索序契约）。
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
            win_spawn_code =
                (s_errno_last_error == ENOENT) ? -2
              : (s_errno_last_error == EACCES || s_errno_last_error == EPERM) ? -3
              : -1;
        } else if (domain == KORAL_SYSTEM_ERROR_DOMAIN_WIN32) {
            win_spawn_code =
                (s_win32_last_error == ERROR_FILE_NOT_FOUND
                 || s_win32_last_error == ERROR_PATH_NOT_FOUND) ? -2
              : (s_win32_last_error == ERROR_ACCESS_DENIED) ? -3
              : -1;
        }
        if (domain == KORAL_SYSTEM_ERROR_DOMAIN_WIN32
                && win_spawn_code == -1
                && (s_win32_last_error == ERROR_FILE_NOT_FOUND
                    || s_win32_last_error == ERROR_PATH_NOT_FOUND)) {
            win_spawn_code = -2;
        }
        free(wcmdline);
        free(wprogram);
        free(wwork_dir);
        if (env_block) free(env_block);
        goto fail;
    }
    // .bat/.cmd 只能经 cmd.exe 执行（CreateProcess 不跑批处理；无参的歪打
    // 正着、带参必坏）。包裹形 `"<System32>\cmd.exe" /c ""<resolved>" <args>""`
    // ——/c 的首尾引号对会被 cmd 剥掉、留下逐参引用的原命令行；首参用解析
    // 后路径（防 CWD 影子）。契约（BatBadBut 同款）：批处理参数禁含 cmd
    // 元字符 & | < > ^ % ! " 与控制字符——批文件会二次解析参数，完整转义
    // 不存在；复杂参数请显式调 cmd.exe 自行拼装。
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
    BOOL ok = CreateProcessW(
        wapp, wcmdline, NULL, NULL, TRUE,
        env_block ? CREATE_UNICODE_ENVIRONMENT : 0,
        env_block, wwork_dir, &si, &pi
    );
    // Read the thread's last-error slot before the frees below can spend it.
    DWORD spawn_err = ok ? 0 : GetLastError();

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
                // ToStdout: 与 stdout 同管道合流。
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
            // ToStdout: 与 stdout 同管道合流。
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
    // Spawn error classification (Command.spawn 的 SpawnError 三分类）：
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

// timeout_ms < 0 = 无限等待到 EOF；>= 0 = 宽限期限（到点带着已读数据返回，
// *out_timed_out = 1）——Command.set_timeout 的「读管道给宽限期，到点关闭
// 读端」。out_timed_out 可为 NULL。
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

typedef struct __koral_Group __koral_Group;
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

// A blocking mutex+condvar pair (issue 5): each structure owns its own --
// group queue + kick, the timer heap, and a bound carrier's park wait. The
// Windows face is SRWLOCK + CONDITION_VARIABLE so the two process-global
// pairs can be statically initialized (a CRITICAL_SECTION cannot).
typedef struct {
#if defined(_WIN32) || defined(_WIN64)
    SRWLOCK srw;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
#endif
} KoralWaitPair;
#if defined(_WIN32) || defined(_WIN64)
#define KORAL_WP_STATIC_INIT { SRWLOCK_INIT, CONDITION_VARIABLE_INIT }
#else
#define KORAL_WP_STATIC_INIT \
    { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER }
#endif
static void __koral_wp_init(KoralWaitPair* p);
static void __koral_wp_lock(KoralWaitPair* p);
static void __koral_wp_unlock(KoralWaitPair* p);
static void __koral_wp_wait(KoralWaitPair* p);
static void __koral_wp_timedwait(KoralWaitPair* p, uint64_t budget_ms);
static void __koral_wp_signal(KoralWaitPair* p);
// Group run-queue lock + kick (one pair per group).
static void __koral_group_lock(__koral_Group* g);
static void __koral_group_unlock(__koral_Group* g);
enum { KORAL_VT_WORKER = 0, KORAL_VT_POOLED = 1, KORAL_VT_BOUND = 2 };

#define KORAL_STACK_SLAB_SLOTS 4

typedef struct KoralStackBucket KoralStackBucket;
typedef struct KoralStackSlab KoralStackSlab;

typedef struct KoralStackSlot {
    struct KoralStackSlot* free_next;
    KoralStackBucket* bucket;
    KoralStackSlab* slab;
    uint8_t* base;
    uint64_t size;
    uint32_t initialized;
    void* stack_limit;
} KoralStackSlot;

typedef struct KoralStackSlab {
    KoralStackSlab* next;
    void* base;
    uint64_t map_size;
    KoralStackSlot* slots;
} KoralStackSlab;

typedef struct KoralStackBucket {
    KoralStackBucket* next;
    __koral_Group* group;
    uint64_t slot_size;
    KoralStackSlot* free_head;
    KoralStackSlab* slabs;
} KoralStackBucket;

typedef struct __koral_Group {
    __koral_VtCtx* rq_head;
    __koral_VtCtx* rq_tail;
    uint32_t rq_count;
    // ---- IO wakeup priority slot (issue 9, 2026-12-05) ------------------
    // Ready IO parkers land here and are dispatched before the main queue,
    // so an accept/recv wakeup never waits behind a long CPU queue. The loop
    // caps consecutive priority dispatches (KORAL_IO_RUN_BUDGET) and takes a
    // normal body in between, so a busy IO stream cannot starve CPU work.
    __koral_VtCtx* ioq_head;
    __koral_VtCtx* ioq_tail;
    uint32_t ioq_count;
    uint32_t io_run_streak;  // consecutive priority dispatches (the budget)
    // Default-size concurrent stacks: slabs are reserved per group and their
    // individual slots are committed/protected only at first use.
    KoralStackBucket* stack_buckets;
    int32_t live;        // bodies: running + parked
    KoralWaitPair sync;  // THIS group's queue lock + kick condition (issue 5)
    void* poller;        // KoralGroupPoller, created on this group's first IO wait
    uint32_t poller_failed;
    // ---- observability (2026-12-05, issue 15): dump + stall watchdog ----
    uint64_t id;                  // group entity id
    __koral_VtCtx* bodies_head;   // every live body (group_next link)
    __koral_VtCtx* current;       // body the loop is inside (swap_to)
    uint64_t last_dispatch_ms;    // set at each run-queue pop
    uint32_t stall_reported;      // one report per stall episode
    struct __koral_Group* reg_next;
} __koral_Group;

// g_group is defined with the context allocator above.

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
static void __koral_group_poller_kick(__koral_Group* g);
static void __koral_group_poller_wait(__koral_Group* g);
static void __koral_group_poller_poll(__koral_Group* g);
static void __koral_group_poller_destroy(__koral_Group* g);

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
        // glibc 无条件解引用两个出参，NULL 会段错误：要 size 也必须给 base 一个实参。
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
// Short object lock (concurrency-design.md §对象锁语义)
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
// Scalar slot atomics (concurrency-design.md §对象锁语义)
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

static uint64_t __koral_now_ms(void) {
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
static void __koral_wp_init(KoralWaitPair* p) {
    InitializeSRWLock(&p->srw);
    InitializeConditionVariable(&p->cv);
}
static void __koral_wp_lock(KoralWaitPair* p) {
    AcquireSRWLockExclusive(&p->srw);
}
static void __koral_wp_unlock(KoralWaitPair* p) {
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
static void __koral_wp_init(KoralWaitPair* p) {
    (void)pthread_mutex_init(&p->mu, NULL);
    (void)pthread_cond_init(&p->cv, NULL);
}
static void __koral_wp_lock(KoralWaitPair* p) { pthread_mutex_lock(&p->mu); }
static void __koral_wp_unlock(KoralWaitPair* p) { pthread_mutex_unlock(&p->mu); }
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

typedef struct __koral_Waiter {
    struct __koral_Waiter* next;
    struct __koral_Waiter* context_next;
    __koral_VtCtx* vt;
    uint32_t outcome;   // 0 = waiting, 1 = signaled, 2 = timeout (CAS-claimed)
    // Refcounting: the OWNER holds one ref (dropped after resume); each queue
    // push adds one (dropped by whoever pops it -- stale claimed nodes are
    // removed lazily by later pops); each timer-heap entry adds one (dropped
    // when the entry fires or is claimed). A timed-out node may sit in its
    // queue dead until a later pop reaps it; every touch (claim, vt read)
    // happens BEFORE the toucher's ref is dropped.
    uint32_t refs;
    uint64_t enqueued_ms;  // enqueue time: the mutex's starvation clock
} __koral_Waiter;

typedef struct {
    uint64_t deadline_ms;
    __koral_Waiter* w;
} KoralTimerEntry;

static KoralTimerEntry* g_timer_heap;
static uint32_t g_timer_count;
static uint32_t g_timer_cap;

static __koral_Waiter* __koral_waiter_new(__koral_VtCtx* vt, int timed) {
    (void)timed;  // refs are path-accounted now (owner + queue + heap)
    __koral_Waiter* w = (__koral_Waiter*)malloc(sizeof(__koral_Waiter));
    if (w == NULL) {
        __koral_panic_print("oom", NULL);
    }
    w->next = NULL;
    w->context_next = NULL;
    w->vt = vt;
    w->outcome = 0;
    w->refs = 1;  // owner; queue and timer heap add their own
    w->enqueued_ms = __koral_now_ms();
    return w;
}

// Refcount is atomic: the owner, the object queue and the timer heap may
// drop their refs under different locks (2026-12-05 lock split).
static void __koral_waiter_unref(__koral_Waiter* w) {
    if (__atomic_fetch_sub(&w->refs, 1, __ATOMIC_ACQ_REL) == 1) {
        free(w);
    }
}

static void __koral_timer_push_locked(__koral_Waiter* w, uint64_t deadline_ms) {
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
static int32_t __koral_waiter_claim_locked(__koral_Waiter* w, uint32_t outcome) {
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

// Wait until the waiter's outcome is claimed. The claim itself is a pure
// CAS (issue 5); the park word's NOTIFIED bit closes the check-then-sleep
// gap, so no lock spans the decision.
static void __koral_waiter_wait_claimed(__koral_Waiter* w) {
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
            int32_t claimed = __koral_waiter_claim_locked(due, 2);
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

static int32_t __koral_condvar_wait_inner(void* raw, void* mutex, int64_t budget_ms) {
    // budget_ms < 0 = untimed. Returns 1 = woken (possibly spurious), 0 = timed
    // out. budget_ms == 0 never blocks and never releases the lock (contract).
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    if (budget_ms == 0) {
        return 0;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    int timed = (budget_ms > 0);
    __koral_Waiter* w = __koral_waiter_new(self, timed);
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
    __koral_waiter_unref(w);  // owner ref (atomic)
    __koral_mutex_lock(mutex);
    return (outcome == 1) ? 1 : 0;
}

void __koral_condvar_wait(void* raw, void* mutex) {
    (void)__koral_condvar_wait_inner(raw, mutex, -1);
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
    return __koral_condvar_wait_inner(raw, mutex, budget_ms);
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
static int32_t __koral_condvar_wait_shared_inner(void* raw, void* shared_mutex,
                                                 int64_t budget_ms) {
    KoralCondvarImpl* cv = (KoralCondvarImpl*)raw;
    if (budget_ms == 0) {
        return 0;
    }
    __koral_VtCtx* self = __koral_vt_ensure_bound();
    int timed = (budget_ms > 0);
    __koral_Waiter* w = __koral_waiter_new(self, timed);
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
    __koral_waiter_unref(w);  // owner ref (atomic)
    __koral_shared_mutex_write_lock(shared_mutex);
    return (outcome == 1) ? 1 : 0;
}

void __koral_condvar_wait_shared_mutex(void* raw, void* shared_mutex) {
    (void)__koral_condvar_wait_shared_inner(raw, shared_mutex, -1);
}

// The shared-lock variant of __koral_condvar_wait_timeout (same contract).
int32_t __koral_condvar_wait_shared_mutex_timeout(void* raw, void* shared_mutex,
                                                  int64_t budget_ms) {
    if (budget_ms <= 0) {
        return 0;
    }
    return __koral_condvar_wait_shared_inner(raw, shared_mutex, budget_ms);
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

int64_t __koral_raw_socket_create(int32_t domain, int32_t type, int32_t protocol) {
    koral_ensure_wsa();
    SOCKET s = socket(domain, type, protocol);
    if (s == INVALID_SOCKET) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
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
    koral_ensure_wsa();
    SOCKET s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) {
        __koral_winsock_record_error(WSAGetLastError());
        return -1;
    }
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
    uint32_t queued;
} KoralIoWaitNode;

typedef struct {
    KoralIoWaitNode* head;
    KoralIoWaitNode* tail;
} KoralIoWaitQueue;

struct KoralPollRegistration {
    uint32_t completion_kind;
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
    volatile LONG pending_events;
    volatile LONG posted;
    volatile LONG retired;
    volatile LONG lifetime_refs;
    volatile LONG wait_finished;
    uint32_t destroy_ref;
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
    KoralPollRegistration* active_registration;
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
        if (reg->group == group) {
            return reg;
        }
    }
    KoralPollRegistration* reg =
        (KoralPollRegistration*)calloc(1, sizeof(*reg));
    if (reg == NULL) {
        __koral_panic_print("oom", NULL);
    }
    reg->source = source;
    reg->group = group;
    reg->completion_kind = 1;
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
    __koral_wp_lock(&g_iotab_sync);
#if defined(_WIN32) || defined(_WIN64)
    if (source->active_registration == reg) {
        source->active_registration = NULL;
    }
#endif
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
    __koral_Waiter* waiter = __koral_waiter_new(self, timeout_ms >= 0);
    int32_t backend_failed = 0;
    for (uint32_t i = 0; i < count; i++) {
        prep[i].source = sources[i];
        prep[i].interest = interests[i];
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
    }

    if (backend_failed == 0 && timeout_ms >= 0) {
        __koral_wp_lock(&g_timer_sync);
        __koral_timer_push_locked(
            waiter, __koral_now_ms() + (uint64_t)timeout_ms);
        __koral_wp_unlock(&g_timer_sync);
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

static int64_t __koral_io_pipe_read_timed(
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

static int64_t __koral_io_pipe_read(int32_t fd, uint8_t* buf,
                                    uint64_t count) {
    return __koral_io_pipe_read_timed(fd, buf, count, -1);
}

static int64_t __koral_io_pipe_write(int32_t fd, const uint8_t* buf,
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

static int32_t __koral_io_pipe_close(int32_t fd) {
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
        HANDLE handle = koral_process_handle_duplicate((DWORD)pid);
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
    HANDLE handle = koral_process_handle_duplicate((DWORD)pid);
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

static int32_t __koral_process_wait(uint32_t pid, int64_t timeout_ms) {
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

static int32_t __koral_process_release_poll_source(uint32_t pid) {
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
    if (events != 0) {
        InterlockedOr((volatile LONG*)&reg->pending_events, (LONG)events);
        if (InterlockedExchange(&reg->posted, 1) == 0) {
            __koral_win_registration_ref(reg);
            KoralGroupPoller* poller =
                (KoralGroupPoller*)__atomic_load_n(
                    &reg->group->poller, __ATOMIC_ACQUIRE);
            if (poller == NULL ||
                !PostQueuedCompletionStatus(poller->completion_port, 0,
                                            (ULONG_PTR)reg, NULL)) {
                InterlockedExchange(&reg->posted, 0);
                __koral_win_registration_unref(reg);
            }
        }
    }
    if (reg->source->kind == KORAL_IO_SOURCE_PROCESS) {
        InterlockedExchange(&reg->wait_finished, 1);
    }
}

static void __koral_win_socket_registration_detach_locked(
    KoralPollRegistration* reg) {
    if (reg->wait_handle != NULL) {
        int32_t wait_finished =
            reg->source->kind == KORAL_IO_SOURCE_PROCESS &&
            InterlockedCompareExchange(
                &reg->wait_finished, 0, 0) != 0;
        if (!wait_finished) {
            (void)UnregisterWaitEx(reg->wait_handle, INVALID_HANDLE_VALUE);
        }
        reg->wait_handle = NULL;
    }
    if (reg->socket_event != NULL) {
        (void)WSAEventSelect((SOCKET)reg->source->fd,
                             reg->socket_event, 0);
        WSACloseEvent(reg->socket_event);
        reg->socket_event = NULL;
    }
    reg->backend_mask = 0;
    __koral_wp_lock(&g_iotab_sync);
    if (reg->source->active_registration == reg) {
        reg->source->active_registration = NULL;
    }
    __koral_wp_unlock(&g_iotab_sync);
    __koral_win_registration_retire(reg);
}

static void __koral_win_socket_registration_detach(
    KoralPollRegistration* reg) {
    __koral_lock_acquire(&reg->backend_sync);
    __koral_win_socket_registration_detach_locked(reg);
    __koral_lock_release(&reg->backend_sync);
}
#endif

static int __koral_poller_activate(KoralPollRegistration* reg) {
    KoralGroupPoller* poller = __koral_poller_ensure(reg->group);
    if (poller == NULL) {
        if (__koral_system_error_latest_domain()
                == KORAL_SYSTEM_ERROR_DOMAIN_NONE) {
            __koral_io_record_wait_failure(reg->source, 1);
        }
        return -1;
    }
    __koral_poller_link_registration(poller, reg);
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
    if (reg->source->kind == KORAL_IO_SOURCE_SOCKET &&
        new_mask != 0) {
        __koral_wp_lock(&g_iotab_sync);
        KoralPollRegistration* active =
            reg->source->active_registration;
        int active_idle =
            active != NULL && active->read_q.head == NULL &&
            active->write_q.head == NULL;
#if defined(_WIN32) || defined(_WIN64)
        int active_ref = 0;
        if (active != NULL && active != reg && active_idle) {
            active_ref = __koral_win_registration_try_ref(active);
            if (!active_ref) {
                active = NULL;
                active_idle = 0;
            }
        }
#endif
        __koral_wp_unlock(&g_iotab_sync);
        if (active != NULL && active != reg) {
            if (!active_idle) {
                __koral_winsock_record_error(WSAEINPROGRESS);
                goto activate_fail;
            }
            __koral_win_socket_registration_detach(active);
#if defined(_WIN32) || defined(_WIN64)
            if (active_ref) {
                __koral_win_registration_unref(active);
            }
#endif
        }
    }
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
        if (reg->source->kind == KORAL_IO_SOURCE_SOCKET) {
            __koral_wp_lock(&g_iotab_sync);
            reg->source->active_registration = reg;
            __koral_wp_unlock(&g_iotab_sync);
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
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &reg->group->poller, __ATOMIC_ACQUIRE);
    if (poller != NULL) {
        reg->desired = 0;
        (void)__koral_poller_activate(reg);
    }
#if defined(_WIN32) || defined(_WIN64)
    __koral_win_registration_retire(reg);
    return;
#endif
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
}

static void __koral_group_poller_kick(__koral_Group* group) {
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
static int32_t __koral_win_wait_handle(HANDLE handle, int64_t timeout_ms) {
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
        __koral_wp_lock(&g_timer_sync);
        __koral_timer_push_locked(
            wait->waiter, __koral_now_ms() + (uint64_t)timeout_ms);
        __koral_wp_unlock(&g_timer_sync);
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
                if (kind == 1) {
                    KoralPollRegistration* reg =
                        (KoralPollRegistration*)(uintptr_t)key;
                    uint32_t events =
                        (uint32_t)InterlockedExchange(
                            &reg->pending_events, 0);
                    InterlockedExchange(&reg->posted, 0);
                    __koral_io_deliver(reg, events);
                    if (InterlockedCompareExchange(
                            &reg->retired, 0, 0) != 0) {
                        __koral_win_registration_unref(reg);
                        return 1;
                    }
                    if (InterlockedCompareExchange(
                            &reg->pending_events, 0, 0) != 0 &&
                        InterlockedExchange(&reg->posted, 1) == 0) {
                        __koral_win_registration_ref(reg);
                        if (!PostQueuedCompletionStatus(
                                poller->completion_port, 0, key, NULL)) {
                            InterlockedExchange(&reg->posted, 0);
                            __koral_win_registration_unref(reg);
                        }
                    }
                    __koral_win_registration_unref(reg);
                } else {
                    __koral_win_async_wait_complete(
                        (KoralWinAsyncWait*)(uintptr_t)key);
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

static void __koral_group_poller_wait(__koral_Group* group) {
#if defined(_WIN32) || defined(_WIN64)
    // A posted IOCP wake can fail under transient completion-port quota
    // pressure. A bounded re-check makes that a delayed dispatch rather than
    // pinning the group until an unrelated socket/process event happens.
    (void)__koral_group_poller_wait_once(group, 100);
#else
    (void)__koral_group_poller_wait_once(group, -1);
#endif
}

static void __koral_group_poller_poll(__koral_Group* group) {
    (void)__koral_group_poller_wait_once(group, 0);
}

static void __koral_group_poller_destroy(__koral_Group* group) {
    KoralGroupPoller* poller =
        (KoralGroupPoller*)__atomic_load_n(
            &group->poller, __ATOMIC_ACQUIRE);
    if (poller == NULL) {
        return;
    }
    __koral_wp_lock(&poller->registrations_sync);
#if defined(_WIN32) || defined(_WIN64)
    KoralPollRegistration* reg = NULL;
    for (KoralPollRegistration* linked = poller->registrations;
         linked != NULL;) {
        KoralPollRegistration* next = linked->next_group;
        linked->group_linked = 0;
        linked->destroy_ref =
            (uint32_t)__koral_win_registration_try_ref(linked);
        if (linked->destroy_ref != 0) {
            linked->next_group = reg;
            reg = linked;
        }
        linked = next;
    }
#else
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
    while (reg != NULL) {
        KoralPollRegistration* next = reg->next_group;
#if defined(_WIN32) || defined(_WIN64)
        __koral_lock_acquire(&reg->backend_sync);
        if (reg->wait_handle != NULL) {
            int32_t wait_finished =
                reg->source->kind == KORAL_IO_SOURCE_PROCESS &&
                InterlockedCompareExchange(
                    &reg->wait_finished, 0, 0) != 0;
            if (!wait_finished) {
                (void)UnregisterWaitEx(
                    reg->wait_handle, INVALID_HANDLE_VALUE);
            }
            reg->wait_handle = NULL;
        }
        if (reg->socket_event != NULL) {
            if (reg->source->kind == KORAL_IO_SOURCE_SOCKET) {
                (void)WSAEventSelect((SOCKET)reg->source->fd,
                                     reg->socket_event, 0);
            }
            WSACloseEvent(reg->socket_event);
            reg->socket_event = NULL;
        }
        reg->backend_mask = 0;
        __koral_lock_release(&reg->backend_sync);
        LONG queued =
            InterlockedExchange(&reg->posted, 0);
        __koral_win_registration_retire(reg);
        if (queued != 0) {
            __koral_win_registration_unref(reg);
        }
        reg->destroy_ref = 0;
        __koral_win_registration_unref(reg);
#else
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
#endif
        reg = next;
    }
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

// 读回 SO_RCVTIMEO / SO_SNDTIMEO 的等待预算（毫秒）；0/缺省 = -1（无限等）。
// 非阻塞 + reactor 形态下内核超时自己不响（recv 即刻 EWOULDBLOCK、运行时
// 挂起等待）——超时只能在 park 等待层兑现（2026-12-04 修「set timeout 不
// 生效」）。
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

// ============================================================================
// Global-initializer support (accessor + state model)
// ============================================================================
// 每个全局自带动一次初始化（per-variable once），不再共用一把进程锁：认领走
// 状态字节的 CAS（0 -> 1），认领者跑初始化器，跑完以 release 发布 2。初始化器
// 跑在**无锁**状态下，所以它去碰别的全局、拿别的锁都不会形成锁序死锁。
// 同线程再入 = 初始化环：本线程的初始化栈认出名字，报
// `global initialization cycle: a -> b -> a`；他线程只是等发布，自旋让步
// （急切序在 main 体之前已把每个全局跑过一遍，这条等待路径基本不触发）。

void __koral_global_state_finish(uint8_t* state) {
    __atomic_store_n(state, 2, __ATOMIC_RELEASE);
}

// 认领初始化权：恰好一个调用者把 0 变成 1，输家走等待/环判定。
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

// 初始化链随虚拟线程走（迁移安全）：初始化环是本执行体的再入性质。
// P1b：从线程局部迁入 __koral_VtCtx 的 ginit 槽。

// 没抢到初始化权：本线程的初始化链里已有这个名字 => 环，报路径；
// 否则是别的线程在跑，自旋让步等它发布（state == 2，release）。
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

/* ---- Unicode simple case mapping (generated from UCD UnicodeData.txt
   fields 12/13; range+delta runs, binary searched). Simple mapping only:
   one codepoint in, one codepoint out (no full-mapping expansions). ---- */
struct __koral_case_range { uint32_t start; uint32_t end; int32_t delta; };

static const struct __koral_case_range __koral_upper_ranges[] = {
    {97u, 122u, -32},
    {181u, 181u, 743},
    {224u, 246u, -32},
    {248u, 254u, -32},
    {255u, 255u, 121},
    {257u, 257u, -1},
    {259u, 259u, -1},
    {261u, 261u, -1},
    {263u, 263u, -1},
    {265u, 265u, -1},
    {267u, 267u, -1},
    {269u, 269u, -1},
    {271u, 271u, -1},
    {273u, 273u, -1},
    {275u, 275u, -1},
    {277u, 277u, -1},
    {279u, 279u, -1},
    {281u, 281u, -1},
    {283u, 283u, -1},
    {285u, 285u, -1},
    {287u, 287u, -1},
    {289u, 289u, -1},
    {291u, 291u, -1},
    {293u, 293u, -1},
    {295u, 295u, -1},
    {297u, 297u, -1},
    {299u, 299u, -1},
    {301u, 301u, -1},
    {303u, 303u, -1},
    {305u, 305u, -232},
    {307u, 307u, -1},
    {309u, 309u, -1},
    {311u, 311u, -1},
    {314u, 314u, -1},
    {316u, 316u, -1},
    {318u, 318u, -1},
    {320u, 320u, -1},
    {322u, 322u, -1},
    {324u, 324u, -1},
    {326u, 326u, -1},
    {328u, 328u, -1},
    {331u, 331u, -1},
    {333u, 333u, -1},
    {335u, 335u, -1},
    {337u, 337u, -1},
    {339u, 339u, -1},
    {341u, 341u, -1},
    {343u, 343u, -1},
    {345u, 345u, -1},
    {347u, 347u, -1},
    {349u, 349u, -1},
    {351u, 351u, -1},
    {353u, 353u, -1},
    {355u, 355u, -1},
    {357u, 357u, -1},
    {359u, 359u, -1},
    {361u, 361u, -1},
    {363u, 363u, -1},
    {365u, 365u, -1},
    {367u, 367u, -1},
    {369u, 369u, -1},
    {371u, 371u, -1},
    {373u, 373u, -1},
    {375u, 375u, -1},
    {378u, 378u, -1},
    {380u, 380u, -1},
    {382u, 382u, -1},
    {383u, 383u, -300},
    {384u, 384u, 195},
    {387u, 387u, -1},
    {389u, 389u, -1},
    {392u, 392u, -1},
    {396u, 396u, -1},
    {402u, 402u, -1},
    {405u, 405u, 97},
    {409u, 409u, -1},
    {410u, 410u, 163},
    {411u, 411u, 42561},
    {414u, 414u, 130},
    {417u, 417u, -1},
    {419u, 419u, -1},
    {421u, 421u, -1},
    {424u, 424u, -1},
    {429u, 429u, -1},
    {432u, 432u, -1},
    {436u, 436u, -1},
    {438u, 438u, -1},
    {441u, 441u, -1},
    {445u, 445u, -1},
    {447u, 447u, 56},
    {453u, 453u, -1},
    {454u, 454u, -2},
    {456u, 456u, -1},
    {457u, 457u, -2},
    {459u, 459u, -1},
    {460u, 460u, -2},
    {462u, 462u, -1},
    {464u, 464u, -1},
    {466u, 466u, -1},
    {468u, 468u, -1},
    {470u, 470u, -1},
    {472u, 472u, -1},
    {474u, 474u, -1},
    {476u, 476u, -1},
    {477u, 477u, -79},
    {479u, 479u, -1},
    {481u, 481u, -1},
    {483u, 483u, -1},
    {485u, 485u, -1},
    {487u, 487u, -1},
    {489u, 489u, -1},
    {491u, 491u, -1},
    {493u, 493u, -1},
    {495u, 495u, -1},
    {498u, 498u, -1},
    {499u, 499u, -2},
    {501u, 501u, -1},
    {505u, 505u, -1},
    {507u, 507u, -1},
    {509u, 509u, -1},
    {511u, 511u, -1},
    {513u, 513u, -1},
    {515u, 515u, -1},
    {517u, 517u, -1},
    {519u, 519u, -1},
    {521u, 521u, -1},
    {523u, 523u, -1},
    {525u, 525u, -1},
    {527u, 527u, -1},
    {529u, 529u, -1},
    {531u, 531u, -1},
    {533u, 533u, -1},
    {535u, 535u, -1},
    {537u, 537u, -1},
    {539u, 539u, -1},
    {541u, 541u, -1},
    {543u, 543u, -1},
    {547u, 547u, -1},
    {549u, 549u, -1},
    {551u, 551u, -1},
    {553u, 553u, -1},
    {555u, 555u, -1},
    {557u, 557u, -1},
    {559u, 559u, -1},
    {561u, 561u, -1},
    {563u, 563u, -1},
    {572u, 572u, -1},
    {575u, 576u, 10815},
    {578u, 578u, -1},
    {583u, 583u, -1},
    {585u, 585u, -1},
    {587u, 587u, -1},
    {589u, 589u, -1},
    {591u, 591u, -1},
    {592u, 592u, 10783},
    {593u, 593u, 10780},
    {594u, 594u, 10782},
    {595u, 595u, -210},
    {596u, 596u, -206},
    {598u, 599u, -205},
    {601u, 601u, -202},
    {603u, 603u, -203},
    {604u, 604u, 42319},
    {608u, 608u, -205},
    {609u, 609u, 42315},
    {611u, 611u, -207},
    {612u, 612u, 42343},
    {613u, 613u, 42280},
    {614u, 614u, 42308},
    {616u, 616u, -209},
    {617u, 617u, -211},
    {618u, 618u, 42308},
    {619u, 619u, 10743},
    {620u, 620u, 42305},
    {623u, 623u, -211},
    {625u, 625u, 10749},
    {626u, 626u, -213},
    {629u, 629u, -214},
    {631u, 631u, 42342},
    {636u, 636u, 42342},
    {637u, 637u, 10727},
    {640u, 640u, -218},
    {642u, 642u, 42307},
    {643u, 643u, -218},
    {647u, 647u, 42282},
    {648u, 648u, -218},
    {649u, 649u, -69},
    {650u, 651u, -217},
    {652u, 652u, -71},
    {658u, 658u, -219},
    {669u, 669u, 42261},
    {670u, 670u, 42258},
    {837u, 837u, 84},
    {881u, 881u, -1},
    {883u, 883u, -1},
    {887u, 887u, -1},
    {891u, 893u, 130},
    {940u, 940u, -38},
    {941u, 943u, -37},
    {945u, 961u, -32},
    {962u, 962u, -31},
    {963u, 971u, -32},
    {972u, 972u, -64},
    {973u, 974u, -63},
    {976u, 976u, -62},
    {977u, 977u, -57},
    {981u, 981u, -47},
    {982u, 982u, -54},
    {983u, 983u, -8},
    {985u, 985u, -1},
    {987u, 987u, -1},
    {989u, 989u, -1},
    {991u, 991u, -1},
    {993u, 993u, -1},
    {995u, 995u, -1},
    {997u, 997u, -1},
    {999u, 999u, -1},
    {1001u, 1001u, -1},
    {1003u, 1003u, -1},
    {1005u, 1005u, -1},
    {1007u, 1007u, -1},
    {1008u, 1008u, -86},
    {1009u, 1009u, -80},
    {1010u, 1010u, 7},
    {1011u, 1011u, -116},
    {1013u, 1013u, -96},
    {1016u, 1016u, -1},
    {1019u, 1019u, -1},
    {1072u, 1103u, -32},
    {1104u, 1119u, -80},
    {1121u, 1121u, -1},
    {1123u, 1123u, -1},
    {1125u, 1125u, -1},
    {1127u, 1127u, -1},
    {1129u, 1129u, -1},
    {1131u, 1131u, -1},
    {1133u, 1133u, -1},
    {1135u, 1135u, -1},
    {1137u, 1137u, -1},
    {1139u, 1139u, -1},
    {1141u, 1141u, -1},
    {1143u, 1143u, -1},
    {1145u, 1145u, -1},
    {1147u, 1147u, -1},
    {1149u, 1149u, -1},
    {1151u, 1151u, -1},
    {1153u, 1153u, -1},
    {1163u, 1163u, -1},
    {1165u, 1165u, -1},
    {1167u, 1167u, -1},
    {1169u, 1169u, -1},
    {1171u, 1171u, -1},
    {1173u, 1173u, -1},
    {1175u, 1175u, -1},
    {1177u, 1177u, -1},
    {1179u, 1179u, -1},
    {1181u, 1181u, -1},
    {1183u, 1183u, -1},
    {1185u, 1185u, -1},
    {1187u, 1187u, -1},
    {1189u, 1189u, -1},
    {1191u, 1191u, -1},
    {1193u, 1193u, -1},
    {1195u, 1195u, -1},
    {1197u, 1197u, -1},
    {1199u, 1199u, -1},
    {1201u, 1201u, -1},
    {1203u, 1203u, -1},
    {1205u, 1205u, -1},
    {1207u, 1207u, -1},
    {1209u, 1209u, -1},
    {1211u, 1211u, -1},
    {1213u, 1213u, -1},
    {1215u, 1215u, -1},
    {1218u, 1218u, -1},
    {1220u, 1220u, -1},
    {1222u, 1222u, -1},
    {1224u, 1224u, -1},
    {1226u, 1226u, -1},
    {1228u, 1228u, -1},
    {1230u, 1230u, -1},
    {1231u, 1231u, -15},
    {1233u, 1233u, -1},
    {1235u, 1235u, -1},
    {1237u, 1237u, -1},
    {1239u, 1239u, -1},
    {1241u, 1241u, -1},
    {1243u, 1243u, -1},
    {1245u, 1245u, -1},
    {1247u, 1247u, -1},
    {1249u, 1249u, -1},
    {1251u, 1251u, -1},
    {1253u, 1253u, -1},
    {1255u, 1255u, -1},
    {1257u, 1257u, -1},
    {1259u, 1259u, -1},
    {1261u, 1261u, -1},
    {1263u, 1263u, -1},
    {1265u, 1265u, -1},
    {1267u, 1267u, -1},
    {1269u, 1269u, -1},
    {1271u, 1271u, -1},
    {1273u, 1273u, -1},
    {1275u, 1275u, -1},
    {1277u, 1277u, -1},
    {1279u, 1279u, -1},
    {1281u, 1281u, -1},
    {1283u, 1283u, -1},
    {1285u, 1285u, -1},
    {1287u, 1287u, -1},
    {1289u, 1289u, -1},
    {1291u, 1291u, -1},
    {1293u, 1293u, -1},
    {1295u, 1295u, -1},
    {1297u, 1297u, -1},
    {1299u, 1299u, -1},
    {1301u, 1301u, -1},
    {1303u, 1303u, -1},
    {1305u, 1305u, -1},
    {1307u, 1307u, -1},
    {1309u, 1309u, -1},
    {1311u, 1311u, -1},
    {1313u, 1313u, -1},
    {1315u, 1315u, -1},
    {1317u, 1317u, -1},
    {1319u, 1319u, -1},
    {1321u, 1321u, -1},
    {1323u, 1323u, -1},
    {1325u, 1325u, -1},
    {1327u, 1327u, -1},
    {1377u, 1414u, -48},
    {4304u, 4346u, 3008},
    {4349u, 4351u, 3008},
    {5112u, 5117u, -8},
    {7296u, 7296u, -6254},
    {7297u, 7297u, -6253},
    {7298u, 7298u, -6244},
    {7299u, 7300u, -6242},
    {7301u, 7301u, -6243},
    {7302u, 7302u, -6236},
    {7303u, 7303u, -6181},
    {7304u, 7304u, 35266},
    {7306u, 7306u, -1},
    {7545u, 7545u, 35332},
    {7549u, 7549u, 3814},
    {7566u, 7566u, 35384},
    {7681u, 7681u, -1},
    {7683u, 7683u, -1},
    {7685u, 7685u, -1},
    {7687u, 7687u, -1},
    {7689u, 7689u, -1},
    {7691u, 7691u, -1},
    {7693u, 7693u, -1},
    {7695u, 7695u, -1},
    {7697u, 7697u, -1},
    {7699u, 7699u, -1},
    {7701u, 7701u, -1},
    {7703u, 7703u, -1},
    {7705u, 7705u, -1},
    {7707u, 7707u, -1},
    {7709u, 7709u, -1},
    {7711u, 7711u, -1},
    {7713u, 7713u, -1},
    {7715u, 7715u, -1},
    {7717u, 7717u, -1},
    {7719u, 7719u, -1},
    {7721u, 7721u, -1},
    {7723u, 7723u, -1},
    {7725u, 7725u, -1},
    {7727u, 7727u, -1},
    {7729u, 7729u, -1},
    {7731u, 7731u, -1},
    {7733u, 7733u, -1},
    {7735u, 7735u, -1},
    {7737u, 7737u, -1},
    {7739u, 7739u, -1},
    {7741u, 7741u, -1},
    {7743u, 7743u, -1},
    {7745u, 7745u, -1},
    {7747u, 7747u, -1},
    {7749u, 7749u, -1},
    {7751u, 7751u, -1},
    {7753u, 7753u, -1},
    {7755u, 7755u, -1},
    {7757u, 7757u, -1},
    {7759u, 7759u, -1},
    {7761u, 7761u, -1},
    {7763u, 7763u, -1},
    {7765u, 7765u, -1},
    {7767u, 7767u, -1},
    {7769u, 7769u, -1},
    {7771u, 7771u, -1},
    {7773u, 7773u, -1},
    {7775u, 7775u, -1},
    {7777u, 7777u, -1},
    {7779u, 7779u, -1},
    {7781u, 7781u, -1},
    {7783u, 7783u, -1},
    {7785u, 7785u, -1},
    {7787u, 7787u, -1},
    {7789u, 7789u, -1},
    {7791u, 7791u, -1},
    {7793u, 7793u, -1},
    {7795u, 7795u, -1},
    {7797u, 7797u, -1},
    {7799u, 7799u, -1},
    {7801u, 7801u, -1},
    {7803u, 7803u, -1},
    {7805u, 7805u, -1},
    {7807u, 7807u, -1},
    {7809u, 7809u, -1},
    {7811u, 7811u, -1},
    {7813u, 7813u, -1},
    {7815u, 7815u, -1},
    {7817u, 7817u, -1},
    {7819u, 7819u, -1},
    {7821u, 7821u, -1},
    {7823u, 7823u, -1},
    {7825u, 7825u, -1},
    {7827u, 7827u, -1},
    {7829u, 7829u, -1},
    {7835u, 7835u, -59},
    {7841u, 7841u, -1},
    {7843u, 7843u, -1},
    {7845u, 7845u, -1},
    {7847u, 7847u, -1},
    {7849u, 7849u, -1},
    {7851u, 7851u, -1},
    {7853u, 7853u, -1},
    {7855u, 7855u, -1},
    {7857u, 7857u, -1},
    {7859u, 7859u, -1},
    {7861u, 7861u, -1},
    {7863u, 7863u, -1},
    {7865u, 7865u, -1},
    {7867u, 7867u, -1},
    {7869u, 7869u, -1},
    {7871u, 7871u, -1},
    {7873u, 7873u, -1},
    {7875u, 7875u, -1},
    {7877u, 7877u, -1},
    {7879u, 7879u, -1},
    {7881u, 7881u, -1},
    {7883u, 7883u, -1},
    {7885u, 7885u, -1},
    {7887u, 7887u, -1},
    {7889u, 7889u, -1},
    {7891u, 7891u, -1},
    {7893u, 7893u, -1},
    {7895u, 7895u, -1},
    {7897u, 7897u, -1},
    {7899u, 7899u, -1},
    {7901u, 7901u, -1},
    {7903u, 7903u, -1},
    {7905u, 7905u, -1},
    {7907u, 7907u, -1},
    {7909u, 7909u, -1},
    {7911u, 7911u, -1},
    {7913u, 7913u, -1},
    {7915u, 7915u, -1},
    {7917u, 7917u, -1},
    {7919u, 7919u, -1},
    {7921u, 7921u, -1},
    {7923u, 7923u, -1},
    {7925u, 7925u, -1},
    {7927u, 7927u, -1},
    {7929u, 7929u, -1},
    {7931u, 7931u, -1},
    {7933u, 7933u, -1},
    {7935u, 7935u, -1},
    {7936u, 7943u, 8},
    {7952u, 7957u, 8},
    {7968u, 7975u, 8},
    {7984u, 7991u, 8},
    {8000u, 8005u, 8},
    {8017u, 8017u, 8},
    {8019u, 8019u, 8},
    {8021u, 8021u, 8},
    {8023u, 8023u, 8},
    {8032u, 8039u, 8},
    {8048u, 8049u, 74},
    {8050u, 8053u, 86},
    {8054u, 8055u, 100},
    {8056u, 8057u, 128},
    {8058u, 8059u, 112},
    {8060u, 8061u, 126},
    {8064u, 8071u, 8},
    {8080u, 8087u, 8},
    {8096u, 8103u, 8},
    {8112u, 8113u, 8},
    {8115u, 8115u, 9},
    {8126u, 8126u, -7205},
    {8131u, 8131u, 9},
    {8144u, 8145u, 8},
    {8160u, 8161u, 8},
    {8165u, 8165u, 7},
    {8179u, 8179u, 9},
    {8526u, 8526u, -28},
    {8560u, 8575u, -16},
    {8580u, 8580u, -1},
    {9424u, 9449u, -26},
    {11312u, 11359u, -48},
    {11361u, 11361u, -1},
    {11365u, 11365u, -10795},
    {11366u, 11366u, -10792},
    {11368u, 11368u, -1},
    {11370u, 11370u, -1},
    {11372u, 11372u, -1},
    {11379u, 11379u, -1},
    {11382u, 11382u, -1},
    {11393u, 11393u, -1},
    {11395u, 11395u, -1},
    {11397u, 11397u, -1},
    {11399u, 11399u, -1},
    {11401u, 11401u, -1},
    {11403u, 11403u, -1},
    {11405u, 11405u, -1},
    {11407u, 11407u, -1},
    {11409u, 11409u, -1},
    {11411u, 11411u, -1},
    {11413u, 11413u, -1},
    {11415u, 11415u, -1},
    {11417u, 11417u, -1},
    {11419u, 11419u, -1},
    {11421u, 11421u, -1},
    {11423u, 11423u, -1},
    {11425u, 11425u, -1},
    {11427u, 11427u, -1},
    {11429u, 11429u, -1},
    {11431u, 11431u, -1},
    {11433u, 11433u, -1},
    {11435u, 11435u, -1},
    {11437u, 11437u, -1},
    {11439u, 11439u, -1},
    {11441u, 11441u, -1},
    {11443u, 11443u, -1},
    {11445u, 11445u, -1},
    {11447u, 11447u, -1},
    {11449u, 11449u, -1},
    {11451u, 11451u, -1},
    {11453u, 11453u, -1},
    {11455u, 11455u, -1},
    {11457u, 11457u, -1},
    {11459u, 11459u, -1},
    {11461u, 11461u, -1},
    {11463u, 11463u, -1},
    {11465u, 11465u, -1},
    {11467u, 11467u, -1},
    {11469u, 11469u, -1},
    {11471u, 11471u, -1},
    {11473u, 11473u, -1},
    {11475u, 11475u, -1},
    {11477u, 11477u, -1},
    {11479u, 11479u, -1},
    {11481u, 11481u, -1},
    {11483u, 11483u, -1},
    {11485u, 11485u, -1},
    {11487u, 11487u, -1},
    {11489u, 11489u, -1},
    {11491u, 11491u, -1},
    {11500u, 11500u, -1},
    {11502u, 11502u, -1},
    {11507u, 11507u, -1},
    {11520u, 11557u, -7264},
    {11559u, 11559u, -7264},
    {11565u, 11565u, -7264},
    {42561u, 42561u, -1},
    {42563u, 42563u, -1},
    {42565u, 42565u, -1},
    {42567u, 42567u, -1},
    {42569u, 42569u, -1},
    {42571u, 42571u, -1},
    {42573u, 42573u, -1},
    {42575u, 42575u, -1},
    {42577u, 42577u, -1},
    {42579u, 42579u, -1},
    {42581u, 42581u, -1},
    {42583u, 42583u, -1},
    {42585u, 42585u, -1},
    {42587u, 42587u, -1},
    {42589u, 42589u, -1},
    {42591u, 42591u, -1},
    {42593u, 42593u, -1},
    {42595u, 42595u, -1},
    {42597u, 42597u, -1},
    {42599u, 42599u, -1},
    {42601u, 42601u, -1},
    {42603u, 42603u, -1},
    {42605u, 42605u, -1},
    {42625u, 42625u, -1},
    {42627u, 42627u, -1},
    {42629u, 42629u, -1},
    {42631u, 42631u, -1},
    {42633u, 42633u, -1},
    {42635u, 42635u, -1},
    {42637u, 42637u, -1},
    {42639u, 42639u, -1},
    {42641u, 42641u, -1},
    {42643u, 42643u, -1},
    {42645u, 42645u, -1},
    {42647u, 42647u, -1},
    {42649u, 42649u, -1},
    {42651u, 42651u, -1},
    {42787u, 42787u, -1},
    {42789u, 42789u, -1},
    {42791u, 42791u, -1},
    {42793u, 42793u, -1},
    {42795u, 42795u, -1},
    {42797u, 42797u, -1},
    {42799u, 42799u, -1},
    {42803u, 42803u, -1},
    {42805u, 42805u, -1},
    {42807u, 42807u, -1},
    {42809u, 42809u, -1},
    {42811u, 42811u, -1},
    {42813u, 42813u, -1},
    {42815u, 42815u, -1},
    {42817u, 42817u, -1},
    {42819u, 42819u, -1},
    {42821u, 42821u, -1},
    {42823u, 42823u, -1},
    {42825u, 42825u, -1},
    {42827u, 42827u, -1},
    {42829u, 42829u, -1},
    {42831u, 42831u, -1},
    {42833u, 42833u, -1},
    {42835u, 42835u, -1},
    {42837u, 42837u, -1},
    {42839u, 42839u, -1},
    {42841u, 42841u, -1},
    {42843u, 42843u, -1},
    {42845u, 42845u, -1},
    {42847u, 42847u, -1},
    {42849u, 42849u, -1},
    {42851u, 42851u, -1},
    {42853u, 42853u, -1},
    {42855u, 42855u, -1},
    {42857u, 42857u, -1},
    {42859u, 42859u, -1},
    {42861u, 42861u, -1},
    {42863u, 42863u, -1},
    {42874u, 42874u, -1},
    {42876u, 42876u, -1},
    {42879u, 42879u, -1},
    {42881u, 42881u, -1},
    {42883u, 42883u, -1},
    {42885u, 42885u, -1},
    {42887u, 42887u, -1},
    {42892u, 42892u, -1},
    {42897u, 42897u, -1},
    {42899u, 42899u, -1},
    {42900u, 42900u, 48},
    {42903u, 42903u, -1},
    {42905u, 42905u, -1},
    {42907u, 42907u, -1},
    {42909u, 42909u, -1},
    {42911u, 42911u, -1},
    {42913u, 42913u, -1},
    {42915u, 42915u, -1},
    {42917u, 42917u, -1},
    {42919u, 42919u, -1},
    {42921u, 42921u, -1},
    {42933u, 42933u, -1},
    {42935u, 42935u, -1},
    {42937u, 42937u, -1},
    {42939u, 42939u, -1},
    {42941u, 42941u, -1},
    {42943u, 42943u, -1},
    {42945u, 42945u, -1},
    {42947u, 42947u, -1},
    {42952u, 42952u, -1},
    {42954u, 42954u, -1},
    {42957u, 42957u, -1},
    {42959u, 42959u, -1},
    {42961u, 42961u, -1},
    {42963u, 42963u, -1},
    {42965u, 42965u, -1},
    {42967u, 42967u, -1},
    {42969u, 42969u, -1},
    {42971u, 42971u, -1},
    {42998u, 42998u, -1},
    {43851u, 43852u, 33},
    {43859u, 43859u, -928},
    {43888u, 43967u, -38864},
    {65345u, 65370u, -32},
    {66600u, 66639u, -40},
    {66776u, 66811u, -40},
    {66967u, 66977u, -39},
    {66979u, 66993u, -39},
    {66995u, 67001u, -39},
    {67003u, 67004u, -39},
    {68800u, 68850u, -64},
    {68976u, 68997u, -32},
    {71872u, 71903u, -32},
    {93792u, 93823u, -32},
    {93883u, 93907u, -27},
    {122689u, 122689u, -1},
    {122697u, 122697u, -1},
    {122699u, 122699u, -1},
    {122702u, 122702u, -1},
    {122706u, 122706u, -1},
    {122729u, 122729u, -1},
    {122731u, 122731u, -1},
    {122733u, 122733u, -1},
    {122735u, 122735u, -1},
    {122739u, 122739u, -1},
    {122741u, 122741u, -1},
    {122743u, 122743u, -1},
    {122745u, 122745u, -1},
    {122747u, 122747u, -1},
    {122749u, 122749u, -1},
    {122751u, 122751u, -1},
    {125218u, 125251u, -34},
};

static const struct __koral_case_range __koral_lower_ranges[] = {
    {65u, 90u, 32},
    {192u, 214u, 32},
    {216u, 222u, 32},
    {256u, 256u, 1},
    {258u, 258u, 1},
    {260u, 260u, 1},
    {262u, 262u, 1},
    {264u, 264u, 1},
    {266u, 266u, 1},
    {268u, 268u, 1},
    {270u, 270u, 1},
    {272u, 272u, 1},
    {274u, 274u, 1},
    {276u, 276u, 1},
    {278u, 278u, 1},
    {280u, 280u, 1},
    {282u, 282u, 1},
    {284u, 284u, 1},
    {286u, 286u, 1},
    {288u, 288u, 1},
    {290u, 290u, 1},
    {292u, 292u, 1},
    {294u, 294u, 1},
    {296u, 296u, 1},
    {298u, 298u, 1},
    {300u, 300u, 1},
    {302u, 302u, 1},
    {304u, 304u, -199},
    {306u, 306u, 1},
    {308u, 308u, 1},
    {310u, 310u, 1},
    {313u, 313u, 1},
    {315u, 315u, 1},
    {317u, 317u, 1},
    {319u, 319u, 1},
    {321u, 321u, 1},
    {323u, 323u, 1},
    {325u, 325u, 1},
    {327u, 327u, 1},
    {330u, 330u, 1},
    {332u, 332u, 1},
    {334u, 334u, 1},
    {336u, 336u, 1},
    {338u, 338u, 1},
    {340u, 340u, 1},
    {342u, 342u, 1},
    {344u, 344u, 1},
    {346u, 346u, 1},
    {348u, 348u, 1},
    {350u, 350u, 1},
    {352u, 352u, 1},
    {354u, 354u, 1},
    {356u, 356u, 1},
    {358u, 358u, 1},
    {360u, 360u, 1},
    {362u, 362u, 1},
    {364u, 364u, 1},
    {366u, 366u, 1},
    {368u, 368u, 1},
    {370u, 370u, 1},
    {372u, 372u, 1},
    {374u, 374u, 1},
    {376u, 376u, -121},
    {377u, 377u, 1},
    {379u, 379u, 1},
    {381u, 381u, 1},
    {385u, 385u, 210},
    {386u, 386u, 1},
    {388u, 388u, 1},
    {390u, 390u, 206},
    {391u, 391u, 1},
    {393u, 394u, 205},
    {395u, 395u, 1},
    {398u, 398u, 79},
    {399u, 399u, 202},
    {400u, 400u, 203},
    {401u, 401u, 1},
    {403u, 403u, 205},
    {404u, 404u, 207},
    {406u, 406u, 211},
    {407u, 407u, 209},
    {408u, 408u, 1},
    {412u, 412u, 211},
    {413u, 413u, 213},
    {415u, 415u, 214},
    {416u, 416u, 1},
    {418u, 418u, 1},
    {420u, 420u, 1},
    {422u, 422u, 218},
    {423u, 423u, 1},
    {425u, 425u, 218},
    {428u, 428u, 1},
    {430u, 430u, 218},
    {431u, 431u, 1},
    {433u, 434u, 217},
    {435u, 435u, 1},
    {437u, 437u, 1},
    {439u, 439u, 219},
    {440u, 440u, 1},
    {444u, 444u, 1},
    {452u, 452u, 2},
    {453u, 453u, 1},
    {455u, 455u, 2},
    {456u, 456u, 1},
    {458u, 458u, 2},
    {459u, 459u, 1},
    {461u, 461u, 1},
    {463u, 463u, 1},
    {465u, 465u, 1},
    {467u, 467u, 1},
    {469u, 469u, 1},
    {471u, 471u, 1},
    {473u, 473u, 1},
    {475u, 475u, 1},
    {478u, 478u, 1},
    {480u, 480u, 1},
    {482u, 482u, 1},
    {484u, 484u, 1},
    {486u, 486u, 1},
    {488u, 488u, 1},
    {490u, 490u, 1},
    {492u, 492u, 1},
    {494u, 494u, 1},
    {497u, 497u, 2},
    {498u, 498u, 1},
    {500u, 500u, 1},
    {502u, 502u, -97},
    {503u, 503u, -56},
    {504u, 504u, 1},
    {506u, 506u, 1},
    {508u, 508u, 1},
    {510u, 510u, 1},
    {512u, 512u, 1},
    {514u, 514u, 1},
    {516u, 516u, 1},
    {518u, 518u, 1},
    {520u, 520u, 1},
    {522u, 522u, 1},
    {524u, 524u, 1},
    {526u, 526u, 1},
    {528u, 528u, 1},
    {530u, 530u, 1},
    {532u, 532u, 1},
    {534u, 534u, 1},
    {536u, 536u, 1},
    {538u, 538u, 1},
    {540u, 540u, 1},
    {542u, 542u, 1},
    {544u, 544u, -130},
    {546u, 546u, 1},
    {548u, 548u, 1},
    {550u, 550u, 1},
    {552u, 552u, 1},
    {554u, 554u, 1},
    {556u, 556u, 1},
    {558u, 558u, 1},
    {560u, 560u, 1},
    {562u, 562u, 1},
    {570u, 570u, 10795},
    {571u, 571u, 1},
    {573u, 573u, -163},
    {574u, 574u, 10792},
    {577u, 577u, 1},
    {579u, 579u, -195},
    {580u, 580u, 69},
    {581u, 581u, 71},
    {582u, 582u, 1},
    {584u, 584u, 1},
    {586u, 586u, 1},
    {588u, 588u, 1},
    {590u, 590u, 1},
    {880u, 880u, 1},
    {882u, 882u, 1},
    {886u, 886u, 1},
    {895u, 895u, 116},
    {902u, 902u, 38},
    {904u, 906u, 37},
    {908u, 908u, 64},
    {910u, 911u, 63},
    {913u, 929u, 32},
    {931u, 939u, 32},
    {975u, 975u, 8},
    {984u, 984u, 1},
    {986u, 986u, 1},
    {988u, 988u, 1},
    {990u, 990u, 1},
    {992u, 992u, 1},
    {994u, 994u, 1},
    {996u, 996u, 1},
    {998u, 998u, 1},
    {1000u, 1000u, 1},
    {1002u, 1002u, 1},
    {1004u, 1004u, 1},
    {1006u, 1006u, 1},
    {1012u, 1012u, -60},
    {1015u, 1015u, 1},
    {1017u, 1017u, -7},
    {1018u, 1018u, 1},
    {1021u, 1023u, -130},
    {1024u, 1039u, 80},
    {1040u, 1071u, 32},
    {1120u, 1120u, 1},
    {1122u, 1122u, 1},
    {1124u, 1124u, 1},
    {1126u, 1126u, 1},
    {1128u, 1128u, 1},
    {1130u, 1130u, 1},
    {1132u, 1132u, 1},
    {1134u, 1134u, 1},
    {1136u, 1136u, 1},
    {1138u, 1138u, 1},
    {1140u, 1140u, 1},
    {1142u, 1142u, 1},
    {1144u, 1144u, 1},
    {1146u, 1146u, 1},
    {1148u, 1148u, 1},
    {1150u, 1150u, 1},
    {1152u, 1152u, 1},
    {1162u, 1162u, 1},
    {1164u, 1164u, 1},
    {1166u, 1166u, 1},
    {1168u, 1168u, 1},
    {1170u, 1170u, 1},
    {1172u, 1172u, 1},
    {1174u, 1174u, 1},
    {1176u, 1176u, 1},
    {1178u, 1178u, 1},
    {1180u, 1180u, 1},
    {1182u, 1182u, 1},
    {1184u, 1184u, 1},
    {1186u, 1186u, 1},
    {1188u, 1188u, 1},
    {1190u, 1190u, 1},
    {1192u, 1192u, 1},
    {1194u, 1194u, 1},
    {1196u, 1196u, 1},
    {1198u, 1198u, 1},
    {1200u, 1200u, 1},
    {1202u, 1202u, 1},
    {1204u, 1204u, 1},
    {1206u, 1206u, 1},
    {1208u, 1208u, 1},
    {1210u, 1210u, 1},
    {1212u, 1212u, 1},
    {1214u, 1214u, 1},
    {1216u, 1216u, 15},
    {1217u, 1217u, 1},
    {1219u, 1219u, 1},
    {1221u, 1221u, 1},
    {1223u, 1223u, 1},
    {1225u, 1225u, 1},
    {1227u, 1227u, 1},
    {1229u, 1229u, 1},
    {1232u, 1232u, 1},
    {1234u, 1234u, 1},
    {1236u, 1236u, 1},
    {1238u, 1238u, 1},
    {1240u, 1240u, 1},
    {1242u, 1242u, 1},
    {1244u, 1244u, 1},
    {1246u, 1246u, 1},
    {1248u, 1248u, 1},
    {1250u, 1250u, 1},
    {1252u, 1252u, 1},
    {1254u, 1254u, 1},
    {1256u, 1256u, 1},
    {1258u, 1258u, 1},
    {1260u, 1260u, 1},
    {1262u, 1262u, 1},
    {1264u, 1264u, 1},
    {1266u, 1266u, 1},
    {1268u, 1268u, 1},
    {1270u, 1270u, 1},
    {1272u, 1272u, 1},
    {1274u, 1274u, 1},
    {1276u, 1276u, 1},
    {1278u, 1278u, 1},
    {1280u, 1280u, 1},
    {1282u, 1282u, 1},
    {1284u, 1284u, 1},
    {1286u, 1286u, 1},
    {1288u, 1288u, 1},
    {1290u, 1290u, 1},
    {1292u, 1292u, 1},
    {1294u, 1294u, 1},
    {1296u, 1296u, 1},
    {1298u, 1298u, 1},
    {1300u, 1300u, 1},
    {1302u, 1302u, 1},
    {1304u, 1304u, 1},
    {1306u, 1306u, 1},
    {1308u, 1308u, 1},
    {1310u, 1310u, 1},
    {1312u, 1312u, 1},
    {1314u, 1314u, 1},
    {1316u, 1316u, 1},
    {1318u, 1318u, 1},
    {1320u, 1320u, 1},
    {1322u, 1322u, 1},
    {1324u, 1324u, 1},
    {1326u, 1326u, 1},
    {1329u, 1366u, 48},
    {4256u, 4293u, 7264},
    {4295u, 4295u, 7264},
    {4301u, 4301u, 7264},
    {5024u, 5103u, 38864},
    {5104u, 5109u, 8},
    {7305u, 7305u, 1},
    {7312u, 7354u, -3008},
    {7357u, 7359u, -3008},
    {7680u, 7680u, 1},
    {7682u, 7682u, 1},
    {7684u, 7684u, 1},
    {7686u, 7686u, 1},
    {7688u, 7688u, 1},
    {7690u, 7690u, 1},
    {7692u, 7692u, 1},
    {7694u, 7694u, 1},
    {7696u, 7696u, 1},
    {7698u, 7698u, 1},
    {7700u, 7700u, 1},
    {7702u, 7702u, 1},
    {7704u, 7704u, 1},
    {7706u, 7706u, 1},
    {7708u, 7708u, 1},
    {7710u, 7710u, 1},
    {7712u, 7712u, 1},
    {7714u, 7714u, 1},
    {7716u, 7716u, 1},
    {7718u, 7718u, 1},
    {7720u, 7720u, 1},
    {7722u, 7722u, 1},
    {7724u, 7724u, 1},
    {7726u, 7726u, 1},
    {7728u, 7728u, 1},
    {7730u, 7730u, 1},
    {7732u, 7732u, 1},
    {7734u, 7734u, 1},
    {7736u, 7736u, 1},
    {7738u, 7738u, 1},
    {7740u, 7740u, 1},
    {7742u, 7742u, 1},
    {7744u, 7744u, 1},
    {7746u, 7746u, 1},
    {7748u, 7748u, 1},
    {7750u, 7750u, 1},
    {7752u, 7752u, 1},
    {7754u, 7754u, 1},
    {7756u, 7756u, 1},
    {7758u, 7758u, 1},
    {7760u, 7760u, 1},
    {7762u, 7762u, 1},
    {7764u, 7764u, 1},
    {7766u, 7766u, 1},
    {7768u, 7768u, 1},
    {7770u, 7770u, 1},
    {7772u, 7772u, 1},
    {7774u, 7774u, 1},
    {7776u, 7776u, 1},
    {7778u, 7778u, 1},
    {7780u, 7780u, 1},
    {7782u, 7782u, 1},
    {7784u, 7784u, 1},
    {7786u, 7786u, 1},
    {7788u, 7788u, 1},
    {7790u, 7790u, 1},
    {7792u, 7792u, 1},
    {7794u, 7794u, 1},
    {7796u, 7796u, 1},
    {7798u, 7798u, 1},
    {7800u, 7800u, 1},
    {7802u, 7802u, 1},
    {7804u, 7804u, 1},
    {7806u, 7806u, 1},
    {7808u, 7808u, 1},
    {7810u, 7810u, 1},
    {7812u, 7812u, 1},
    {7814u, 7814u, 1},
    {7816u, 7816u, 1},
    {7818u, 7818u, 1},
    {7820u, 7820u, 1},
    {7822u, 7822u, 1},
    {7824u, 7824u, 1},
    {7826u, 7826u, 1},
    {7828u, 7828u, 1},
    {7838u, 7838u, -7615},
    {7840u, 7840u, 1},
    {7842u, 7842u, 1},
    {7844u, 7844u, 1},
    {7846u, 7846u, 1},
    {7848u, 7848u, 1},
    {7850u, 7850u, 1},
    {7852u, 7852u, 1},
    {7854u, 7854u, 1},
    {7856u, 7856u, 1},
    {7858u, 7858u, 1},
    {7860u, 7860u, 1},
    {7862u, 7862u, 1},
    {7864u, 7864u, 1},
    {7866u, 7866u, 1},
    {7868u, 7868u, 1},
    {7870u, 7870u, 1},
    {7872u, 7872u, 1},
    {7874u, 7874u, 1},
    {7876u, 7876u, 1},
    {7878u, 7878u, 1},
    {7880u, 7880u, 1},
    {7882u, 7882u, 1},
    {7884u, 7884u, 1},
    {7886u, 7886u, 1},
    {7888u, 7888u, 1},
    {7890u, 7890u, 1},
    {7892u, 7892u, 1},
    {7894u, 7894u, 1},
    {7896u, 7896u, 1},
    {7898u, 7898u, 1},
    {7900u, 7900u, 1},
    {7902u, 7902u, 1},
    {7904u, 7904u, 1},
    {7906u, 7906u, 1},
    {7908u, 7908u, 1},
    {7910u, 7910u, 1},
    {7912u, 7912u, 1},
    {7914u, 7914u, 1},
    {7916u, 7916u, 1},
    {7918u, 7918u, 1},
    {7920u, 7920u, 1},
    {7922u, 7922u, 1},
    {7924u, 7924u, 1},
    {7926u, 7926u, 1},
    {7928u, 7928u, 1},
    {7930u, 7930u, 1},
    {7932u, 7932u, 1},
    {7934u, 7934u, 1},
    {7944u, 7951u, -8},
    {7960u, 7965u, -8},
    {7976u, 7983u, -8},
    {7992u, 7999u, -8},
    {8008u, 8013u, -8},
    {8025u, 8025u, -8},
    {8027u, 8027u, -8},
    {8029u, 8029u, -8},
    {8031u, 8031u, -8},
    {8040u, 8047u, -8},
    {8072u, 8079u, -8},
    {8088u, 8095u, -8},
    {8104u, 8111u, -8},
    {8120u, 8121u, -8},
    {8122u, 8123u, -74},
    {8124u, 8124u, -9},
    {8136u, 8139u, -86},
    {8140u, 8140u, -9},
    {8152u, 8153u, -8},
    {8154u, 8155u, -100},
    {8168u, 8169u, -8},
    {8170u, 8171u, -112},
    {8172u, 8172u, -7},
    {8184u, 8185u, -128},
    {8186u, 8187u, -126},
    {8188u, 8188u, -9},
    {8486u, 8486u, -7517},
    {8490u, 8490u, -8383},
    {8491u, 8491u, -8262},
    {8498u, 8498u, 28},
    {8544u, 8559u, 16},
    {8579u, 8579u, 1},
    {9398u, 9423u, 26},
    {11264u, 11311u, 48},
    {11360u, 11360u, 1},
    {11362u, 11362u, -10743},
    {11363u, 11363u, -3814},
    {11364u, 11364u, -10727},
    {11367u, 11367u, 1},
    {11369u, 11369u, 1},
    {11371u, 11371u, 1},
    {11373u, 11373u, -10780},
    {11374u, 11374u, -10749},
    {11375u, 11375u, -10783},
    {11376u, 11376u, -10782},
    {11378u, 11378u, 1},
    {11381u, 11381u, 1},
    {11390u, 11391u, -10815},
    {11392u, 11392u, 1},
    {11394u, 11394u, 1},
    {11396u, 11396u, 1},
    {11398u, 11398u, 1},
    {11400u, 11400u, 1},
    {11402u, 11402u, 1},
    {11404u, 11404u, 1},
    {11406u, 11406u, 1},
    {11408u, 11408u, 1},
    {11410u, 11410u, 1},
    {11412u, 11412u, 1},
    {11414u, 11414u, 1},
    {11416u, 11416u, 1},
    {11418u, 11418u, 1},
    {11420u, 11420u, 1},
    {11422u, 11422u, 1},
    {11424u, 11424u, 1},
    {11426u, 11426u, 1},
    {11428u, 11428u, 1},
    {11430u, 11430u, 1},
    {11432u, 11432u, 1},
    {11434u, 11434u, 1},
    {11436u, 11436u, 1},
    {11438u, 11438u, 1},
    {11440u, 11440u, 1},
    {11442u, 11442u, 1},
    {11444u, 11444u, 1},
    {11446u, 11446u, 1},
    {11448u, 11448u, 1},
    {11450u, 11450u, 1},
    {11452u, 11452u, 1},
    {11454u, 11454u, 1},
    {11456u, 11456u, 1},
    {11458u, 11458u, 1},
    {11460u, 11460u, 1},
    {11462u, 11462u, 1},
    {11464u, 11464u, 1},
    {11466u, 11466u, 1},
    {11468u, 11468u, 1},
    {11470u, 11470u, 1},
    {11472u, 11472u, 1},
    {11474u, 11474u, 1},
    {11476u, 11476u, 1},
    {11478u, 11478u, 1},
    {11480u, 11480u, 1},
    {11482u, 11482u, 1},
    {11484u, 11484u, 1},
    {11486u, 11486u, 1},
    {11488u, 11488u, 1},
    {11490u, 11490u, 1},
    {11499u, 11499u, 1},
    {11501u, 11501u, 1},
    {11506u, 11506u, 1},
    {42560u, 42560u, 1},
    {42562u, 42562u, 1},
    {42564u, 42564u, 1},
    {42566u, 42566u, 1},
    {42568u, 42568u, 1},
    {42570u, 42570u, 1},
    {42572u, 42572u, 1},
    {42574u, 42574u, 1},
    {42576u, 42576u, 1},
    {42578u, 42578u, 1},
    {42580u, 42580u, 1},
    {42582u, 42582u, 1},
    {42584u, 42584u, 1},
    {42586u, 42586u, 1},
    {42588u, 42588u, 1},
    {42590u, 42590u, 1},
    {42592u, 42592u, 1},
    {42594u, 42594u, 1},
    {42596u, 42596u, 1},
    {42598u, 42598u, 1},
    {42600u, 42600u, 1},
    {42602u, 42602u, 1},
    {42604u, 42604u, 1},
    {42624u, 42624u, 1},
    {42626u, 42626u, 1},
    {42628u, 42628u, 1},
    {42630u, 42630u, 1},
    {42632u, 42632u, 1},
    {42634u, 42634u, 1},
    {42636u, 42636u, 1},
    {42638u, 42638u, 1},
    {42640u, 42640u, 1},
    {42642u, 42642u, 1},
    {42644u, 42644u, 1},
    {42646u, 42646u, 1},
    {42648u, 42648u, 1},
    {42650u, 42650u, 1},
    {42786u, 42786u, 1},
    {42788u, 42788u, 1},
    {42790u, 42790u, 1},
    {42792u, 42792u, 1},
    {42794u, 42794u, 1},
    {42796u, 42796u, 1},
    {42798u, 42798u, 1},
    {42802u, 42802u, 1},
    {42804u, 42804u, 1},
    {42806u, 42806u, 1},
    {42808u, 42808u, 1},
    {42810u, 42810u, 1},
    {42812u, 42812u, 1},
    {42814u, 42814u, 1},
    {42816u, 42816u, 1},
    {42818u, 42818u, 1},
    {42820u, 42820u, 1},
    {42822u, 42822u, 1},
    {42824u, 42824u, 1},
    {42826u, 42826u, 1},
    {42828u, 42828u, 1},
    {42830u, 42830u, 1},
    {42832u, 42832u, 1},
    {42834u, 42834u, 1},
    {42836u, 42836u, 1},
    {42838u, 42838u, 1},
    {42840u, 42840u, 1},
    {42842u, 42842u, 1},
    {42844u, 42844u, 1},
    {42846u, 42846u, 1},
    {42848u, 42848u, 1},
    {42850u, 42850u, 1},
    {42852u, 42852u, 1},
    {42854u, 42854u, 1},
    {42856u, 42856u, 1},
    {42858u, 42858u, 1},
    {42860u, 42860u, 1},
    {42862u, 42862u, 1},
    {42873u, 42873u, 1},
    {42875u, 42875u, 1},
    {42877u, 42877u, -35332},
    {42878u, 42878u, 1},
    {42880u, 42880u, 1},
    {42882u, 42882u, 1},
    {42884u, 42884u, 1},
    {42886u, 42886u, 1},
    {42891u, 42891u, 1},
    {42893u, 42893u, -42280},
    {42896u, 42896u, 1},
    {42898u, 42898u, 1},
    {42902u, 42902u, 1},
    {42904u, 42904u, 1},
    {42906u, 42906u, 1},
    {42908u, 42908u, 1},
    {42910u, 42910u, 1},
    {42912u, 42912u, 1},
    {42914u, 42914u, 1},
    {42916u, 42916u, 1},
    {42918u, 42918u, 1},
    {42920u, 42920u, 1},
    {42922u, 42922u, -42308},
    {42923u, 42923u, -42319},
    {42924u, 42924u, -42315},
    {42925u, 42925u, -42305},
    {42926u, 42926u, -42308},
    {42928u, 42928u, -42258},
    {42929u, 42929u, -42282},
    {42930u, 42930u, -42261},
    {42931u, 42931u, 928},
    {42932u, 42932u, 1},
    {42934u, 42934u, 1},
    {42936u, 42936u, 1},
    {42938u, 42938u, 1},
    {42940u, 42940u, 1},
    {42942u, 42942u, 1},
    {42944u, 42944u, 1},
    {42946u, 42946u, 1},
    {42948u, 42948u, -48},
    {42949u, 42949u, -42307},
    {42950u, 42950u, -35384},
    {42951u, 42951u, 1},
    {42953u, 42953u, 1},
    {42955u, 42955u, -42343},
    {42956u, 42956u, 1},
    {42958u, 42958u, 1},
    {42960u, 42960u, 1},
    {42962u, 42962u, 1},
    {42964u, 42964u, 1},
    {42966u, 42966u, 1},
    {42968u, 42968u, 1},
    {42970u, 42970u, 1},
    {42972u, 42972u, -42561},
    {42973u, 42973u, -42342},
    {42978u, 42978u, -42342},
    {42997u, 42997u, 1},
    {43884u, 43885u, -33},
    {65313u, 65338u, 32},
    {66560u, 66599u, 40},
    {66736u, 66771u, 40},
    {66928u, 66938u, 39},
    {66940u, 66954u, 39},
    {66956u, 66962u, 39},
    {66964u, 66965u, 39},
    {68736u, 68786u, 64},
    {68944u, 68965u, 32},
    {71840u, 71871u, 32},
    {93760u, 93791u, 32},
    {93856u, 93880u, 27},
    {122688u, 122688u, 1},
    {122696u, 122696u, 1},
    {122698u, 122698u, 1},
    {122701u, 122701u, 1},
    {122705u, 122705u, 1},
    {122728u, 122728u, 1},
    {122730u, 122730u, 1},
    {122732u, 122732u, 1},
    {122734u, 122734u, 1},
    {122738u, 122738u, 1},
    {122740u, 122740u, 1},
    {122742u, 122742u, 1},
    {122744u, 122744u, 1},
    {122746u, 122746u, 1},
    {122748u, 122748u, 1},
    {122750u, 122750u, 1},
    {125184u, 125217u, 34},
};

static uint32_t __koral_case_map(uint32_t cp, const struct __koral_case_range* ranges, size_t count) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < ranges[mid].start) {
            hi = mid;
        } else if (cp > ranges[mid].end) {
            lo = mid + 1;
        } else {
            return cp + (uint32_t)ranges[mid].delta;
        }
    }
    return cp;
}

uint32_t __koral_rune_upper(uint32_t cp) {
    return __koral_case_map(cp, __koral_upper_ranges, sizeof(__koral_upper_ranges) / sizeof(__koral_upper_ranges[0]));
}

uint32_t __koral_rune_lower(uint32_t cp) {
    return __koral_case_map(cp, __koral_lower_ranges, sizeof(__koral_lower_ranges) / sizeof(__koral_lower_ranges[0]));
}

/* ---- Unicode character properties
   Generated once from Python unicodedata 13.0.0 plus the
   Unicode White_Space property list. Each row is an inclusive
   code-point range with the same property bitmask.
   This is the runtime source for all Koral Unicode classification: it
   requires no platform C locale or C library Unicode database. ---- */
#define KORAL_RUNE_PROP_LETTER (1u << 0)
#define KORAL_RUNE_PROP_MARK (1u << 1)
#define KORAL_RUNE_PROP_NUMBER (1u << 2)
#define KORAL_RUNE_PROP_PUNCTUATION (1u << 3)
#define KORAL_RUNE_PROP_SYMBOL (1u << 4)
#define KORAL_RUNE_PROP_SEPARATOR (1u << 5)
#define KORAL_RUNE_PROP_TITLECASE (1u << 6)
#define KORAL_RUNE_PROP_UPPER (1u << 7)
#define KORAL_RUNE_PROP_LOWER (1u << 8)
#define KORAL_RUNE_PROP_CASED (1u << 9)
#define KORAL_RUNE_PROP_PRINTABLE (1u << 10)
#define KORAL_RUNE_PROP_WHITESPACE (1u << 11)

static const uint32_t koral_rune_property_ranges[][3] = {
    {0x0009u, 0x000Du, 0x0800u},
    {0x0020u, 0x0020u, 0x0C20u},
    {0x0021u, 0x0023u, 0x0408u},
    {0x0024u, 0x0024u, 0x0410u},
    {0x0025u, 0x002Au, 0x0408u},
    {0x002Bu, 0x002Bu, 0x0410u},
    {0x002Cu, 0x002Fu, 0x0408u},
    {0x0030u, 0x0039u, 0x0404u},
    {0x003Au, 0x003Bu, 0x0408u},
    {0x003Cu, 0x003Eu, 0x0410u},
    {0x003Fu, 0x0040u, 0x0408u},
    {0x0041u, 0x005Au, 0x0681u},
    {0x005Bu, 0x005Du, 0x0408u},
    {0x005Eu, 0x005Eu, 0x0410u},
    {0x005Fu, 0x005Fu, 0x0408u},
    {0x0060u, 0x0060u, 0x0410u},
    {0x0061u, 0x007Au, 0x0701u},
    {0x007Bu, 0x007Bu, 0x0408u},
    {0x007Cu, 0x007Cu, 0x0410u},
    {0x007Du, 0x007Du, 0x0408u},
    {0x007Eu, 0x007Eu, 0x0410u},
    {0x0085u, 0x0085u, 0x0800u},
    {0x00A0u, 0x00A0u, 0x0820u},
    {0x00A1u, 0x00A1u, 0x0408u},
    {0x00A2u, 0x00A6u, 0x0410u},
    {0x00A7u, 0x00A7u, 0x0408u},
    {0x00A8u, 0x00A9u, 0x0410u},
    {0x00AAu, 0x00AAu, 0x0701u},
    {0x00ABu, 0x00ABu, 0x0408u},
    {0x00ACu, 0x00ACu, 0x0410u},
    {0x00AEu, 0x00B1u, 0x0410u},
    {0x00B2u, 0x00B3u, 0x0404u},
    {0x00B4u, 0x00B4u, 0x0410u},
    {0x00B5u, 0x00B5u, 0x0701u},
    {0x00B6u, 0x00B7u, 0x0408u},
    {0x00B8u, 0x00B8u, 0x0410u},
    {0x00B9u, 0x00B9u, 0x0404u},
    {0x00BAu, 0x00BAu, 0x0701u},
    {0x00BBu, 0x00BBu, 0x0408u},
    {0x00BCu, 0x00BEu, 0x0404u},
    {0x00BFu, 0x00BFu, 0x0408u},
    {0x00C0u, 0x00D6u, 0x0681u},
    {0x00D7u, 0x00D7u, 0x0410u},
    {0x00D8u, 0x00DEu, 0x0681u},
    {0x00DFu, 0x00F6u, 0x0701u},
    {0x00F7u, 0x00F7u, 0x0410u},
    {0x00F8u, 0x00FFu, 0x0701u},
    {0x0100u, 0x0100u, 0x0681u},
    {0x0101u, 0x0101u, 0x0701u},
    {0x0102u, 0x0102u, 0x0681u},
    {0x0103u, 0x0103u, 0x0701u},
    {0x0104u, 0x0104u, 0x0681u},
    {0x0105u, 0x0105u, 0x0701u},
    {0x0106u, 0x0106u, 0x0681u},
    {0x0107u, 0x0107u, 0x0701u},
    {0x0108u, 0x0108u, 0x0681u},
    {0x0109u, 0x0109u, 0x0701u},
    {0x010Au, 0x010Au, 0x0681u},
    {0x010Bu, 0x010Bu, 0x0701u},
    {0x010Cu, 0x010Cu, 0x0681u},
    {0x010Du, 0x010Du, 0x0701u},
    {0x010Eu, 0x010Eu, 0x0681u},
    {0x010Fu, 0x010Fu, 0x0701u},
    {0x0110u, 0x0110u, 0x0681u},
    {0x0111u, 0x0111u, 0x0701u},
    {0x0112u, 0x0112u, 0x0681u},
    {0x0113u, 0x0113u, 0x0701u},
    {0x0114u, 0x0114u, 0x0681u},
    {0x0115u, 0x0115u, 0x0701u},
    {0x0116u, 0x0116u, 0x0681u},
    {0x0117u, 0x0117u, 0x0701u},
    {0x0118u, 0x0118u, 0x0681u},
    {0x0119u, 0x0119u, 0x0701u},
    {0x011Au, 0x011Au, 0x0681u},
    {0x011Bu, 0x011Bu, 0x0701u},
    {0x011Cu, 0x011Cu, 0x0681u},
    {0x011Du, 0x011Du, 0x0701u},
    {0x011Eu, 0x011Eu, 0x0681u},
    {0x011Fu, 0x011Fu, 0x0701u},
    {0x0120u, 0x0120u, 0x0681u},
    {0x0121u, 0x0121u, 0x0701u},
    {0x0122u, 0x0122u, 0x0681u},
    {0x0123u, 0x0123u, 0x0701u},
    {0x0124u, 0x0124u, 0x0681u},
    {0x0125u, 0x0125u, 0x0701u},
    {0x0126u, 0x0126u, 0x0681u},
    {0x0127u, 0x0127u, 0x0701u},
    {0x0128u, 0x0128u, 0x0681u},
    {0x0129u, 0x0129u, 0x0701u},
    {0x012Au, 0x012Au, 0x0681u},
    {0x012Bu, 0x012Bu, 0x0701u},
    {0x012Cu, 0x012Cu, 0x0681u},
    {0x012Du, 0x012Du, 0x0701u},
    {0x012Eu, 0x012Eu, 0x0681u},
    {0x012Fu, 0x012Fu, 0x0701u},
    {0x0130u, 0x0130u, 0x0681u},
    {0x0131u, 0x0131u, 0x0701u},
    {0x0132u, 0x0132u, 0x0681u},
    {0x0133u, 0x0133u, 0x0701u},
    {0x0134u, 0x0134u, 0x0681u},
    {0x0135u, 0x0135u, 0x0701u},
    {0x0136u, 0x0136u, 0x0681u},
    {0x0137u, 0x0138u, 0x0701u},
    {0x0139u, 0x0139u, 0x0681u},
    {0x013Au, 0x013Au, 0x0701u},
    {0x013Bu, 0x013Bu, 0x0681u},
    {0x013Cu, 0x013Cu, 0x0701u},
    {0x013Du, 0x013Du, 0x0681u},
    {0x013Eu, 0x013Eu, 0x0701u},
    {0x013Fu, 0x013Fu, 0x0681u},
    {0x0140u, 0x0140u, 0x0701u},
    {0x0141u, 0x0141u, 0x0681u},
    {0x0142u, 0x0142u, 0x0701u},
    {0x0143u, 0x0143u, 0x0681u},
    {0x0144u, 0x0144u, 0x0701u},
    {0x0145u, 0x0145u, 0x0681u},
    {0x0146u, 0x0146u, 0x0701u},
    {0x0147u, 0x0147u, 0x0681u},
    {0x0148u, 0x0149u, 0x0701u},
    {0x014Au, 0x014Au, 0x0681u},
    {0x014Bu, 0x014Bu, 0x0701u},
    {0x014Cu, 0x014Cu, 0x0681u},
    {0x014Du, 0x014Du, 0x0701u},
    {0x014Eu, 0x014Eu, 0x0681u},
    {0x014Fu, 0x014Fu, 0x0701u},
    {0x0150u, 0x0150u, 0x0681u},
    {0x0151u, 0x0151u, 0x0701u},
    {0x0152u, 0x0152u, 0x0681u},
    {0x0153u, 0x0153u, 0x0701u},
    {0x0154u, 0x0154u, 0x0681u},
    {0x0155u, 0x0155u, 0x0701u},
    {0x0156u, 0x0156u, 0x0681u},
    {0x0157u, 0x0157u, 0x0701u},
    {0x0158u, 0x0158u, 0x0681u},
    {0x0159u, 0x0159u, 0x0701u},
    {0x015Au, 0x015Au, 0x0681u},
    {0x015Bu, 0x015Bu, 0x0701u},
    {0x015Cu, 0x015Cu, 0x0681u},
    {0x015Du, 0x015Du, 0x0701u},
    {0x015Eu, 0x015Eu, 0x0681u},
    {0x015Fu, 0x015Fu, 0x0701u},
    {0x0160u, 0x0160u, 0x0681u},
    {0x0161u, 0x0161u, 0x0701u},
    {0x0162u, 0x0162u, 0x0681u},
    {0x0163u, 0x0163u, 0x0701u},
    {0x0164u, 0x0164u, 0x0681u},
    {0x0165u, 0x0165u, 0x0701u},
    {0x0166u, 0x0166u, 0x0681u},
    {0x0167u, 0x0167u, 0x0701u},
    {0x0168u, 0x0168u, 0x0681u},
    {0x0169u, 0x0169u, 0x0701u},
    {0x016Au, 0x016Au, 0x0681u},
    {0x016Bu, 0x016Bu, 0x0701u},
    {0x016Cu, 0x016Cu, 0x0681u},
    {0x016Du, 0x016Du, 0x0701u},
    {0x016Eu, 0x016Eu, 0x0681u},
    {0x016Fu, 0x016Fu, 0x0701u},
    {0x0170u, 0x0170u, 0x0681u},
    {0x0171u, 0x0171u, 0x0701u},
    {0x0172u, 0x0172u, 0x0681u},
    {0x0173u, 0x0173u, 0x0701u},
    {0x0174u, 0x0174u, 0x0681u},
    {0x0175u, 0x0175u, 0x0701u},
    {0x0176u, 0x0176u, 0x0681u},
    {0x0177u, 0x0177u, 0x0701u},
    {0x0178u, 0x0179u, 0x0681u},
    {0x017Au, 0x017Au, 0x0701u},
    {0x017Bu, 0x017Bu, 0x0681u},
    {0x017Cu, 0x017Cu, 0x0701u},
    {0x017Du, 0x017Du, 0x0681u},
    {0x017Eu, 0x0180u, 0x0701u},
    {0x0181u, 0x0182u, 0x0681u},
    {0x0183u, 0x0183u, 0x0701u},
    {0x0184u, 0x0184u, 0x0681u},
    {0x0185u, 0x0185u, 0x0701u},
    {0x0186u, 0x0187u, 0x0681u},
    {0x0188u, 0x0188u, 0x0701u},
    {0x0189u, 0x018Bu, 0x0681u},
    {0x018Cu, 0x018Du, 0x0701u},
    {0x018Eu, 0x0191u, 0x0681u},
    {0x0192u, 0x0192u, 0x0701u},
    {0x0193u, 0x0194u, 0x0681u},
    {0x0195u, 0x0195u, 0x0701u},
    {0x0196u, 0x0198u, 0x0681u},
    {0x0199u, 0x019Bu, 0x0701u},
    {0x019Cu, 0x019Du, 0x0681u},
    {0x019Eu, 0x019Eu, 0x0701u},
    {0x019Fu, 0x01A0u, 0x0681u},
    {0x01A1u, 0x01A1u, 0x0701u},
    {0x01A2u, 0x01A2u, 0x0681u},
    {0x01A3u, 0x01A3u, 0x0701u},
    {0x01A4u, 0x01A4u, 0x0681u},
    {0x01A5u, 0x01A5u, 0x0701u},
    {0x01A6u, 0x01A7u, 0x0681u},
    {0x01A8u, 0x01A8u, 0x0701u},
    {0x01A9u, 0x01A9u, 0x0681u},
    {0x01AAu, 0x01ABu, 0x0701u},
    {0x01ACu, 0x01ACu, 0x0681u},
    {0x01ADu, 0x01ADu, 0x0701u},
    {0x01AEu, 0x01AFu, 0x0681u},
    {0x01B0u, 0x01B0u, 0x0701u},
    {0x01B1u, 0x01B3u, 0x0681u},
    {0x01B4u, 0x01B4u, 0x0701u},
    {0x01B5u, 0x01B5u, 0x0681u},
    {0x01B6u, 0x01B6u, 0x0701u},
    {0x01B7u, 0x01B8u, 0x0681u},
    {0x01B9u, 0x01BAu, 0x0701u},
    {0x01BBu, 0x01BBu, 0x0401u},
    {0x01BCu, 0x01BCu, 0x0681u},
    {0x01BDu, 0x01BFu, 0x0701u},
    {0x01C0u, 0x01C3u, 0x0401u},
    {0x01C4u, 0x01C4u, 0x0681u},
    {0x01C5u, 0x01C5u, 0x0641u},
    {0x01C6u, 0x01C6u, 0x0701u},
    {0x01C7u, 0x01C7u, 0x0681u},
    {0x01C8u, 0x01C8u, 0x0641u},
    {0x01C9u, 0x01C9u, 0x0701u},
    {0x01CAu, 0x01CAu, 0x0681u},
    {0x01CBu, 0x01CBu, 0x0641u},
    {0x01CCu, 0x01CCu, 0x0701u},
    {0x01CDu, 0x01CDu, 0x0681u},
    {0x01CEu, 0x01CEu, 0x0701u},
    {0x01CFu, 0x01CFu, 0x0681u},
    {0x01D0u, 0x01D0u, 0x0701u},
    {0x01D1u, 0x01D1u, 0x0681u},
    {0x01D2u, 0x01D2u, 0x0701u},
    {0x01D3u, 0x01D3u, 0x0681u},
    {0x01D4u, 0x01D4u, 0x0701u},
    {0x01D5u, 0x01D5u, 0x0681u},
    {0x01D6u, 0x01D6u, 0x0701u},
    {0x01D7u, 0x01D7u, 0x0681u},
    {0x01D8u, 0x01D8u, 0x0701u},
    {0x01D9u, 0x01D9u, 0x0681u},
    {0x01DAu, 0x01DAu, 0x0701u},
    {0x01DBu, 0x01DBu, 0x0681u},
    {0x01DCu, 0x01DDu, 0x0701u},
    {0x01DEu, 0x01DEu, 0x0681u},
    {0x01DFu, 0x01DFu, 0x0701u},
    {0x01E0u, 0x01E0u, 0x0681u},
    {0x01E1u, 0x01E1u, 0x0701u},
    {0x01E2u, 0x01E2u, 0x0681u},
    {0x01E3u, 0x01E3u, 0x0701u},
    {0x01E4u, 0x01E4u, 0x0681u},
    {0x01E5u, 0x01E5u, 0x0701u},
    {0x01E6u, 0x01E6u, 0x0681u},
    {0x01E7u, 0x01E7u, 0x0701u},
    {0x01E8u, 0x01E8u, 0x0681u},
    {0x01E9u, 0x01E9u, 0x0701u},
    {0x01EAu, 0x01EAu, 0x0681u},
    {0x01EBu, 0x01EBu, 0x0701u},
    {0x01ECu, 0x01ECu, 0x0681u},
    {0x01EDu, 0x01EDu, 0x0701u},
    {0x01EEu, 0x01EEu, 0x0681u},
    {0x01EFu, 0x01F0u, 0x0701u},
    {0x01F1u, 0x01F1u, 0x0681u},
    {0x01F2u, 0x01F2u, 0x0641u},
    {0x01F3u, 0x01F3u, 0x0701u},
    {0x01F4u, 0x01F4u, 0x0681u},
    {0x01F5u, 0x01F5u, 0x0701u},
    {0x01F6u, 0x01F8u, 0x0681u},
    {0x01F9u, 0x01F9u, 0x0701u},
    {0x01FAu, 0x01FAu, 0x0681u},
    {0x01FBu, 0x01FBu, 0x0701u},
    {0x01FCu, 0x01FCu, 0x0681u},
    {0x01FDu, 0x01FDu, 0x0701u},
    {0x01FEu, 0x01FEu, 0x0681u},
    {0x01FFu, 0x01FFu, 0x0701u},
    {0x0200u, 0x0200u, 0x0681u},
    {0x0201u, 0x0201u, 0x0701u},
    {0x0202u, 0x0202u, 0x0681u},
    {0x0203u, 0x0203u, 0x0701u},
    {0x0204u, 0x0204u, 0x0681u},
    {0x0205u, 0x0205u, 0x0701u},
    {0x0206u, 0x0206u, 0x0681u},
    {0x0207u, 0x0207u, 0x0701u},
    {0x0208u, 0x0208u, 0x0681u},
    {0x0209u, 0x0209u, 0x0701u},
    {0x020Au, 0x020Au, 0x0681u},
    {0x020Bu, 0x020Bu, 0x0701u},
    {0x020Cu, 0x020Cu, 0x0681u},
    {0x020Du, 0x020Du, 0x0701u},
    {0x020Eu, 0x020Eu, 0x0681u},
    {0x020Fu, 0x020Fu, 0x0701u},
    {0x0210u, 0x0210u, 0x0681u},
    {0x0211u, 0x0211u, 0x0701u},
    {0x0212u, 0x0212u, 0x0681u},
    {0x0213u, 0x0213u, 0x0701u},
    {0x0214u, 0x0214u, 0x0681u},
    {0x0215u, 0x0215u, 0x0701u},
    {0x0216u, 0x0216u, 0x0681u},
    {0x0217u, 0x0217u, 0x0701u},
    {0x0218u, 0x0218u, 0x0681u},
    {0x0219u, 0x0219u, 0x0701u},
    {0x021Au, 0x021Au, 0x0681u},
    {0x021Bu, 0x021Bu, 0x0701u},
    {0x021Cu, 0x021Cu, 0x0681u},
    {0x021Du, 0x021Du, 0x0701u},
    {0x021Eu, 0x021Eu, 0x0681u},
    {0x021Fu, 0x021Fu, 0x0701u},
    {0x0220u, 0x0220u, 0x0681u},
    {0x0221u, 0x0221u, 0x0701u},
    {0x0222u, 0x0222u, 0x0681u},
    {0x0223u, 0x0223u, 0x0701u},
    {0x0224u, 0x0224u, 0x0681u},
    {0x0225u, 0x0225u, 0x0701u},
    {0x0226u, 0x0226u, 0x0681u},
    {0x0227u, 0x0227u, 0x0701u},
    {0x0228u, 0x0228u, 0x0681u},
    {0x0229u, 0x0229u, 0x0701u},
    {0x022Au, 0x022Au, 0x0681u},
    {0x022Bu, 0x022Bu, 0x0701u},
    {0x022Cu, 0x022Cu, 0x0681u},
    {0x022Du, 0x022Du, 0x0701u},
    {0x022Eu, 0x022Eu, 0x0681u},
    {0x022Fu, 0x022Fu, 0x0701u},
    {0x0230u, 0x0230u, 0x0681u},
    {0x0231u, 0x0231u, 0x0701u},
    {0x0232u, 0x0232u, 0x0681u},
    {0x0233u, 0x0239u, 0x0701u},
    {0x023Au, 0x023Bu, 0x0681u},
    {0x023Cu, 0x023Cu, 0x0701u},
    {0x023Du, 0x023Eu, 0x0681u},
    {0x023Fu, 0x0240u, 0x0701u},
    {0x0241u, 0x0241u, 0x0681u},
    {0x0242u, 0x0242u, 0x0701u},
    {0x0243u, 0x0246u, 0x0681u},
    {0x0247u, 0x0247u, 0x0701u},
    {0x0248u, 0x0248u, 0x0681u},
    {0x0249u, 0x0249u, 0x0701u},
    {0x024Au, 0x024Au, 0x0681u},
    {0x024Bu, 0x024Bu, 0x0701u},
    {0x024Cu, 0x024Cu, 0x0681u},
    {0x024Du, 0x024Du, 0x0701u},
    {0x024Eu, 0x024Eu, 0x0681u},
    {0x024Fu, 0x0293u, 0x0701u},
    {0x0294u, 0x0294u, 0x0401u},
    {0x0295u, 0x02B8u, 0x0701u},
    {0x02B9u, 0x02BFu, 0x0401u},
    {0x02C0u, 0x02C1u, 0x0701u},
    {0x02C2u, 0x02C5u, 0x0410u},
    {0x02C6u, 0x02D1u, 0x0401u},
    {0x02D2u, 0x02DFu, 0x0410u},
    {0x02E0u, 0x02E4u, 0x0701u},
    {0x02E5u, 0x02EBu, 0x0410u},
    {0x02ECu, 0x02ECu, 0x0401u},
    {0x02EDu, 0x02EDu, 0x0410u},
    {0x02EEu, 0x02EEu, 0x0401u},
    {0x02EFu, 0x02FFu, 0x0410u},
    {0x0300u, 0x0344u, 0x0402u},
    {0x0345u, 0x0345u, 0x0702u},
    {0x0346u, 0x036Fu, 0x0402u},
    {0x0370u, 0x0370u, 0x0681u},
    {0x0371u, 0x0371u, 0x0701u},
    {0x0372u, 0x0372u, 0x0681u},
    {0x0373u, 0x0373u, 0x0701u},
    {0x0374u, 0x0374u, 0x0401u},
    {0x0375u, 0x0375u, 0x0410u},
    {0x0376u, 0x0376u, 0x0681u},
    {0x0377u, 0x0377u, 0x0701u},
    {0x037Au, 0x037Du, 0x0701u},
    {0x037Eu, 0x037Eu, 0x0408u},
    {0x037Fu, 0x037Fu, 0x0681u},
    {0x0384u, 0x0385u, 0x0410u},
    {0x0386u, 0x0386u, 0x0681u},
    {0x0387u, 0x0387u, 0x0408u},
    {0x0388u, 0x038Au, 0x0681u},
    {0x038Cu, 0x038Cu, 0x0681u},
    {0x038Eu, 0x038Fu, 0x0681u},
    {0x0390u, 0x0390u, 0x0701u},
    {0x0391u, 0x03A1u, 0x0681u},
    {0x03A3u, 0x03ABu, 0x0681u},
    {0x03ACu, 0x03CEu, 0x0701u},
    {0x03CFu, 0x03CFu, 0x0681u},
    {0x03D0u, 0x03D1u, 0x0701u},
    {0x03D2u, 0x03D4u, 0x0681u},
    {0x03D5u, 0x03D7u, 0x0701u},
    {0x03D8u, 0x03D8u, 0x0681u},
    {0x03D9u, 0x03D9u, 0x0701u},
    {0x03DAu, 0x03DAu, 0x0681u},
    {0x03DBu, 0x03DBu, 0x0701u},
    {0x03DCu, 0x03DCu, 0x0681u},
    {0x03DDu, 0x03DDu, 0x0701u},
    {0x03DEu, 0x03DEu, 0x0681u},
    {0x03DFu, 0x03DFu, 0x0701u},
    {0x03E0u, 0x03E0u, 0x0681u},
    {0x03E1u, 0x03E1u, 0x0701u},
    {0x03E2u, 0x03E2u, 0x0681u},
    {0x03E3u, 0x03E3u, 0x0701u},
    {0x03E4u, 0x03E4u, 0x0681u},
    {0x03E5u, 0x03E5u, 0x0701u},
    {0x03E6u, 0x03E6u, 0x0681u},
    {0x03E7u, 0x03E7u, 0x0701u},
    {0x03E8u, 0x03E8u, 0x0681u},
    {0x03E9u, 0x03E9u, 0x0701u},
    {0x03EAu, 0x03EAu, 0x0681u},
    {0x03EBu, 0x03EBu, 0x0701u},
    {0x03ECu, 0x03ECu, 0x0681u},
    {0x03EDu, 0x03EDu, 0x0701u},
    {0x03EEu, 0x03EEu, 0x0681u},
    {0x03EFu, 0x03F3u, 0x0701u},
    {0x03F4u, 0x03F4u, 0x0681u},
    {0x03F5u, 0x03F5u, 0x0701u},
    {0x03F6u, 0x03F6u, 0x0410u},
    {0x03F7u, 0x03F7u, 0x0681u},
    {0x03F8u, 0x03F8u, 0x0701u},
    {0x03F9u, 0x03FAu, 0x0681u},
    {0x03FBu, 0x03FCu, 0x0701u},
    {0x03FDu, 0x042Fu, 0x0681u},
    {0x0430u, 0x045Fu, 0x0701u},
    {0x0460u, 0x0460u, 0x0681u},
    {0x0461u, 0x0461u, 0x0701u},
    {0x0462u, 0x0462u, 0x0681u},
    {0x0463u, 0x0463u, 0x0701u},
    {0x0464u, 0x0464u, 0x0681u},
    {0x0465u, 0x0465u, 0x0701u},
    {0x0466u, 0x0466u, 0x0681u},
    {0x0467u, 0x0467u, 0x0701u},
    {0x0468u, 0x0468u, 0x0681u},
    {0x0469u, 0x0469u, 0x0701u},
    {0x046Au, 0x046Au, 0x0681u},
    {0x046Bu, 0x046Bu, 0x0701u},
    {0x046Cu, 0x046Cu, 0x0681u},
    {0x046Du, 0x046Du, 0x0701u},
    {0x046Eu, 0x046Eu, 0x0681u},
    {0x046Fu, 0x046Fu, 0x0701u},
    {0x0470u, 0x0470u, 0x0681u},
    {0x0471u, 0x0471u, 0x0701u},
    {0x0472u, 0x0472u, 0x0681u},
    {0x0473u, 0x0473u, 0x0701u},
    {0x0474u, 0x0474u, 0x0681u},
    {0x0475u, 0x0475u, 0x0701u},
    {0x0476u, 0x0476u, 0x0681u},
    {0x0477u, 0x0477u, 0x0701u},
    {0x0478u, 0x0478u, 0x0681u},
    {0x0479u, 0x0479u, 0x0701u},
    {0x047Au, 0x047Au, 0x0681u},
    {0x047Bu, 0x047Bu, 0x0701u},
    {0x047Cu, 0x047Cu, 0x0681u},
    {0x047Du, 0x047Du, 0x0701u},
    {0x047Eu, 0x047Eu, 0x0681u},
    {0x047Fu, 0x047Fu, 0x0701u},
    {0x0480u, 0x0480u, 0x0681u},
    {0x0481u, 0x0481u, 0x0701u},
    {0x0482u, 0x0482u, 0x0410u},
    {0x0483u, 0x0489u, 0x0402u},
    {0x048Au, 0x048Au, 0x0681u},
    {0x048Bu, 0x048Bu, 0x0701u},
    {0x048Cu, 0x048Cu, 0x0681u},
    {0x048Du, 0x048Du, 0x0701u},
    {0x048Eu, 0x048Eu, 0x0681u},
    {0x048Fu, 0x048Fu, 0x0701u},
    {0x0490u, 0x0490u, 0x0681u},
    {0x0491u, 0x0491u, 0x0701u},
    {0x0492u, 0x0492u, 0x0681u},
    {0x0493u, 0x0493u, 0x0701u},
    {0x0494u, 0x0494u, 0x0681u},
    {0x0495u, 0x0495u, 0x0701u},
    {0x0496u, 0x0496u, 0x0681u},
    {0x0497u, 0x0497u, 0x0701u},
    {0x0498u, 0x0498u, 0x0681u},
    {0x0499u, 0x0499u, 0x0701u},
    {0x049Au, 0x049Au, 0x0681u},
    {0x049Bu, 0x049Bu, 0x0701u},
    {0x049Cu, 0x049Cu, 0x0681u},
    {0x049Du, 0x049Du, 0x0701u},
    {0x049Eu, 0x049Eu, 0x0681u},
    {0x049Fu, 0x049Fu, 0x0701u},
    {0x04A0u, 0x04A0u, 0x0681u},
    {0x04A1u, 0x04A1u, 0x0701u},
    {0x04A2u, 0x04A2u, 0x0681u},
    {0x04A3u, 0x04A3u, 0x0701u},
    {0x04A4u, 0x04A4u, 0x0681u},
    {0x04A5u, 0x04A5u, 0x0701u},
    {0x04A6u, 0x04A6u, 0x0681u},
    {0x04A7u, 0x04A7u, 0x0701u},
    {0x04A8u, 0x04A8u, 0x0681u},
    {0x04A9u, 0x04A9u, 0x0701u},
    {0x04AAu, 0x04AAu, 0x0681u},
    {0x04ABu, 0x04ABu, 0x0701u},
    {0x04ACu, 0x04ACu, 0x0681u},
    {0x04ADu, 0x04ADu, 0x0701u},
    {0x04AEu, 0x04AEu, 0x0681u},
    {0x04AFu, 0x04AFu, 0x0701u},
    {0x04B0u, 0x04B0u, 0x0681u},
    {0x04B1u, 0x04B1u, 0x0701u},
    {0x04B2u, 0x04B2u, 0x0681u},
    {0x04B3u, 0x04B3u, 0x0701u},
    {0x04B4u, 0x04B4u, 0x0681u},
    {0x04B5u, 0x04B5u, 0x0701u},
    {0x04B6u, 0x04B6u, 0x0681u},
    {0x04B7u, 0x04B7u, 0x0701u},
    {0x04B8u, 0x04B8u, 0x0681u},
    {0x04B9u, 0x04B9u, 0x0701u},
    {0x04BAu, 0x04BAu, 0x0681u},
    {0x04BBu, 0x04BBu, 0x0701u},
    {0x04BCu, 0x04BCu, 0x0681u},
    {0x04BDu, 0x04BDu, 0x0701u},
    {0x04BEu, 0x04BEu, 0x0681u},
    {0x04BFu, 0x04BFu, 0x0701u},
    {0x04C0u, 0x04C1u, 0x0681u},
    {0x04C2u, 0x04C2u, 0x0701u},
    {0x04C3u, 0x04C3u, 0x0681u},
    {0x04C4u, 0x04C4u, 0x0701u},
    {0x04C5u, 0x04C5u, 0x0681u},
    {0x04C6u, 0x04C6u, 0x0701u},
    {0x04C7u, 0x04C7u, 0x0681u},
    {0x04C8u, 0x04C8u, 0x0701u},
    {0x04C9u, 0x04C9u, 0x0681u},
    {0x04CAu, 0x04CAu, 0x0701u},
    {0x04CBu, 0x04CBu, 0x0681u},
    {0x04CCu, 0x04CCu, 0x0701u},
    {0x04CDu, 0x04CDu, 0x0681u},
    {0x04CEu, 0x04CFu, 0x0701u},
    {0x04D0u, 0x04D0u, 0x0681u},
    {0x04D1u, 0x04D1u, 0x0701u},
    {0x04D2u, 0x04D2u, 0x0681u},
    {0x04D3u, 0x04D3u, 0x0701u},
    {0x04D4u, 0x04D4u, 0x0681u},
    {0x04D5u, 0x04D5u, 0x0701u},
    {0x04D6u, 0x04D6u, 0x0681u},
    {0x04D7u, 0x04D7u, 0x0701u},
    {0x04D8u, 0x04D8u, 0x0681u},
    {0x04D9u, 0x04D9u, 0x0701u},
    {0x04DAu, 0x04DAu, 0x0681u},
    {0x04DBu, 0x04DBu, 0x0701u},
    {0x04DCu, 0x04DCu, 0x0681u},
    {0x04DDu, 0x04DDu, 0x0701u},
    {0x04DEu, 0x04DEu, 0x0681u},
    {0x04DFu, 0x04DFu, 0x0701u},
    {0x04E0u, 0x04E0u, 0x0681u},
    {0x04E1u, 0x04E1u, 0x0701u},
    {0x04E2u, 0x04E2u, 0x0681u},
    {0x04E3u, 0x04E3u, 0x0701u},
    {0x04E4u, 0x04E4u, 0x0681u},
    {0x04E5u, 0x04E5u, 0x0701u},
    {0x04E6u, 0x04E6u, 0x0681u},
    {0x04E7u, 0x04E7u, 0x0701u},
    {0x04E8u, 0x04E8u, 0x0681u},
    {0x04E9u, 0x04E9u, 0x0701u},
    {0x04EAu, 0x04EAu, 0x0681u},
    {0x04EBu, 0x04EBu, 0x0701u},
    {0x04ECu, 0x04ECu, 0x0681u},
    {0x04EDu, 0x04EDu, 0x0701u},
    {0x04EEu, 0x04EEu, 0x0681u},
    {0x04EFu, 0x04EFu, 0x0701u},
    {0x04F0u, 0x04F0u, 0x0681u},
    {0x04F1u, 0x04F1u, 0x0701u},
    {0x04F2u, 0x04F2u, 0x0681u},
    {0x04F3u, 0x04F3u, 0x0701u},
    {0x04F4u, 0x04F4u, 0x0681u},
    {0x04F5u, 0x04F5u, 0x0701u},
    {0x04F6u, 0x04F6u, 0x0681u},
    {0x04F7u, 0x04F7u, 0x0701u},
    {0x04F8u, 0x04F8u, 0x0681u},
    {0x04F9u, 0x04F9u, 0x0701u},
    {0x04FAu, 0x04FAu, 0x0681u},
    {0x04FBu, 0x04FBu, 0x0701u},
    {0x04FCu, 0x04FCu, 0x0681u},
    {0x04FDu, 0x04FDu, 0x0701u},
    {0x04FEu, 0x04FEu, 0x0681u},
    {0x04FFu, 0x04FFu, 0x0701u},
    {0x0500u, 0x0500u, 0x0681u},
    {0x0501u, 0x0501u, 0x0701u},
    {0x0502u, 0x0502u, 0x0681u},
    {0x0503u, 0x0503u, 0x0701u},
    {0x0504u, 0x0504u, 0x0681u},
    {0x0505u, 0x0505u, 0x0701u},
    {0x0506u, 0x0506u, 0x0681u},
    {0x0507u, 0x0507u, 0x0701u},
    {0x0508u, 0x0508u, 0x0681u},
    {0x0509u, 0x0509u, 0x0701u},
    {0x050Au, 0x050Au, 0x0681u},
    {0x050Bu, 0x050Bu, 0x0701u},
    {0x050Cu, 0x050Cu, 0x0681u},
    {0x050Du, 0x050Du, 0x0701u},
    {0x050Eu, 0x050Eu, 0x0681u},
    {0x050Fu, 0x050Fu, 0x0701u},
    {0x0510u, 0x0510u, 0x0681u},
    {0x0511u, 0x0511u, 0x0701u},
    {0x0512u, 0x0512u, 0x0681u},
    {0x0513u, 0x0513u, 0x0701u},
    {0x0514u, 0x0514u, 0x0681u},
    {0x0515u, 0x0515u, 0x0701u},
    {0x0516u, 0x0516u, 0x0681u},
    {0x0517u, 0x0517u, 0x0701u},
    {0x0518u, 0x0518u, 0x0681u},
    {0x0519u, 0x0519u, 0x0701u},
    {0x051Au, 0x051Au, 0x0681u},
    {0x051Bu, 0x051Bu, 0x0701u},
    {0x051Cu, 0x051Cu, 0x0681u},
    {0x051Du, 0x051Du, 0x0701u},
    {0x051Eu, 0x051Eu, 0x0681u},
    {0x051Fu, 0x051Fu, 0x0701u},
    {0x0520u, 0x0520u, 0x0681u},
    {0x0521u, 0x0521u, 0x0701u},
    {0x0522u, 0x0522u, 0x0681u},
    {0x0523u, 0x0523u, 0x0701u},
    {0x0524u, 0x0524u, 0x0681u},
    {0x0525u, 0x0525u, 0x0701u},
    {0x0526u, 0x0526u, 0x0681u},
    {0x0527u, 0x0527u, 0x0701u},
    {0x0528u, 0x0528u, 0x0681u},
    {0x0529u, 0x0529u, 0x0701u},
    {0x052Au, 0x052Au, 0x0681u},
    {0x052Bu, 0x052Bu, 0x0701u},
    {0x052Cu, 0x052Cu, 0x0681u},
    {0x052Du, 0x052Du, 0x0701u},
    {0x052Eu, 0x052Eu, 0x0681u},
    {0x052Fu, 0x052Fu, 0x0701u},
    {0x0531u, 0x0556u, 0x0681u},
    {0x0559u, 0x0559u, 0x0401u},
    {0x055Au, 0x055Fu, 0x0408u},
    {0x0560u, 0x0588u, 0x0701u},
    {0x0589u, 0x058Au, 0x0408u},
    {0x058Du, 0x058Fu, 0x0410u},
    {0x0591u, 0x05BDu, 0x0402u},
    {0x05BEu, 0x05BEu, 0x0408u},
    {0x05BFu, 0x05BFu, 0x0402u},
    {0x05C0u, 0x05C0u, 0x0408u},
    {0x05C1u, 0x05C2u, 0x0402u},
    {0x05C3u, 0x05C3u, 0x0408u},
    {0x05C4u, 0x05C5u, 0x0402u},
    {0x05C6u, 0x05C6u, 0x0408u},
    {0x05C7u, 0x05C7u, 0x0402u},
    {0x05D0u, 0x05EAu, 0x0401u},
    {0x05EFu, 0x05F2u, 0x0401u},
    {0x05F3u, 0x05F4u, 0x0408u},
    {0x0606u, 0x0608u, 0x0410u},
    {0x0609u, 0x060Au, 0x0408u},
    {0x060Bu, 0x060Bu, 0x0410u},
    {0x060Cu, 0x060Du, 0x0408u},
    {0x060Eu, 0x060Fu, 0x0410u},
    {0x0610u, 0x061Au, 0x0402u},
    {0x061Bu, 0x061Bu, 0x0408u},
    {0x061Eu, 0x061Fu, 0x0408u},
    {0x0620u, 0x064Au, 0x0401u},
    {0x064Bu, 0x065Fu, 0x0402u},
    {0x0660u, 0x0669u, 0x0404u},
    {0x066Au, 0x066Du, 0x0408u},
    {0x066Eu, 0x066Fu, 0x0401u},
    {0x0670u, 0x0670u, 0x0402u},
    {0x0671u, 0x06D3u, 0x0401u},
    {0x06D4u, 0x06D4u, 0x0408u},
    {0x06D5u, 0x06D5u, 0x0401u},
    {0x06D6u, 0x06DCu, 0x0402u},
    {0x06DEu, 0x06DEu, 0x0410u},
    {0x06DFu, 0x06E4u, 0x0402u},
    {0x06E5u, 0x06E6u, 0x0401u},
    {0x06E7u, 0x06E8u, 0x0402u},
    {0x06E9u, 0x06E9u, 0x0410u},
    {0x06EAu, 0x06EDu, 0x0402u},
    {0x06EEu, 0x06EFu, 0x0401u},
    {0x06F0u, 0x06F9u, 0x0404u},
    {0x06FAu, 0x06FCu, 0x0401u},
    {0x06FDu, 0x06FEu, 0x0410u},
    {0x06FFu, 0x06FFu, 0x0401u},
    {0x0700u, 0x070Du, 0x0408u},
    {0x0710u, 0x0710u, 0x0401u},
    {0x0711u, 0x0711u, 0x0402u},
    {0x0712u, 0x072Fu, 0x0401u},
    {0x0730u, 0x074Au, 0x0402u},
    {0x074Du, 0x07A5u, 0x0401u},
    {0x07A6u, 0x07B0u, 0x0402u},
    {0x07B1u, 0x07B1u, 0x0401u},
    {0x07C0u, 0x07C9u, 0x0404u},
    {0x07CAu, 0x07EAu, 0x0401u},
    {0x07EBu, 0x07F3u, 0x0402u},
    {0x07F4u, 0x07F5u, 0x0401u},
    {0x07F6u, 0x07F6u, 0x0410u},
    {0x07F7u, 0x07F9u, 0x0408u},
    {0x07FAu, 0x07FAu, 0x0401u},
    {0x07FDu, 0x07FDu, 0x0402u},
    {0x07FEu, 0x07FFu, 0x0410u},
    {0x0800u, 0x0815u, 0x0401u},
    {0x0816u, 0x0819u, 0x0402u},
    {0x081Au, 0x081Au, 0x0401u},
    {0x081Bu, 0x0823u, 0x0402u},
    {0x0824u, 0x0824u, 0x0401u},
    {0x0825u, 0x0827u, 0x0402u},
    {0x0828u, 0x0828u, 0x0401u},
    {0x0829u, 0x082Du, 0x0402u},
    {0x0830u, 0x083Eu, 0x0408u},
    {0x0840u, 0x0858u, 0x0401u},
    {0x0859u, 0x085Bu, 0x0402u},
    {0x085Eu, 0x085Eu, 0x0408u},
    {0x0860u, 0x086Au, 0x0401u},
    {0x08A0u, 0x08B4u, 0x0401u},
    {0x08B6u, 0x08C7u, 0x0401u},
    {0x08D3u, 0x08E1u, 0x0402u},
    {0x08E3u, 0x0903u, 0x0402u},
    {0x0904u, 0x0939u, 0x0401u},
    {0x093Au, 0x093Cu, 0x0402u},
    {0x093Du, 0x093Du, 0x0401u},
    {0x093Eu, 0x094Fu, 0x0402u},
    {0x0950u, 0x0950u, 0x0401u},
    {0x0951u, 0x0957u, 0x0402u},
    {0x0958u, 0x0961u, 0x0401u},
    {0x0962u, 0x0963u, 0x0402u},
    {0x0964u, 0x0965u, 0x0408u},
    {0x0966u, 0x096Fu, 0x0404u},
    {0x0970u, 0x0970u, 0x0408u},
    {0x0971u, 0x0980u, 0x0401u},
    {0x0981u, 0x0983u, 0x0402u},
    {0x0985u, 0x098Cu, 0x0401u},
    {0x098Fu, 0x0990u, 0x0401u},
    {0x0993u, 0x09A8u, 0x0401u},
    {0x09AAu, 0x09B0u, 0x0401u},
    {0x09B2u, 0x09B2u, 0x0401u},
    {0x09B6u, 0x09B9u, 0x0401u},
    {0x09BCu, 0x09BCu, 0x0402u},
    {0x09BDu, 0x09BDu, 0x0401u},
    {0x09BEu, 0x09C4u, 0x0402u},
    {0x09C7u, 0x09C8u, 0x0402u},
    {0x09CBu, 0x09CDu, 0x0402u},
    {0x09CEu, 0x09CEu, 0x0401u},
    {0x09D7u, 0x09D7u, 0x0402u},
    {0x09DCu, 0x09DDu, 0x0401u},
    {0x09DFu, 0x09E1u, 0x0401u},
    {0x09E2u, 0x09E3u, 0x0402u},
    {0x09E6u, 0x09EFu, 0x0404u},
    {0x09F0u, 0x09F1u, 0x0401u},
    {0x09F2u, 0x09F3u, 0x0410u},
    {0x09F4u, 0x09F9u, 0x0404u},
    {0x09FAu, 0x09FBu, 0x0410u},
    {0x09FCu, 0x09FCu, 0x0401u},
    {0x09FDu, 0x09FDu, 0x0408u},
    {0x09FEu, 0x09FEu, 0x0402u},
    {0x0A01u, 0x0A03u, 0x0402u},
    {0x0A05u, 0x0A0Au, 0x0401u},
    {0x0A0Fu, 0x0A10u, 0x0401u},
    {0x0A13u, 0x0A28u, 0x0401u},
    {0x0A2Au, 0x0A30u, 0x0401u},
    {0x0A32u, 0x0A33u, 0x0401u},
    {0x0A35u, 0x0A36u, 0x0401u},
    {0x0A38u, 0x0A39u, 0x0401u},
    {0x0A3Cu, 0x0A3Cu, 0x0402u},
    {0x0A3Eu, 0x0A42u, 0x0402u},
    {0x0A47u, 0x0A48u, 0x0402u},
    {0x0A4Bu, 0x0A4Du, 0x0402u},
    {0x0A51u, 0x0A51u, 0x0402u},
    {0x0A59u, 0x0A5Cu, 0x0401u},
    {0x0A5Eu, 0x0A5Eu, 0x0401u},
    {0x0A66u, 0x0A6Fu, 0x0404u},
    {0x0A70u, 0x0A71u, 0x0402u},
    {0x0A72u, 0x0A74u, 0x0401u},
    {0x0A75u, 0x0A75u, 0x0402u},
    {0x0A76u, 0x0A76u, 0x0408u},
    {0x0A81u, 0x0A83u, 0x0402u},
    {0x0A85u, 0x0A8Du, 0x0401u},
    {0x0A8Fu, 0x0A91u, 0x0401u},
    {0x0A93u, 0x0AA8u, 0x0401u},
    {0x0AAAu, 0x0AB0u, 0x0401u},
    {0x0AB2u, 0x0AB3u, 0x0401u},
    {0x0AB5u, 0x0AB9u, 0x0401u},
    {0x0ABCu, 0x0ABCu, 0x0402u},
    {0x0ABDu, 0x0ABDu, 0x0401u},
    {0x0ABEu, 0x0AC5u, 0x0402u},
    {0x0AC7u, 0x0AC9u, 0x0402u},
    {0x0ACBu, 0x0ACDu, 0x0402u},
    {0x0AD0u, 0x0AD0u, 0x0401u},
    {0x0AE0u, 0x0AE1u, 0x0401u},
    {0x0AE2u, 0x0AE3u, 0x0402u},
    {0x0AE6u, 0x0AEFu, 0x0404u},
    {0x0AF0u, 0x0AF0u, 0x0408u},
    {0x0AF1u, 0x0AF1u, 0x0410u},
    {0x0AF9u, 0x0AF9u, 0x0401u},
    {0x0AFAu, 0x0AFFu, 0x0402u},
    {0x0B01u, 0x0B03u, 0x0402u},
    {0x0B05u, 0x0B0Cu, 0x0401u},
    {0x0B0Fu, 0x0B10u, 0x0401u},
    {0x0B13u, 0x0B28u, 0x0401u},
    {0x0B2Au, 0x0B30u, 0x0401u},
    {0x0B32u, 0x0B33u, 0x0401u},
    {0x0B35u, 0x0B39u, 0x0401u},
    {0x0B3Cu, 0x0B3Cu, 0x0402u},
    {0x0B3Du, 0x0B3Du, 0x0401u},
    {0x0B3Eu, 0x0B44u, 0x0402u},
    {0x0B47u, 0x0B48u, 0x0402u},
    {0x0B4Bu, 0x0B4Du, 0x0402u},
    {0x0B55u, 0x0B57u, 0x0402u},
    {0x0B5Cu, 0x0B5Du, 0x0401u},
    {0x0B5Fu, 0x0B61u, 0x0401u},
    {0x0B62u, 0x0B63u, 0x0402u},
    {0x0B66u, 0x0B6Fu, 0x0404u},
    {0x0B70u, 0x0B70u, 0x0410u},
    {0x0B71u, 0x0B71u, 0x0401u},
    {0x0B72u, 0x0B77u, 0x0404u},
    {0x0B82u, 0x0B82u, 0x0402u},
    {0x0B83u, 0x0B83u, 0x0401u},
    {0x0B85u, 0x0B8Au, 0x0401u},
    {0x0B8Eu, 0x0B90u, 0x0401u},
    {0x0B92u, 0x0B95u, 0x0401u},
    {0x0B99u, 0x0B9Au, 0x0401u},
    {0x0B9Cu, 0x0B9Cu, 0x0401u},
    {0x0B9Eu, 0x0B9Fu, 0x0401u},
    {0x0BA3u, 0x0BA4u, 0x0401u},
    {0x0BA8u, 0x0BAAu, 0x0401u},
    {0x0BAEu, 0x0BB9u, 0x0401u},
    {0x0BBEu, 0x0BC2u, 0x0402u},
    {0x0BC6u, 0x0BC8u, 0x0402u},
    {0x0BCAu, 0x0BCDu, 0x0402u},
    {0x0BD0u, 0x0BD0u, 0x0401u},
    {0x0BD7u, 0x0BD7u, 0x0402u},
    {0x0BE6u, 0x0BF2u, 0x0404u},
    {0x0BF3u, 0x0BFAu, 0x0410u},
    {0x0C00u, 0x0C04u, 0x0402u},
    {0x0C05u, 0x0C0Cu, 0x0401u},
    {0x0C0Eu, 0x0C10u, 0x0401u},
    {0x0C12u, 0x0C28u, 0x0401u},
    {0x0C2Au, 0x0C39u, 0x0401u},
    {0x0C3Du, 0x0C3Du, 0x0401u},
    {0x0C3Eu, 0x0C44u, 0x0402u},
    {0x0C46u, 0x0C48u, 0x0402u},
    {0x0C4Au, 0x0C4Du, 0x0402u},
    {0x0C55u, 0x0C56u, 0x0402u},
    {0x0C58u, 0x0C5Au, 0x0401u},
    {0x0C60u, 0x0C61u, 0x0401u},
    {0x0C62u, 0x0C63u, 0x0402u},
    {0x0C66u, 0x0C6Fu, 0x0404u},
    {0x0C77u, 0x0C77u, 0x0408u},
    {0x0C78u, 0x0C7Eu, 0x0404u},
    {0x0C7Fu, 0x0C7Fu, 0x0410u},
    {0x0C80u, 0x0C80u, 0x0401u},
    {0x0C81u, 0x0C83u, 0x0402u},
    {0x0C84u, 0x0C84u, 0x0408u},
    {0x0C85u, 0x0C8Cu, 0x0401u},
    {0x0C8Eu, 0x0C90u, 0x0401u},
    {0x0C92u, 0x0CA8u, 0x0401u},
    {0x0CAAu, 0x0CB3u, 0x0401u},
    {0x0CB5u, 0x0CB9u, 0x0401u},
    {0x0CBCu, 0x0CBCu, 0x0402u},
    {0x0CBDu, 0x0CBDu, 0x0401u},
    {0x0CBEu, 0x0CC4u, 0x0402u},
    {0x0CC6u, 0x0CC8u, 0x0402u},
    {0x0CCAu, 0x0CCDu, 0x0402u},
    {0x0CD5u, 0x0CD6u, 0x0402u},
    {0x0CDEu, 0x0CDEu, 0x0401u},
    {0x0CE0u, 0x0CE1u, 0x0401u},
    {0x0CE2u, 0x0CE3u, 0x0402u},
    {0x0CE6u, 0x0CEFu, 0x0404u},
    {0x0CF1u, 0x0CF2u, 0x0401u},
    {0x0D00u, 0x0D03u, 0x0402u},
    {0x0D04u, 0x0D0Cu, 0x0401u},
    {0x0D0Eu, 0x0D10u, 0x0401u},
    {0x0D12u, 0x0D3Au, 0x0401u},
    {0x0D3Bu, 0x0D3Cu, 0x0402u},
    {0x0D3Du, 0x0D3Du, 0x0401u},
    {0x0D3Eu, 0x0D44u, 0x0402u},
    {0x0D46u, 0x0D48u, 0x0402u},
    {0x0D4Au, 0x0D4Du, 0x0402u},
    {0x0D4Eu, 0x0D4Eu, 0x0401u},
    {0x0D4Fu, 0x0D4Fu, 0x0410u},
    {0x0D54u, 0x0D56u, 0x0401u},
    {0x0D57u, 0x0D57u, 0x0402u},
    {0x0D58u, 0x0D5Eu, 0x0404u},
    {0x0D5Fu, 0x0D61u, 0x0401u},
    {0x0D62u, 0x0D63u, 0x0402u},
    {0x0D66u, 0x0D78u, 0x0404u},
    {0x0D79u, 0x0D79u, 0x0410u},
    {0x0D7Au, 0x0D7Fu, 0x0401u},
    {0x0D81u, 0x0D83u, 0x0402u},
    {0x0D85u, 0x0D96u, 0x0401u},
    {0x0D9Au, 0x0DB1u, 0x0401u},
    {0x0DB3u, 0x0DBBu, 0x0401u},
    {0x0DBDu, 0x0DBDu, 0x0401u},
    {0x0DC0u, 0x0DC6u, 0x0401u},
    {0x0DCAu, 0x0DCAu, 0x0402u},
    {0x0DCFu, 0x0DD4u, 0x0402u},
    {0x0DD6u, 0x0DD6u, 0x0402u},
    {0x0DD8u, 0x0DDFu, 0x0402u},
    {0x0DE6u, 0x0DEFu, 0x0404u},
    {0x0DF2u, 0x0DF3u, 0x0402u},
    {0x0DF4u, 0x0DF4u, 0x0408u},
    {0x0E01u, 0x0E30u, 0x0401u},
    {0x0E31u, 0x0E31u, 0x0402u},
    {0x0E32u, 0x0E33u, 0x0401u},
    {0x0E34u, 0x0E3Au, 0x0402u},
    {0x0E3Fu, 0x0E3Fu, 0x0410u},
    {0x0E40u, 0x0E46u, 0x0401u},
    {0x0E47u, 0x0E4Eu, 0x0402u},
    {0x0E4Fu, 0x0E4Fu, 0x0408u},
    {0x0E50u, 0x0E59u, 0x0404u},
    {0x0E5Au, 0x0E5Bu, 0x0408u},
    {0x0E81u, 0x0E82u, 0x0401u},
    {0x0E84u, 0x0E84u, 0x0401u},
    {0x0E86u, 0x0E8Au, 0x0401u},
    {0x0E8Cu, 0x0EA3u, 0x0401u},
    {0x0EA5u, 0x0EA5u, 0x0401u},
    {0x0EA7u, 0x0EB0u, 0x0401u},
    {0x0EB1u, 0x0EB1u, 0x0402u},
    {0x0EB2u, 0x0EB3u, 0x0401u},
    {0x0EB4u, 0x0EBCu, 0x0402u},
    {0x0EBDu, 0x0EBDu, 0x0401u},
    {0x0EC0u, 0x0EC4u, 0x0401u},
    {0x0EC6u, 0x0EC6u, 0x0401u},
    {0x0EC8u, 0x0ECDu, 0x0402u},
    {0x0ED0u, 0x0ED9u, 0x0404u},
    {0x0EDCu, 0x0EDFu, 0x0401u},
    {0x0F00u, 0x0F00u, 0x0401u},
    {0x0F01u, 0x0F03u, 0x0410u},
    {0x0F04u, 0x0F12u, 0x0408u},
    {0x0F13u, 0x0F13u, 0x0410u},
    {0x0F14u, 0x0F14u, 0x0408u},
    {0x0F15u, 0x0F17u, 0x0410u},
    {0x0F18u, 0x0F19u, 0x0402u},
    {0x0F1Au, 0x0F1Fu, 0x0410u},
    {0x0F20u, 0x0F33u, 0x0404u},
    {0x0F34u, 0x0F34u, 0x0410u},
    {0x0F35u, 0x0F35u, 0x0402u},
    {0x0F36u, 0x0F36u, 0x0410u},
    {0x0F37u, 0x0F37u, 0x0402u},
    {0x0F38u, 0x0F38u, 0x0410u},
    {0x0F39u, 0x0F39u, 0x0402u},
    {0x0F3Au, 0x0F3Du, 0x0408u},
    {0x0F3Eu, 0x0F3Fu, 0x0402u},
    {0x0F40u, 0x0F47u, 0x0401u},
    {0x0F49u, 0x0F6Cu, 0x0401u},
    {0x0F71u, 0x0F84u, 0x0402u},
    {0x0F85u, 0x0F85u, 0x0408u},
    {0x0F86u, 0x0F87u, 0x0402u},
    {0x0F88u, 0x0F8Cu, 0x0401u},
    {0x0F8Du, 0x0F97u, 0x0402u},
    {0x0F99u, 0x0FBCu, 0x0402u},
    {0x0FBEu, 0x0FC5u, 0x0410u},
    {0x0FC6u, 0x0FC6u, 0x0402u},
    {0x0FC7u, 0x0FCCu, 0x0410u},
    {0x0FCEu, 0x0FCFu, 0x0410u},
    {0x0FD0u, 0x0FD4u, 0x0408u},
    {0x0FD5u, 0x0FD8u, 0x0410u},
    {0x0FD9u, 0x0FDAu, 0x0408u},
    {0x1000u, 0x102Au, 0x0401u},
    {0x102Bu, 0x103Eu, 0x0402u},
    {0x103Fu, 0x103Fu, 0x0401u},
    {0x1040u, 0x1049u, 0x0404u},
    {0x104Au, 0x104Fu, 0x0408u},
    {0x1050u, 0x1055u, 0x0401u},
    {0x1056u, 0x1059u, 0x0402u},
    {0x105Au, 0x105Du, 0x0401u},
    {0x105Eu, 0x1060u, 0x0402u},
    {0x1061u, 0x1061u, 0x0401u},
    {0x1062u, 0x1064u, 0x0402u},
    {0x1065u, 0x1066u, 0x0401u},
    {0x1067u, 0x106Du, 0x0402u},
    {0x106Eu, 0x1070u, 0x0401u},
    {0x1071u, 0x1074u, 0x0402u},
    {0x1075u, 0x1081u, 0x0401u},
    {0x1082u, 0x108Du, 0x0402u},
    {0x108Eu, 0x108Eu, 0x0401u},
    {0x108Fu, 0x108Fu, 0x0402u},
    {0x1090u, 0x1099u, 0x0404u},
    {0x109Au, 0x109Du, 0x0402u},
    {0x109Eu, 0x109Fu, 0x0410u},
    {0x10A0u, 0x10C5u, 0x0681u},
    {0x10C7u, 0x10C7u, 0x0681u},
    {0x10CDu, 0x10CDu, 0x0681u},
    {0x10D0u, 0x10FAu, 0x0701u},
    {0x10FBu, 0x10FBu, 0x0408u},
    {0x10FCu, 0x10FCu, 0x0401u},
    {0x10FDu, 0x10FFu, 0x0701u},
    {0x1100u, 0x1248u, 0x0401u},
    {0x124Au, 0x124Du, 0x0401u},
    {0x1250u, 0x1256u, 0x0401u},
    {0x1258u, 0x1258u, 0x0401u},
    {0x125Au, 0x125Du, 0x0401u},
    {0x1260u, 0x1288u, 0x0401u},
    {0x128Au, 0x128Du, 0x0401u},
    {0x1290u, 0x12B0u, 0x0401u},
    {0x12B2u, 0x12B5u, 0x0401u},
    {0x12B8u, 0x12BEu, 0x0401u},
    {0x12C0u, 0x12C0u, 0x0401u},
    {0x12C2u, 0x12C5u, 0x0401u},
    {0x12C8u, 0x12D6u, 0x0401u},
    {0x12D8u, 0x1310u, 0x0401u},
    {0x1312u, 0x1315u, 0x0401u},
    {0x1318u, 0x135Au, 0x0401u},
    {0x135Du, 0x135Fu, 0x0402u},
    {0x1360u, 0x1368u, 0x0408u},
    {0x1369u, 0x137Cu, 0x0404u},
    {0x1380u, 0x138Fu, 0x0401u},
    {0x1390u, 0x1399u, 0x0410u},
    {0x13A0u, 0x13F5u, 0x0681u},
    {0x13F8u, 0x13FDu, 0x0701u},
    {0x1400u, 0x1400u, 0x0408u},
    {0x1401u, 0x166Cu, 0x0401u},
    {0x166Du, 0x166Du, 0x0410u},
    {0x166Eu, 0x166Eu, 0x0408u},
    {0x166Fu, 0x167Fu, 0x0401u},
    {0x1680u, 0x1680u, 0x0820u},
    {0x1681u, 0x169Au, 0x0401u},
    {0x169Bu, 0x169Cu, 0x0408u},
    {0x16A0u, 0x16EAu, 0x0401u},
    {0x16EBu, 0x16EDu, 0x0408u},
    {0x16EEu, 0x16F0u, 0x0404u},
    {0x16F1u, 0x16F8u, 0x0401u},
    {0x1700u, 0x170Cu, 0x0401u},
    {0x170Eu, 0x1711u, 0x0401u},
    {0x1712u, 0x1714u, 0x0402u},
    {0x1720u, 0x1731u, 0x0401u},
    {0x1732u, 0x1734u, 0x0402u},
    {0x1735u, 0x1736u, 0x0408u},
    {0x1740u, 0x1751u, 0x0401u},
    {0x1752u, 0x1753u, 0x0402u},
    {0x1760u, 0x176Cu, 0x0401u},
    {0x176Eu, 0x1770u, 0x0401u},
    {0x1772u, 0x1773u, 0x0402u},
    {0x1780u, 0x17B3u, 0x0401u},
    {0x17B4u, 0x17D3u, 0x0402u},
    {0x17D4u, 0x17D6u, 0x0408u},
    {0x17D7u, 0x17D7u, 0x0401u},
    {0x17D8u, 0x17DAu, 0x0408u},
    {0x17DBu, 0x17DBu, 0x0410u},
    {0x17DCu, 0x17DCu, 0x0401u},
    {0x17DDu, 0x17DDu, 0x0402u},
    {0x17E0u, 0x17E9u, 0x0404u},
    {0x17F0u, 0x17F9u, 0x0404u},
    {0x1800u, 0x180Au, 0x0408u},
    {0x180Bu, 0x180Du, 0x0402u},
    {0x1810u, 0x1819u, 0x0404u},
    {0x1820u, 0x1878u, 0x0401u},
    {0x1880u, 0x1884u, 0x0401u},
    {0x1885u, 0x1886u, 0x0402u},
    {0x1887u, 0x18A8u, 0x0401u},
    {0x18A9u, 0x18A9u, 0x0402u},
    {0x18AAu, 0x18AAu, 0x0401u},
    {0x18B0u, 0x18F5u, 0x0401u},
    {0x1900u, 0x191Eu, 0x0401u},
    {0x1920u, 0x192Bu, 0x0402u},
    {0x1930u, 0x193Bu, 0x0402u},
    {0x1940u, 0x1940u, 0x0410u},
    {0x1944u, 0x1945u, 0x0408u},
    {0x1946u, 0x194Fu, 0x0404u},
    {0x1950u, 0x196Du, 0x0401u},
    {0x1970u, 0x1974u, 0x0401u},
    {0x1980u, 0x19ABu, 0x0401u},
    {0x19B0u, 0x19C9u, 0x0401u},
    {0x19D0u, 0x19DAu, 0x0404u},
    {0x19DEu, 0x19FFu, 0x0410u},
    {0x1A00u, 0x1A16u, 0x0401u},
    {0x1A17u, 0x1A1Bu, 0x0402u},
    {0x1A1Eu, 0x1A1Fu, 0x0408u},
    {0x1A20u, 0x1A54u, 0x0401u},
    {0x1A55u, 0x1A5Eu, 0x0402u},
    {0x1A60u, 0x1A7Cu, 0x0402u},
    {0x1A7Fu, 0x1A7Fu, 0x0402u},
    {0x1A80u, 0x1A89u, 0x0404u},
    {0x1A90u, 0x1A99u, 0x0404u},
    {0x1AA0u, 0x1AA6u, 0x0408u},
    {0x1AA7u, 0x1AA7u, 0x0401u},
    {0x1AA8u, 0x1AADu, 0x0408u},
    {0x1AB0u, 0x1AC0u, 0x0402u},
    {0x1B00u, 0x1B04u, 0x0402u},
    {0x1B05u, 0x1B33u, 0x0401u},
    {0x1B34u, 0x1B44u, 0x0402u},
    {0x1B45u, 0x1B4Bu, 0x0401u},
    {0x1B50u, 0x1B59u, 0x0404u},
    {0x1B5Au, 0x1B60u, 0x0408u},
    {0x1B61u, 0x1B6Au, 0x0410u},
    {0x1B6Bu, 0x1B73u, 0x0402u},
    {0x1B74u, 0x1B7Cu, 0x0410u},
    {0x1B80u, 0x1B82u, 0x0402u},
    {0x1B83u, 0x1BA0u, 0x0401u},
    {0x1BA1u, 0x1BADu, 0x0402u},
    {0x1BAEu, 0x1BAFu, 0x0401u},
    {0x1BB0u, 0x1BB9u, 0x0404u},
    {0x1BBAu, 0x1BE5u, 0x0401u},
    {0x1BE6u, 0x1BF3u, 0x0402u},
    {0x1BFCu, 0x1BFFu, 0x0408u},
    {0x1C00u, 0x1C23u, 0x0401u},
    {0x1C24u, 0x1C37u, 0x0402u},
    {0x1C3Bu, 0x1C3Fu, 0x0408u},
    {0x1C40u, 0x1C49u, 0x0404u},
    {0x1C4Du, 0x1C4Fu, 0x0401u},
    {0x1C50u, 0x1C59u, 0x0404u},
    {0x1C5Au, 0x1C7Du, 0x0401u},
    {0x1C7Eu, 0x1C7Fu, 0x0408u},
    {0x1C80u, 0x1C88u, 0x0701u},
    {0x1C90u, 0x1CBAu, 0x0681u},
    {0x1CBDu, 0x1CBFu, 0x0681u},
    {0x1CC0u, 0x1CC7u, 0x0408u},
    {0x1CD0u, 0x1CD2u, 0x0402u},
    {0x1CD3u, 0x1CD3u, 0x0408u},
    {0x1CD4u, 0x1CE8u, 0x0402u},
    {0x1CE9u, 0x1CECu, 0x0401u},
    {0x1CEDu, 0x1CEDu, 0x0402u},
    {0x1CEEu, 0x1CF3u, 0x0401u},
    {0x1CF4u, 0x1CF4u, 0x0402u},
    {0x1CF5u, 0x1CF6u, 0x0401u},
    {0x1CF7u, 0x1CF9u, 0x0402u},
    {0x1CFAu, 0x1CFAu, 0x0401u},
    {0x1D00u, 0x1DBFu, 0x0701u},
    {0x1DC0u, 0x1DF9u, 0x0402u},
    {0x1DFBu, 0x1DFFu, 0x0402u},
    {0x1E00u, 0x1E00u, 0x0681u},
    {0x1E01u, 0x1E01u, 0x0701u},
    {0x1E02u, 0x1E02u, 0x0681u},
    {0x1E03u, 0x1E03u, 0x0701u},
    {0x1E04u, 0x1E04u, 0x0681u},
    {0x1E05u, 0x1E05u, 0x0701u},
    {0x1E06u, 0x1E06u, 0x0681u},
    {0x1E07u, 0x1E07u, 0x0701u},
    {0x1E08u, 0x1E08u, 0x0681u},
    {0x1E09u, 0x1E09u, 0x0701u},
    {0x1E0Au, 0x1E0Au, 0x0681u},
    {0x1E0Bu, 0x1E0Bu, 0x0701u},
    {0x1E0Cu, 0x1E0Cu, 0x0681u},
    {0x1E0Du, 0x1E0Du, 0x0701u},
    {0x1E0Eu, 0x1E0Eu, 0x0681u},
    {0x1E0Fu, 0x1E0Fu, 0x0701u},
    {0x1E10u, 0x1E10u, 0x0681u},
    {0x1E11u, 0x1E11u, 0x0701u},
    {0x1E12u, 0x1E12u, 0x0681u},
    {0x1E13u, 0x1E13u, 0x0701u},
    {0x1E14u, 0x1E14u, 0x0681u},
    {0x1E15u, 0x1E15u, 0x0701u},
    {0x1E16u, 0x1E16u, 0x0681u},
    {0x1E17u, 0x1E17u, 0x0701u},
    {0x1E18u, 0x1E18u, 0x0681u},
    {0x1E19u, 0x1E19u, 0x0701u},
    {0x1E1Au, 0x1E1Au, 0x0681u},
    {0x1E1Bu, 0x1E1Bu, 0x0701u},
    {0x1E1Cu, 0x1E1Cu, 0x0681u},
    {0x1E1Du, 0x1E1Du, 0x0701u},
    {0x1E1Eu, 0x1E1Eu, 0x0681u},
    {0x1E1Fu, 0x1E1Fu, 0x0701u},
    {0x1E20u, 0x1E20u, 0x0681u},
    {0x1E21u, 0x1E21u, 0x0701u},
    {0x1E22u, 0x1E22u, 0x0681u},
    {0x1E23u, 0x1E23u, 0x0701u},
    {0x1E24u, 0x1E24u, 0x0681u},
    {0x1E25u, 0x1E25u, 0x0701u},
    {0x1E26u, 0x1E26u, 0x0681u},
    {0x1E27u, 0x1E27u, 0x0701u},
    {0x1E28u, 0x1E28u, 0x0681u},
    {0x1E29u, 0x1E29u, 0x0701u},
    {0x1E2Au, 0x1E2Au, 0x0681u},
    {0x1E2Bu, 0x1E2Bu, 0x0701u},
    {0x1E2Cu, 0x1E2Cu, 0x0681u},
    {0x1E2Du, 0x1E2Du, 0x0701u},
    {0x1E2Eu, 0x1E2Eu, 0x0681u},
    {0x1E2Fu, 0x1E2Fu, 0x0701u},
    {0x1E30u, 0x1E30u, 0x0681u},
    {0x1E31u, 0x1E31u, 0x0701u},
    {0x1E32u, 0x1E32u, 0x0681u},
    {0x1E33u, 0x1E33u, 0x0701u},
    {0x1E34u, 0x1E34u, 0x0681u},
    {0x1E35u, 0x1E35u, 0x0701u},
    {0x1E36u, 0x1E36u, 0x0681u},
    {0x1E37u, 0x1E37u, 0x0701u},
    {0x1E38u, 0x1E38u, 0x0681u},
    {0x1E39u, 0x1E39u, 0x0701u},
    {0x1E3Au, 0x1E3Au, 0x0681u},
    {0x1E3Bu, 0x1E3Bu, 0x0701u},
    {0x1E3Cu, 0x1E3Cu, 0x0681u},
    {0x1E3Du, 0x1E3Du, 0x0701u},
    {0x1E3Eu, 0x1E3Eu, 0x0681u},
    {0x1E3Fu, 0x1E3Fu, 0x0701u},
    {0x1E40u, 0x1E40u, 0x0681u},
    {0x1E41u, 0x1E41u, 0x0701u},
    {0x1E42u, 0x1E42u, 0x0681u},
    {0x1E43u, 0x1E43u, 0x0701u},
    {0x1E44u, 0x1E44u, 0x0681u},
    {0x1E45u, 0x1E45u, 0x0701u},
    {0x1E46u, 0x1E46u, 0x0681u},
    {0x1E47u, 0x1E47u, 0x0701u},
    {0x1E48u, 0x1E48u, 0x0681u},
    {0x1E49u, 0x1E49u, 0x0701u},
    {0x1E4Au, 0x1E4Au, 0x0681u},
    {0x1E4Bu, 0x1E4Bu, 0x0701u},
    {0x1E4Cu, 0x1E4Cu, 0x0681u},
    {0x1E4Du, 0x1E4Du, 0x0701u},
    {0x1E4Eu, 0x1E4Eu, 0x0681u},
    {0x1E4Fu, 0x1E4Fu, 0x0701u},
    {0x1E50u, 0x1E50u, 0x0681u},
    {0x1E51u, 0x1E51u, 0x0701u},
    {0x1E52u, 0x1E52u, 0x0681u},
    {0x1E53u, 0x1E53u, 0x0701u},
    {0x1E54u, 0x1E54u, 0x0681u},
    {0x1E55u, 0x1E55u, 0x0701u},
    {0x1E56u, 0x1E56u, 0x0681u},
    {0x1E57u, 0x1E57u, 0x0701u},
    {0x1E58u, 0x1E58u, 0x0681u},
    {0x1E59u, 0x1E59u, 0x0701u},
    {0x1E5Au, 0x1E5Au, 0x0681u},
    {0x1E5Bu, 0x1E5Bu, 0x0701u},
    {0x1E5Cu, 0x1E5Cu, 0x0681u},
    {0x1E5Du, 0x1E5Du, 0x0701u},
    {0x1E5Eu, 0x1E5Eu, 0x0681u},
    {0x1E5Fu, 0x1E5Fu, 0x0701u},
    {0x1E60u, 0x1E60u, 0x0681u},
    {0x1E61u, 0x1E61u, 0x0701u},
    {0x1E62u, 0x1E62u, 0x0681u},
    {0x1E63u, 0x1E63u, 0x0701u},
    {0x1E64u, 0x1E64u, 0x0681u},
    {0x1E65u, 0x1E65u, 0x0701u},
    {0x1E66u, 0x1E66u, 0x0681u},
    {0x1E67u, 0x1E67u, 0x0701u},
    {0x1E68u, 0x1E68u, 0x0681u},
    {0x1E69u, 0x1E69u, 0x0701u},
    {0x1E6Au, 0x1E6Au, 0x0681u},
    {0x1E6Bu, 0x1E6Bu, 0x0701u},
    {0x1E6Cu, 0x1E6Cu, 0x0681u},
    {0x1E6Du, 0x1E6Du, 0x0701u},
    {0x1E6Eu, 0x1E6Eu, 0x0681u},
    {0x1E6Fu, 0x1E6Fu, 0x0701u},
    {0x1E70u, 0x1E70u, 0x0681u},
    {0x1E71u, 0x1E71u, 0x0701u},
    {0x1E72u, 0x1E72u, 0x0681u},
    {0x1E73u, 0x1E73u, 0x0701u},
    {0x1E74u, 0x1E74u, 0x0681u},
    {0x1E75u, 0x1E75u, 0x0701u},
    {0x1E76u, 0x1E76u, 0x0681u},
    {0x1E77u, 0x1E77u, 0x0701u},
    {0x1E78u, 0x1E78u, 0x0681u},
    {0x1E79u, 0x1E79u, 0x0701u},
    {0x1E7Au, 0x1E7Au, 0x0681u},
    {0x1E7Bu, 0x1E7Bu, 0x0701u},
    {0x1E7Cu, 0x1E7Cu, 0x0681u},
    {0x1E7Du, 0x1E7Du, 0x0701u},
    {0x1E7Eu, 0x1E7Eu, 0x0681u},
    {0x1E7Fu, 0x1E7Fu, 0x0701u},
    {0x1E80u, 0x1E80u, 0x0681u},
    {0x1E81u, 0x1E81u, 0x0701u},
    {0x1E82u, 0x1E82u, 0x0681u},
    {0x1E83u, 0x1E83u, 0x0701u},
    {0x1E84u, 0x1E84u, 0x0681u},
    {0x1E85u, 0x1E85u, 0x0701u},
    {0x1E86u, 0x1E86u, 0x0681u},
    {0x1E87u, 0x1E87u, 0x0701u},
    {0x1E88u, 0x1E88u, 0x0681u},
    {0x1E89u, 0x1E89u, 0x0701u},
    {0x1E8Au, 0x1E8Au, 0x0681u},
    {0x1E8Bu, 0x1E8Bu, 0x0701u},
    {0x1E8Cu, 0x1E8Cu, 0x0681u},
    {0x1E8Du, 0x1E8Du, 0x0701u},
    {0x1E8Eu, 0x1E8Eu, 0x0681u},
    {0x1E8Fu, 0x1E8Fu, 0x0701u},
    {0x1E90u, 0x1E90u, 0x0681u},
    {0x1E91u, 0x1E91u, 0x0701u},
    {0x1E92u, 0x1E92u, 0x0681u},
    {0x1E93u, 0x1E93u, 0x0701u},
    {0x1E94u, 0x1E94u, 0x0681u},
    {0x1E95u, 0x1E9Du, 0x0701u},
    {0x1E9Eu, 0x1E9Eu, 0x0681u},
    {0x1E9Fu, 0x1E9Fu, 0x0701u},
    {0x1EA0u, 0x1EA0u, 0x0681u},
    {0x1EA1u, 0x1EA1u, 0x0701u},
    {0x1EA2u, 0x1EA2u, 0x0681u},
    {0x1EA3u, 0x1EA3u, 0x0701u},
    {0x1EA4u, 0x1EA4u, 0x0681u},
    {0x1EA5u, 0x1EA5u, 0x0701u},
    {0x1EA6u, 0x1EA6u, 0x0681u},
    {0x1EA7u, 0x1EA7u, 0x0701u},
    {0x1EA8u, 0x1EA8u, 0x0681u},
    {0x1EA9u, 0x1EA9u, 0x0701u},
    {0x1EAAu, 0x1EAAu, 0x0681u},
    {0x1EABu, 0x1EABu, 0x0701u},
    {0x1EACu, 0x1EACu, 0x0681u},
    {0x1EADu, 0x1EADu, 0x0701u},
    {0x1EAEu, 0x1EAEu, 0x0681u},
    {0x1EAFu, 0x1EAFu, 0x0701u},
    {0x1EB0u, 0x1EB0u, 0x0681u},
    {0x1EB1u, 0x1EB1u, 0x0701u},
    {0x1EB2u, 0x1EB2u, 0x0681u},
    {0x1EB3u, 0x1EB3u, 0x0701u},
    {0x1EB4u, 0x1EB4u, 0x0681u},
    {0x1EB5u, 0x1EB5u, 0x0701u},
    {0x1EB6u, 0x1EB6u, 0x0681u},
    {0x1EB7u, 0x1EB7u, 0x0701u},
    {0x1EB8u, 0x1EB8u, 0x0681u},
    {0x1EB9u, 0x1EB9u, 0x0701u},
    {0x1EBAu, 0x1EBAu, 0x0681u},
    {0x1EBBu, 0x1EBBu, 0x0701u},
    {0x1EBCu, 0x1EBCu, 0x0681u},
    {0x1EBDu, 0x1EBDu, 0x0701u},
    {0x1EBEu, 0x1EBEu, 0x0681u},
    {0x1EBFu, 0x1EBFu, 0x0701u},
    {0x1EC0u, 0x1EC0u, 0x0681u},
    {0x1EC1u, 0x1EC1u, 0x0701u},
    {0x1EC2u, 0x1EC2u, 0x0681u},
    {0x1EC3u, 0x1EC3u, 0x0701u},
    {0x1EC4u, 0x1EC4u, 0x0681u},
    {0x1EC5u, 0x1EC5u, 0x0701u},
    {0x1EC6u, 0x1EC6u, 0x0681u},
    {0x1EC7u, 0x1EC7u, 0x0701u},
    {0x1EC8u, 0x1EC8u, 0x0681u},
    {0x1EC9u, 0x1EC9u, 0x0701u},
    {0x1ECAu, 0x1ECAu, 0x0681u},
    {0x1ECBu, 0x1ECBu, 0x0701u},
    {0x1ECCu, 0x1ECCu, 0x0681u},
    {0x1ECDu, 0x1ECDu, 0x0701u},
    {0x1ECEu, 0x1ECEu, 0x0681u},
    {0x1ECFu, 0x1ECFu, 0x0701u},
    {0x1ED0u, 0x1ED0u, 0x0681u},
    {0x1ED1u, 0x1ED1u, 0x0701u},
    {0x1ED2u, 0x1ED2u, 0x0681u},
    {0x1ED3u, 0x1ED3u, 0x0701u},
    {0x1ED4u, 0x1ED4u, 0x0681u},
    {0x1ED5u, 0x1ED5u, 0x0701u},
    {0x1ED6u, 0x1ED6u, 0x0681u},
    {0x1ED7u, 0x1ED7u, 0x0701u},
    {0x1ED8u, 0x1ED8u, 0x0681u},
    {0x1ED9u, 0x1ED9u, 0x0701u},
    {0x1EDAu, 0x1EDAu, 0x0681u},
    {0x1EDBu, 0x1EDBu, 0x0701u},
    {0x1EDCu, 0x1EDCu, 0x0681u},
    {0x1EDDu, 0x1EDDu, 0x0701u},
    {0x1EDEu, 0x1EDEu, 0x0681u},
    {0x1EDFu, 0x1EDFu, 0x0701u},
    {0x1EE0u, 0x1EE0u, 0x0681u},
    {0x1EE1u, 0x1EE1u, 0x0701u},
    {0x1EE2u, 0x1EE2u, 0x0681u},
    {0x1EE3u, 0x1EE3u, 0x0701u},
    {0x1EE4u, 0x1EE4u, 0x0681u},
    {0x1EE5u, 0x1EE5u, 0x0701u},
    {0x1EE6u, 0x1EE6u, 0x0681u},
    {0x1EE7u, 0x1EE7u, 0x0701u},
    {0x1EE8u, 0x1EE8u, 0x0681u},
    {0x1EE9u, 0x1EE9u, 0x0701u},
    {0x1EEAu, 0x1EEAu, 0x0681u},
    {0x1EEBu, 0x1EEBu, 0x0701u},
    {0x1EECu, 0x1EECu, 0x0681u},
    {0x1EEDu, 0x1EEDu, 0x0701u},
    {0x1EEEu, 0x1EEEu, 0x0681u},
    {0x1EEFu, 0x1EEFu, 0x0701u},
    {0x1EF0u, 0x1EF0u, 0x0681u},
    {0x1EF1u, 0x1EF1u, 0x0701u},
    {0x1EF2u, 0x1EF2u, 0x0681u},
    {0x1EF3u, 0x1EF3u, 0x0701u},
    {0x1EF4u, 0x1EF4u, 0x0681u},
    {0x1EF5u, 0x1EF5u, 0x0701u},
    {0x1EF6u, 0x1EF6u, 0x0681u},
    {0x1EF7u, 0x1EF7u, 0x0701u},
    {0x1EF8u, 0x1EF8u, 0x0681u},
    {0x1EF9u, 0x1EF9u, 0x0701u},
    {0x1EFAu, 0x1EFAu, 0x0681u},
    {0x1EFBu, 0x1EFBu, 0x0701u},
    {0x1EFCu, 0x1EFCu, 0x0681u},
    {0x1EFDu, 0x1EFDu, 0x0701u},
    {0x1EFEu, 0x1EFEu, 0x0681u},
    {0x1EFFu, 0x1F07u, 0x0701u},
    {0x1F08u, 0x1F0Fu, 0x0681u},
    {0x1F10u, 0x1F15u, 0x0701u},
    {0x1F18u, 0x1F1Du, 0x0681u},
    {0x1F20u, 0x1F27u, 0x0701u},
    {0x1F28u, 0x1F2Fu, 0x0681u},
    {0x1F30u, 0x1F37u, 0x0701u},
    {0x1F38u, 0x1F3Fu, 0x0681u},
    {0x1F40u, 0x1F45u, 0x0701u},
    {0x1F48u, 0x1F4Du, 0x0681u},
    {0x1F50u, 0x1F57u, 0x0701u},
    {0x1F59u, 0x1F59u, 0x0681u},
    {0x1F5Bu, 0x1F5Bu, 0x0681u},
    {0x1F5Du, 0x1F5Du, 0x0681u},
    {0x1F5Fu, 0x1F5Fu, 0x0681u},
    {0x1F60u, 0x1F67u, 0x0701u},
    {0x1F68u, 0x1F6Fu, 0x0681u},
    {0x1F70u, 0x1F7Du, 0x0701u},
    {0x1F80u, 0x1F87u, 0x0701u},
    {0x1F88u, 0x1F8Fu, 0x0641u},
    {0x1F90u, 0x1F97u, 0x0701u},
    {0x1F98u, 0x1F9Fu, 0x0641u},
    {0x1FA0u, 0x1FA7u, 0x0701u},
    {0x1FA8u, 0x1FAFu, 0x0641u},
    {0x1FB0u, 0x1FB4u, 0x0701u},
    {0x1FB6u, 0x1FB7u, 0x0701u},
    {0x1FB8u, 0x1FBBu, 0x0681u},
    {0x1FBCu, 0x1FBCu, 0x0641u},
    {0x1FBDu, 0x1FBDu, 0x0410u},
    {0x1FBEu, 0x1FBEu, 0x0701u},
    {0x1FBFu, 0x1FC1u, 0x0410u},
    {0x1FC2u, 0x1FC4u, 0x0701u},
    {0x1FC6u, 0x1FC7u, 0x0701u},
    {0x1FC8u, 0x1FCBu, 0x0681u},
    {0x1FCCu, 0x1FCCu, 0x0641u},
    {0x1FCDu, 0x1FCFu, 0x0410u},
    {0x1FD0u, 0x1FD3u, 0x0701u},
    {0x1FD6u, 0x1FD7u, 0x0701u},
    {0x1FD8u, 0x1FDBu, 0x0681u},
    {0x1FDDu, 0x1FDFu, 0x0410u},
    {0x1FE0u, 0x1FE7u, 0x0701u},
    {0x1FE8u, 0x1FECu, 0x0681u},
    {0x1FEDu, 0x1FEFu, 0x0410u},
    {0x1FF2u, 0x1FF4u, 0x0701u},
    {0x1FF6u, 0x1FF7u, 0x0701u},
    {0x1FF8u, 0x1FFBu, 0x0681u},
    {0x1FFCu, 0x1FFCu, 0x0641u},
    {0x1FFDu, 0x1FFEu, 0x0410u},
    {0x2000u, 0x200Au, 0x0820u},
    {0x2010u, 0x2027u, 0x0408u},
    {0x2028u, 0x2029u, 0x0820u},
    {0x202Fu, 0x202Fu, 0x0820u},
    {0x2030u, 0x2043u, 0x0408u},
    {0x2044u, 0x2044u, 0x0410u},
    {0x2045u, 0x2051u, 0x0408u},
    {0x2052u, 0x2052u, 0x0410u},
    {0x2053u, 0x205Eu, 0x0408u},
    {0x205Fu, 0x205Fu, 0x0820u},
    {0x2070u, 0x2070u, 0x0404u},
    {0x2071u, 0x2071u, 0x0701u},
    {0x2074u, 0x2079u, 0x0404u},
    {0x207Au, 0x207Cu, 0x0410u},
    {0x207Du, 0x207Eu, 0x0408u},
    {0x207Fu, 0x207Fu, 0x0701u},
    {0x2080u, 0x2089u, 0x0404u},
    {0x208Au, 0x208Cu, 0x0410u},
    {0x208Du, 0x208Eu, 0x0408u},
    {0x2090u, 0x209Cu, 0x0701u},
    {0x20A0u, 0x20BFu, 0x0410u},
    {0x20D0u, 0x20F0u, 0x0402u},
    {0x2100u, 0x2101u, 0x0410u},
    {0x2102u, 0x2102u, 0x0681u},
    {0x2103u, 0x2106u, 0x0410u},
    {0x2107u, 0x2107u, 0x0681u},
    {0x2108u, 0x2109u, 0x0410u},
    {0x210Au, 0x210Au, 0x0701u},
    {0x210Bu, 0x210Du, 0x0681u},
    {0x210Eu, 0x210Fu, 0x0701u},
    {0x2110u, 0x2112u, 0x0681u},
    {0x2113u, 0x2113u, 0x0701u},
    {0x2114u, 0x2114u, 0x0410u},
    {0x2115u, 0x2115u, 0x0681u},
    {0x2116u, 0x2118u, 0x0410u},
    {0x2119u, 0x211Du, 0x0681u},
    {0x211Eu, 0x2123u, 0x0410u},
    {0x2124u, 0x2124u, 0x0681u},
    {0x2125u, 0x2125u, 0x0410u},
    {0x2126u, 0x2126u, 0x0681u},
    {0x2127u, 0x2127u, 0x0410u},
    {0x2128u, 0x2128u, 0x0681u},
    {0x2129u, 0x2129u, 0x0410u},
    {0x212Au, 0x212Du, 0x0681u},
    {0x212Eu, 0x212Eu, 0x0410u},
    {0x212Fu, 0x212Fu, 0x0701u},
    {0x2130u, 0x2133u, 0x0681u},
    {0x2134u, 0x2134u, 0x0701u},
    {0x2135u, 0x2138u, 0x0401u},
    {0x2139u, 0x2139u, 0x0701u},
    {0x213Au, 0x213Bu, 0x0410u},
    {0x213Cu, 0x213Du, 0x0701u},
    {0x213Eu, 0x213Fu, 0x0681u},
    {0x2140u, 0x2144u, 0x0410u},
    {0x2145u, 0x2145u, 0x0681u},
    {0x2146u, 0x2149u, 0x0701u},
    {0x214Au, 0x214Du, 0x0410u},
    {0x214Eu, 0x214Eu, 0x0701u},
    {0x214Fu, 0x214Fu, 0x0410u},
    {0x2150u, 0x215Fu, 0x0404u},
    {0x2160u, 0x216Fu, 0x0684u},
    {0x2170u, 0x217Fu, 0x0704u},
    {0x2180u, 0x2182u, 0x0404u},
    {0x2183u, 0x2183u, 0x0681u},
    {0x2184u, 0x2184u, 0x0701u},
    {0x2185u, 0x2189u, 0x0404u},
    {0x218Au, 0x218Bu, 0x0410u},
    {0x2190u, 0x2307u, 0x0410u},
    {0x2308u, 0x230Bu, 0x0408u},
    {0x230Cu, 0x2328u, 0x0410u},
    {0x2329u, 0x232Au, 0x0408u},
    {0x232Bu, 0x2426u, 0x0410u},
    {0x2440u, 0x244Au, 0x0410u},
    {0x2460u, 0x249Bu, 0x0404u},
    {0x249Cu, 0x24B5u, 0x0410u},
    {0x24B6u, 0x24CFu, 0x0690u},
    {0x24D0u, 0x24E9u, 0x0710u},
    {0x24EAu, 0x24FFu, 0x0404u},
    {0x2500u, 0x2767u, 0x0410u},
    {0x2768u, 0x2775u, 0x0408u},
    {0x2776u, 0x2793u, 0x0404u},
    {0x2794u, 0x27C4u, 0x0410u},
    {0x27C5u, 0x27C6u, 0x0408u},
    {0x27C7u, 0x27E5u, 0x0410u},
    {0x27E6u, 0x27EFu, 0x0408u},
    {0x27F0u, 0x2982u, 0x0410u},
    {0x2983u, 0x2998u, 0x0408u},
    {0x2999u, 0x29D7u, 0x0410u},
    {0x29D8u, 0x29DBu, 0x0408u},
    {0x29DCu, 0x29FBu, 0x0410u},
    {0x29FCu, 0x29FDu, 0x0408u},
    {0x29FEu, 0x2B73u, 0x0410u},
    {0x2B76u, 0x2B95u, 0x0410u},
    {0x2B97u, 0x2BFFu, 0x0410u},
    {0x2C00u, 0x2C2Eu, 0x0681u},
    {0x2C30u, 0x2C5Eu, 0x0701u},
    {0x2C60u, 0x2C60u, 0x0681u},
    {0x2C61u, 0x2C61u, 0x0701u},
    {0x2C62u, 0x2C64u, 0x0681u},
    {0x2C65u, 0x2C66u, 0x0701u},
    {0x2C67u, 0x2C67u, 0x0681u},
    {0x2C68u, 0x2C68u, 0x0701u},
    {0x2C69u, 0x2C69u, 0x0681u},
    {0x2C6Au, 0x2C6Au, 0x0701u},
    {0x2C6Bu, 0x2C6Bu, 0x0681u},
    {0x2C6Cu, 0x2C6Cu, 0x0701u},
    {0x2C6Du, 0x2C70u, 0x0681u},
    {0x2C71u, 0x2C71u, 0x0701u},
    {0x2C72u, 0x2C72u, 0x0681u},
    {0x2C73u, 0x2C74u, 0x0701u},
    {0x2C75u, 0x2C75u, 0x0681u},
    {0x2C76u, 0x2C7Du, 0x0701u},
    {0x2C7Eu, 0x2C80u, 0x0681u},
    {0x2C81u, 0x2C81u, 0x0701u},
    {0x2C82u, 0x2C82u, 0x0681u},
    {0x2C83u, 0x2C83u, 0x0701u},
    {0x2C84u, 0x2C84u, 0x0681u},
    {0x2C85u, 0x2C85u, 0x0701u},
    {0x2C86u, 0x2C86u, 0x0681u},
    {0x2C87u, 0x2C87u, 0x0701u},
    {0x2C88u, 0x2C88u, 0x0681u},
    {0x2C89u, 0x2C89u, 0x0701u},
    {0x2C8Au, 0x2C8Au, 0x0681u},
    {0x2C8Bu, 0x2C8Bu, 0x0701u},
    {0x2C8Cu, 0x2C8Cu, 0x0681u},
    {0x2C8Du, 0x2C8Du, 0x0701u},
    {0x2C8Eu, 0x2C8Eu, 0x0681u},
    {0x2C8Fu, 0x2C8Fu, 0x0701u},
    {0x2C90u, 0x2C90u, 0x0681u},
    {0x2C91u, 0x2C91u, 0x0701u},
    {0x2C92u, 0x2C92u, 0x0681u},
    {0x2C93u, 0x2C93u, 0x0701u},
    {0x2C94u, 0x2C94u, 0x0681u},
    {0x2C95u, 0x2C95u, 0x0701u},
    {0x2C96u, 0x2C96u, 0x0681u},
    {0x2C97u, 0x2C97u, 0x0701u},
    {0x2C98u, 0x2C98u, 0x0681u},
    {0x2C99u, 0x2C99u, 0x0701u},
    {0x2C9Au, 0x2C9Au, 0x0681u},
    {0x2C9Bu, 0x2C9Bu, 0x0701u},
    {0x2C9Cu, 0x2C9Cu, 0x0681u},
    {0x2C9Du, 0x2C9Du, 0x0701u},
    {0x2C9Eu, 0x2C9Eu, 0x0681u},
    {0x2C9Fu, 0x2C9Fu, 0x0701u},
    {0x2CA0u, 0x2CA0u, 0x0681u},
    {0x2CA1u, 0x2CA1u, 0x0701u},
    {0x2CA2u, 0x2CA2u, 0x0681u},
    {0x2CA3u, 0x2CA3u, 0x0701u},
    {0x2CA4u, 0x2CA4u, 0x0681u},
    {0x2CA5u, 0x2CA5u, 0x0701u},
    {0x2CA6u, 0x2CA6u, 0x0681u},
    {0x2CA7u, 0x2CA7u, 0x0701u},
    {0x2CA8u, 0x2CA8u, 0x0681u},
    {0x2CA9u, 0x2CA9u, 0x0701u},
    {0x2CAAu, 0x2CAAu, 0x0681u},
    {0x2CABu, 0x2CABu, 0x0701u},
    {0x2CACu, 0x2CACu, 0x0681u},
    {0x2CADu, 0x2CADu, 0x0701u},
    {0x2CAEu, 0x2CAEu, 0x0681u},
    {0x2CAFu, 0x2CAFu, 0x0701u},
    {0x2CB0u, 0x2CB0u, 0x0681u},
    {0x2CB1u, 0x2CB1u, 0x0701u},
    {0x2CB2u, 0x2CB2u, 0x0681u},
    {0x2CB3u, 0x2CB3u, 0x0701u},
    {0x2CB4u, 0x2CB4u, 0x0681u},
    {0x2CB5u, 0x2CB5u, 0x0701u},
    {0x2CB6u, 0x2CB6u, 0x0681u},
    {0x2CB7u, 0x2CB7u, 0x0701u},
    {0x2CB8u, 0x2CB8u, 0x0681u},
    {0x2CB9u, 0x2CB9u, 0x0701u},
    {0x2CBAu, 0x2CBAu, 0x0681u},
    {0x2CBBu, 0x2CBBu, 0x0701u},
    {0x2CBCu, 0x2CBCu, 0x0681u},
    {0x2CBDu, 0x2CBDu, 0x0701u},
    {0x2CBEu, 0x2CBEu, 0x0681u},
    {0x2CBFu, 0x2CBFu, 0x0701u},
    {0x2CC0u, 0x2CC0u, 0x0681u},
    {0x2CC1u, 0x2CC1u, 0x0701u},
    {0x2CC2u, 0x2CC2u, 0x0681u},
    {0x2CC3u, 0x2CC3u, 0x0701u},
    {0x2CC4u, 0x2CC4u, 0x0681u},
    {0x2CC5u, 0x2CC5u, 0x0701u},
    {0x2CC6u, 0x2CC6u, 0x0681u},
    {0x2CC7u, 0x2CC7u, 0x0701u},
    {0x2CC8u, 0x2CC8u, 0x0681u},
    {0x2CC9u, 0x2CC9u, 0x0701u},
    {0x2CCAu, 0x2CCAu, 0x0681u},
    {0x2CCBu, 0x2CCBu, 0x0701u},
    {0x2CCCu, 0x2CCCu, 0x0681u},
    {0x2CCDu, 0x2CCDu, 0x0701u},
    {0x2CCEu, 0x2CCEu, 0x0681u},
    {0x2CCFu, 0x2CCFu, 0x0701u},
    {0x2CD0u, 0x2CD0u, 0x0681u},
    {0x2CD1u, 0x2CD1u, 0x0701u},
    {0x2CD2u, 0x2CD2u, 0x0681u},
    {0x2CD3u, 0x2CD3u, 0x0701u},
    {0x2CD4u, 0x2CD4u, 0x0681u},
    {0x2CD5u, 0x2CD5u, 0x0701u},
    {0x2CD6u, 0x2CD6u, 0x0681u},
    {0x2CD7u, 0x2CD7u, 0x0701u},
    {0x2CD8u, 0x2CD8u, 0x0681u},
    {0x2CD9u, 0x2CD9u, 0x0701u},
    {0x2CDAu, 0x2CDAu, 0x0681u},
    {0x2CDBu, 0x2CDBu, 0x0701u},
    {0x2CDCu, 0x2CDCu, 0x0681u},
    {0x2CDDu, 0x2CDDu, 0x0701u},
    {0x2CDEu, 0x2CDEu, 0x0681u},
    {0x2CDFu, 0x2CDFu, 0x0701u},
    {0x2CE0u, 0x2CE0u, 0x0681u},
    {0x2CE1u, 0x2CE1u, 0x0701u},
    {0x2CE2u, 0x2CE2u, 0x0681u},
    {0x2CE3u, 0x2CE4u, 0x0701u},
    {0x2CE5u, 0x2CEAu, 0x0410u},
    {0x2CEBu, 0x2CEBu, 0x0681u},
    {0x2CECu, 0x2CECu, 0x0701u},
    {0x2CEDu, 0x2CEDu, 0x0681u},
    {0x2CEEu, 0x2CEEu, 0x0701u},
    {0x2CEFu, 0x2CF1u, 0x0402u},
    {0x2CF2u, 0x2CF2u, 0x0681u},
    {0x2CF3u, 0x2CF3u, 0x0701u},
    {0x2CF9u, 0x2CFCu, 0x0408u},
    {0x2CFDu, 0x2CFDu, 0x0404u},
    {0x2CFEu, 0x2CFFu, 0x0408u},
    {0x2D00u, 0x2D25u, 0x0701u},
    {0x2D27u, 0x2D27u, 0x0701u},
    {0x2D2Du, 0x2D2Du, 0x0701u},
    {0x2D30u, 0x2D67u, 0x0401u},
    {0x2D6Fu, 0x2D6Fu, 0x0401u},
    {0x2D70u, 0x2D70u, 0x0408u},
    {0x2D7Fu, 0x2D7Fu, 0x0402u},
    {0x2D80u, 0x2D96u, 0x0401u},
    {0x2DA0u, 0x2DA6u, 0x0401u},
    {0x2DA8u, 0x2DAEu, 0x0401u},
    {0x2DB0u, 0x2DB6u, 0x0401u},
    {0x2DB8u, 0x2DBEu, 0x0401u},
    {0x2DC0u, 0x2DC6u, 0x0401u},
    {0x2DC8u, 0x2DCEu, 0x0401u},
    {0x2DD0u, 0x2DD6u, 0x0401u},
    {0x2DD8u, 0x2DDEu, 0x0401u},
    {0x2DE0u, 0x2DFFu, 0x0402u},
    {0x2E00u, 0x2E2Eu, 0x0408u},
    {0x2E2Fu, 0x2E2Fu, 0x0401u},
    {0x2E30u, 0x2E4Fu, 0x0408u},
    {0x2E50u, 0x2E51u, 0x0410u},
    {0x2E52u, 0x2E52u, 0x0408u},
    {0x2E80u, 0x2E99u, 0x0410u},
    {0x2E9Bu, 0x2EF3u, 0x0410u},
    {0x2F00u, 0x2FD5u, 0x0410u},
    {0x2FF0u, 0x2FFBu, 0x0410u},
    {0x3000u, 0x3000u, 0x0820u},
    {0x3001u, 0x3003u, 0x0408u},
    {0x3004u, 0x3004u, 0x0410u},
    {0x3005u, 0x3006u, 0x0401u},
    {0x3007u, 0x3007u, 0x0404u},
    {0x3008u, 0x3011u, 0x0408u},
    {0x3012u, 0x3013u, 0x0410u},
    {0x3014u, 0x301Fu, 0x0408u},
    {0x3020u, 0x3020u, 0x0410u},
    {0x3021u, 0x3029u, 0x0404u},
    {0x302Au, 0x302Fu, 0x0402u},
    {0x3030u, 0x3030u, 0x0408u},
    {0x3031u, 0x3035u, 0x0401u},
    {0x3036u, 0x3037u, 0x0410u},
    {0x3038u, 0x303Au, 0x0404u},
    {0x303Bu, 0x303Cu, 0x0401u},
    {0x303Du, 0x303Du, 0x0408u},
    {0x303Eu, 0x303Fu, 0x0410u},
    {0x3041u, 0x3096u, 0x0401u},
    {0x3099u, 0x309Au, 0x0402u},
    {0x309Bu, 0x309Cu, 0x0410u},
    {0x309Du, 0x309Fu, 0x0401u},
    {0x30A0u, 0x30A0u, 0x0408u},
    {0x30A1u, 0x30FAu, 0x0401u},
    {0x30FBu, 0x30FBu, 0x0408u},
    {0x30FCu, 0x30FFu, 0x0401u},
    {0x3105u, 0x312Fu, 0x0401u},
    {0x3131u, 0x318Eu, 0x0401u},
    {0x3190u, 0x3191u, 0x0410u},
    {0x3192u, 0x3195u, 0x0404u},
    {0x3196u, 0x319Fu, 0x0410u},
    {0x31A0u, 0x31BFu, 0x0401u},
    {0x31C0u, 0x31E3u, 0x0410u},
    {0x31F0u, 0x31FFu, 0x0401u},
    {0x3200u, 0x321Eu, 0x0410u},
    {0x3220u, 0x3229u, 0x0404u},
    {0x322Au, 0x3247u, 0x0410u},
    {0x3248u, 0x324Fu, 0x0404u},
    {0x3250u, 0x3250u, 0x0410u},
    {0x3251u, 0x325Fu, 0x0404u},
    {0x3260u, 0x327Fu, 0x0410u},
    {0x3280u, 0x3289u, 0x0404u},
    {0x328Au, 0x32B0u, 0x0410u},
    {0x32B1u, 0x32BFu, 0x0404u},
    {0x32C0u, 0x33FFu, 0x0410u},
    {0x3400u, 0x3404u, 0x0401u},
    {0x3405u, 0x3405u, 0x0405u},
    {0x3406u, 0x3482u, 0x0401u},
    {0x3483u, 0x3483u, 0x0405u},
    {0x3484u, 0x3829u, 0x0401u},
    {0x382Au, 0x382Au, 0x0405u},
    {0x382Bu, 0x3B4Cu, 0x0401u},
    {0x3B4Du, 0x3B4Du, 0x0405u},
    {0x3B4Eu, 0x4DBFu, 0x0401u},
    {0x4DC0u, 0x4DFFu, 0x0410u},
    {0x4E00u, 0x4E00u, 0x0405u},
    {0x4E01u, 0x4E02u, 0x0401u},
    {0x4E03u, 0x4E03u, 0x0405u},
    {0x4E04u, 0x4E06u, 0x0401u},
    {0x4E07u, 0x4E07u, 0x0405u},
    {0x4E08u, 0x4E08u, 0x0401u},
    {0x4E09u, 0x4E09u, 0x0405u},
    {0x4E0Au, 0x4E5Cu, 0x0401u},
    {0x4E5Du, 0x4E5Du, 0x0405u},
    {0x4E5Eu, 0x4E8Bu, 0x0401u},
    {0x4E8Cu, 0x4E8Cu, 0x0405u},
    {0x4E8Du, 0x4E93u, 0x0401u},
    {0x4E94u, 0x4E94u, 0x0405u},
    {0x4E95u, 0x4E95u, 0x0401u},
    {0x4E96u, 0x4E96u, 0x0405u},
    {0x4E97u, 0x4EBEu, 0x0401u},
    {0x4EBFu, 0x4EC0u, 0x0405u},
    {0x4EC1u, 0x4EDEu, 0x0401u},
    {0x4EDFu, 0x4EDFu, 0x0405u},
    {0x4EE0u, 0x4EE7u, 0x0401u},
    {0x4EE8u, 0x4EE8u, 0x0405u},
    {0x4EE9u, 0x4F0Cu, 0x0401u},
    {0x4F0Du, 0x4F0Du, 0x0405u},
    {0x4F0Eu, 0x4F6Fu, 0x0401u},
    {0x4F70u, 0x4F70u, 0x0405u},
    {0x4F71u, 0x5103u, 0x0401u},
    {0x5104u, 0x5104u, 0x0405u},
    {0x5105u, 0x5145u, 0x0401u},
    {0x5146u, 0x5146u, 0x0405u},
    {0x5147u, 0x5168u, 0x0401u},
    {0x5169u, 0x5169u, 0x0405u},
    {0x516Au, 0x516Au, 0x0401u},
    {0x516Bu, 0x516Bu, 0x0405u},
    {0x516Cu, 0x516Cu, 0x0401u},
    {0x516Du, 0x516Du, 0x0405u},
    {0x516Eu, 0x5340u, 0x0401u},
    {0x5341u, 0x5341u, 0x0405u},
    {0x5342u, 0x5342u, 0x0401u},
    {0x5343u, 0x5345u, 0x0405u},
    {0x5346u, 0x534Bu, 0x0401u},
    {0x534Cu, 0x534Cu, 0x0405u},
    {0x534Du, 0x53C0u, 0x0401u},
    {0x53C1u, 0x53C4u, 0x0405u},
    {0x53C5u, 0x56DAu, 0x0401u},
    {0x56DBu, 0x56DBu, 0x0405u},
    {0x56DCu, 0x58F0u, 0x0401u},
    {0x58F1u, 0x58F1u, 0x0405u},
    {0x58F2u, 0x58F8u, 0x0401u},
    {0x58F9u, 0x58F9u, 0x0405u},
    {0x58FAu, 0x5E79u, 0x0401u},
    {0x5E7Au, 0x5E7Au, 0x0405u},
    {0x5E7Bu, 0x5EFDu, 0x0401u},
    {0x5EFEu, 0x5EFFu, 0x0405u},
    {0x5F00u, 0x5F0Bu, 0x0401u},
    {0x5F0Cu, 0x5F0Eu, 0x0405u},
    {0x5F0Fu, 0x5F0Fu, 0x0401u},
    {0x5F10u, 0x5F10u, 0x0405u},
    {0x5F11u, 0x62FDu, 0x0401u},
    {0x62FEu, 0x62FEu, 0x0405u},
    {0x62FFu, 0x634Bu, 0x0401u},
    {0x634Cu, 0x634Cu, 0x0405u},
    {0x634Du, 0x67D1u, 0x0401u},
    {0x67D2u, 0x67D2u, 0x0405u},
    {0x67D3u, 0x6F05u, 0x0401u},
    {0x6F06u, 0x6F06u, 0x0405u},
    {0x6F07u, 0x7395u, 0x0401u},
    {0x7396u, 0x7396u, 0x0405u},
    {0x7397u, 0x767Du, 0x0401u},
    {0x767Eu, 0x767Eu, 0x0405u},
    {0x767Fu, 0x8085u, 0x0401u},
    {0x8086u, 0x8086u, 0x0405u},
    {0x8087u, 0x842Bu, 0x0401u},
    {0x842Cu, 0x842Cu, 0x0405u},
    {0x842Du, 0x8CADu, 0x0401u},
    {0x8CAEu, 0x8CAEu, 0x0405u},
    {0x8CAFu, 0x8CB2u, 0x0401u},
    {0x8CB3u, 0x8CB3u, 0x0405u},
    {0x8CB4u, 0x8D2Fu, 0x0401u},
    {0x8D30u, 0x8D30u, 0x0405u},
    {0x8D31u, 0x9620u, 0x0401u},
    {0x9621u, 0x9621u, 0x0405u},
    {0x9622u, 0x9645u, 0x0401u},
    {0x9646u, 0x9646u, 0x0405u},
    {0x9647u, 0x964Bu, 0x0401u},
    {0x964Cu, 0x964Cu, 0x0405u},
    {0x964Du, 0x9677u, 0x0401u},
    {0x9678u, 0x9678u, 0x0405u},
    {0x9679u, 0x96F5u, 0x0401u},
    {0x96F6u, 0x96F6u, 0x0405u},
    {0x96F7u, 0x9FFCu, 0x0401u},
    {0xA000u, 0xA48Cu, 0x0401u},
    {0xA490u, 0xA4C6u, 0x0410u},
    {0xA4D0u, 0xA4FDu, 0x0401u},
    {0xA4FEu, 0xA4FFu, 0x0408u},
    {0xA500u, 0xA60Cu, 0x0401u},
    {0xA60Du, 0xA60Fu, 0x0408u},
    {0xA610u, 0xA61Fu, 0x0401u},
    {0xA620u, 0xA629u, 0x0404u},
    {0xA62Au, 0xA62Bu, 0x0401u},
    {0xA640u, 0xA640u, 0x0681u},
    {0xA641u, 0xA641u, 0x0701u},
    {0xA642u, 0xA642u, 0x0681u},
    {0xA643u, 0xA643u, 0x0701u},
    {0xA644u, 0xA644u, 0x0681u},
    {0xA645u, 0xA645u, 0x0701u},
    {0xA646u, 0xA646u, 0x0681u},
    {0xA647u, 0xA647u, 0x0701u},
    {0xA648u, 0xA648u, 0x0681u},
    {0xA649u, 0xA649u, 0x0701u},
    {0xA64Au, 0xA64Au, 0x0681u},
    {0xA64Bu, 0xA64Bu, 0x0701u},
    {0xA64Cu, 0xA64Cu, 0x0681u},
    {0xA64Du, 0xA64Du, 0x0701u},
    {0xA64Eu, 0xA64Eu, 0x0681u},
    {0xA64Fu, 0xA64Fu, 0x0701u},
    {0xA650u, 0xA650u, 0x0681u},
    {0xA651u, 0xA651u, 0x0701u},
    {0xA652u, 0xA652u, 0x0681u},
    {0xA653u, 0xA653u, 0x0701u},
    {0xA654u, 0xA654u, 0x0681u},
    {0xA655u, 0xA655u, 0x0701u},
    {0xA656u, 0xA656u, 0x0681u},
    {0xA657u, 0xA657u, 0x0701u},
    {0xA658u, 0xA658u, 0x0681u},
    {0xA659u, 0xA659u, 0x0701u},
    {0xA65Au, 0xA65Au, 0x0681u},
    {0xA65Bu, 0xA65Bu, 0x0701u},
    {0xA65Cu, 0xA65Cu, 0x0681u},
    {0xA65Du, 0xA65Du, 0x0701u},
    {0xA65Eu, 0xA65Eu, 0x0681u},
    {0xA65Fu, 0xA65Fu, 0x0701u},
    {0xA660u, 0xA660u, 0x0681u},
    {0xA661u, 0xA661u, 0x0701u},
    {0xA662u, 0xA662u, 0x0681u},
    {0xA663u, 0xA663u, 0x0701u},
    {0xA664u, 0xA664u, 0x0681u},
    {0xA665u, 0xA665u, 0x0701u},
    {0xA666u, 0xA666u, 0x0681u},
    {0xA667u, 0xA667u, 0x0701u},
    {0xA668u, 0xA668u, 0x0681u},
    {0xA669u, 0xA669u, 0x0701u},
    {0xA66Au, 0xA66Au, 0x0681u},
    {0xA66Bu, 0xA66Bu, 0x0701u},
    {0xA66Cu, 0xA66Cu, 0x0681u},
    {0xA66Du, 0xA66Du, 0x0701u},
    {0xA66Eu, 0xA66Eu, 0x0401u},
    {0xA66Fu, 0xA672u, 0x0402u},
    {0xA673u, 0xA673u, 0x0408u},
    {0xA674u, 0xA67Du, 0x0402u},
    {0xA67Eu, 0xA67Eu, 0x0408u},
    {0xA67Fu, 0xA67Fu, 0x0401u},
    {0xA680u, 0xA680u, 0x0681u},
    {0xA681u, 0xA681u, 0x0701u},
    {0xA682u, 0xA682u, 0x0681u},
    {0xA683u, 0xA683u, 0x0701u},
    {0xA684u, 0xA684u, 0x0681u},
    {0xA685u, 0xA685u, 0x0701u},
    {0xA686u, 0xA686u, 0x0681u},
    {0xA687u, 0xA687u, 0x0701u},
    {0xA688u, 0xA688u, 0x0681u},
    {0xA689u, 0xA689u, 0x0701u},
    {0xA68Au, 0xA68Au, 0x0681u},
    {0xA68Bu, 0xA68Bu, 0x0701u},
    {0xA68Cu, 0xA68Cu, 0x0681u},
    {0xA68Du, 0xA68Du, 0x0701u},
    {0xA68Eu, 0xA68Eu, 0x0681u},
    {0xA68Fu, 0xA68Fu, 0x0701u},
    {0xA690u, 0xA690u, 0x0681u},
    {0xA691u, 0xA691u, 0x0701u},
    {0xA692u, 0xA692u, 0x0681u},
    {0xA693u, 0xA693u, 0x0701u},
    {0xA694u, 0xA694u, 0x0681u},
    {0xA695u, 0xA695u, 0x0701u},
    {0xA696u, 0xA696u, 0x0681u},
    {0xA697u, 0xA697u, 0x0701u},
    {0xA698u, 0xA698u, 0x0681u},
    {0xA699u, 0xA699u, 0x0701u},
    {0xA69Au, 0xA69Au, 0x0681u},
    {0xA69Bu, 0xA69Du, 0x0701u},
    {0xA69Eu, 0xA69Fu, 0x0402u},
    {0xA6A0u, 0xA6E5u, 0x0401u},
    {0xA6E6u, 0xA6EFu, 0x0404u},
    {0xA6F0u, 0xA6F1u, 0x0402u},
    {0xA6F2u, 0xA6F7u, 0x0408u},
    {0xA700u, 0xA716u, 0x0410u},
    {0xA717u, 0xA71Fu, 0x0401u},
    {0xA720u, 0xA721u, 0x0410u},
    {0xA722u, 0xA722u, 0x0681u},
    {0xA723u, 0xA723u, 0x0701u},
    {0xA724u, 0xA724u, 0x0681u},
    {0xA725u, 0xA725u, 0x0701u},
    {0xA726u, 0xA726u, 0x0681u},
    {0xA727u, 0xA727u, 0x0701u},
    {0xA728u, 0xA728u, 0x0681u},
    {0xA729u, 0xA729u, 0x0701u},
    {0xA72Au, 0xA72Au, 0x0681u},
    {0xA72Bu, 0xA72Bu, 0x0701u},
    {0xA72Cu, 0xA72Cu, 0x0681u},
    {0xA72Du, 0xA72Du, 0x0701u},
    {0xA72Eu, 0xA72Eu, 0x0681u},
    {0xA72Fu, 0xA731u, 0x0701u},
    {0xA732u, 0xA732u, 0x0681u},
    {0xA733u, 0xA733u, 0x0701u},
    {0xA734u, 0xA734u, 0x0681u},
    {0xA735u, 0xA735u, 0x0701u},
    {0xA736u, 0xA736u, 0x0681u},
    {0xA737u, 0xA737u, 0x0701u},
    {0xA738u, 0xA738u, 0x0681u},
    {0xA739u, 0xA739u, 0x0701u},
    {0xA73Au, 0xA73Au, 0x0681u},
    {0xA73Bu, 0xA73Bu, 0x0701u},
    {0xA73Cu, 0xA73Cu, 0x0681u},
    {0xA73Du, 0xA73Du, 0x0701u},
    {0xA73Eu, 0xA73Eu, 0x0681u},
    {0xA73Fu, 0xA73Fu, 0x0701u},
    {0xA740u, 0xA740u, 0x0681u},
    {0xA741u, 0xA741u, 0x0701u},
    {0xA742u, 0xA742u, 0x0681u},
    {0xA743u, 0xA743u, 0x0701u},
    {0xA744u, 0xA744u, 0x0681u},
    {0xA745u, 0xA745u, 0x0701u},
    {0xA746u, 0xA746u, 0x0681u},
    {0xA747u, 0xA747u, 0x0701u},
    {0xA748u, 0xA748u, 0x0681u},
    {0xA749u, 0xA749u, 0x0701u},
    {0xA74Au, 0xA74Au, 0x0681u},
    {0xA74Bu, 0xA74Bu, 0x0701u},
    {0xA74Cu, 0xA74Cu, 0x0681u},
    {0xA74Du, 0xA74Du, 0x0701u},
    {0xA74Eu, 0xA74Eu, 0x0681u},
    {0xA74Fu, 0xA74Fu, 0x0701u},
    {0xA750u, 0xA750u, 0x0681u},
    {0xA751u, 0xA751u, 0x0701u},
    {0xA752u, 0xA752u, 0x0681u},
    {0xA753u, 0xA753u, 0x0701u},
    {0xA754u, 0xA754u, 0x0681u},
    {0xA755u, 0xA755u, 0x0701u},
    {0xA756u, 0xA756u, 0x0681u},
    {0xA757u, 0xA757u, 0x0701u},
    {0xA758u, 0xA758u, 0x0681u},
    {0xA759u, 0xA759u, 0x0701u},
    {0xA75Au, 0xA75Au, 0x0681u},
    {0xA75Bu, 0xA75Bu, 0x0701u},
    {0xA75Cu, 0xA75Cu, 0x0681u},
    {0xA75Du, 0xA75Du, 0x0701u},
    {0xA75Eu, 0xA75Eu, 0x0681u},
    {0xA75Fu, 0xA75Fu, 0x0701u},
    {0xA760u, 0xA760u, 0x0681u},
    {0xA761u, 0xA761u, 0x0701u},
    {0xA762u, 0xA762u, 0x0681u},
    {0xA763u, 0xA763u, 0x0701u},
    {0xA764u, 0xA764u, 0x0681u},
    {0xA765u, 0xA765u, 0x0701u},
    {0xA766u, 0xA766u, 0x0681u},
    {0xA767u, 0xA767u, 0x0701u},
    {0xA768u, 0xA768u, 0x0681u},
    {0xA769u, 0xA769u, 0x0701u},
    {0xA76Au, 0xA76Au, 0x0681u},
    {0xA76Bu, 0xA76Bu, 0x0701u},
    {0xA76Cu, 0xA76Cu, 0x0681u},
    {0xA76Du, 0xA76Du, 0x0701u},
    {0xA76Eu, 0xA76Eu, 0x0681u},
    {0xA76Fu, 0xA778u, 0x0701u},
    {0xA779u, 0xA779u, 0x0681u},
    {0xA77Au, 0xA77Au, 0x0701u},
    {0xA77Bu, 0xA77Bu, 0x0681u},
    {0xA77Cu, 0xA77Cu, 0x0701u},
    {0xA77Du, 0xA77Eu, 0x0681u},
    {0xA77Fu, 0xA77Fu, 0x0701u},
    {0xA780u, 0xA780u, 0x0681u},
    {0xA781u, 0xA781u, 0x0701u},
    {0xA782u, 0xA782u, 0x0681u},
    {0xA783u, 0xA783u, 0x0701u},
    {0xA784u, 0xA784u, 0x0681u},
    {0xA785u, 0xA785u, 0x0701u},
    {0xA786u, 0xA786u, 0x0681u},
    {0xA787u, 0xA787u, 0x0701u},
    {0xA788u, 0xA788u, 0x0401u},
    {0xA789u, 0xA78Au, 0x0410u},
    {0xA78Bu, 0xA78Bu, 0x0681u},
    {0xA78Cu, 0xA78Cu, 0x0701u},
    {0xA78Du, 0xA78Du, 0x0681u},
    {0xA78Eu, 0xA78Eu, 0x0701u},
    {0xA78Fu, 0xA78Fu, 0x0401u},
    {0xA790u, 0xA790u, 0x0681u},
    {0xA791u, 0xA791u, 0x0701u},
    {0xA792u, 0xA792u, 0x0681u},
    {0xA793u, 0xA795u, 0x0701u},
    {0xA796u, 0xA796u, 0x0681u},
    {0xA797u, 0xA797u, 0x0701u},
    {0xA798u, 0xA798u, 0x0681u},
    {0xA799u, 0xA799u, 0x0701u},
    {0xA79Au, 0xA79Au, 0x0681u},
    {0xA79Bu, 0xA79Bu, 0x0701u},
    {0xA79Cu, 0xA79Cu, 0x0681u},
    {0xA79Du, 0xA79Du, 0x0701u},
    {0xA79Eu, 0xA79Eu, 0x0681u},
    {0xA79Fu, 0xA79Fu, 0x0701u},
    {0xA7A0u, 0xA7A0u, 0x0681u},
    {0xA7A1u, 0xA7A1u, 0x0701u},
    {0xA7A2u, 0xA7A2u, 0x0681u},
    {0xA7A3u, 0xA7A3u, 0x0701u},
    {0xA7A4u, 0xA7A4u, 0x0681u},
    {0xA7A5u, 0xA7A5u, 0x0701u},
    {0xA7A6u, 0xA7A6u, 0x0681u},
    {0xA7A7u, 0xA7A7u, 0x0701u},
    {0xA7A8u, 0xA7A8u, 0x0681u},
    {0xA7A9u, 0xA7A9u, 0x0701u},
    {0xA7AAu, 0xA7AEu, 0x0681u},
    {0xA7AFu, 0xA7AFu, 0x0701u},
    {0xA7B0u, 0xA7B4u, 0x0681u},
    {0xA7B5u, 0xA7B5u, 0x0701u},
    {0xA7B6u, 0xA7B6u, 0x0681u},
    {0xA7B7u, 0xA7B7u, 0x0701u},
    {0xA7B8u, 0xA7B8u, 0x0681u},
    {0xA7B9u, 0xA7B9u, 0x0701u},
    {0xA7BAu, 0xA7BAu, 0x0681u},
    {0xA7BBu, 0xA7BBu, 0x0701u},
    {0xA7BCu, 0xA7BCu, 0x0681u},
    {0xA7BDu, 0xA7BDu, 0x0701u},
    {0xA7BEu, 0xA7BEu, 0x0681u},
    {0xA7BFu, 0xA7BFu, 0x0701u},
    {0xA7C2u, 0xA7C2u, 0x0681u},
    {0xA7C3u, 0xA7C3u, 0x0701u},
    {0xA7C4u, 0xA7C7u, 0x0681u},
    {0xA7C8u, 0xA7C8u, 0x0701u},
    {0xA7C9u, 0xA7C9u, 0x0681u},
    {0xA7CAu, 0xA7CAu, 0x0701u},
    {0xA7F5u, 0xA7F5u, 0x0681u},
    {0xA7F6u, 0xA7F6u, 0x0701u},
    {0xA7F7u, 0xA7F7u, 0x0401u},
    {0xA7F8u, 0xA7FAu, 0x0701u},
    {0xA7FBu, 0xA801u, 0x0401u},
    {0xA802u, 0xA802u, 0x0402u},
    {0xA803u, 0xA805u, 0x0401u},
    {0xA806u, 0xA806u, 0x0402u},
    {0xA807u, 0xA80Au, 0x0401u},
    {0xA80Bu, 0xA80Bu, 0x0402u},
    {0xA80Cu, 0xA822u, 0x0401u},
    {0xA823u, 0xA827u, 0x0402u},
    {0xA828u, 0xA82Bu, 0x0410u},
    {0xA82Cu, 0xA82Cu, 0x0402u},
    {0xA830u, 0xA835u, 0x0404u},
    {0xA836u, 0xA839u, 0x0410u},
    {0xA840u, 0xA873u, 0x0401u},
    {0xA874u, 0xA877u, 0x0408u},
    {0xA880u, 0xA881u, 0x0402u},
    {0xA882u, 0xA8B3u, 0x0401u},
    {0xA8B4u, 0xA8C5u, 0x0402u},
    {0xA8CEu, 0xA8CFu, 0x0408u},
    {0xA8D0u, 0xA8D9u, 0x0404u},
    {0xA8E0u, 0xA8F1u, 0x0402u},
    {0xA8F2u, 0xA8F7u, 0x0401u},
    {0xA8F8u, 0xA8FAu, 0x0408u},
    {0xA8FBu, 0xA8FBu, 0x0401u},
    {0xA8FCu, 0xA8FCu, 0x0408u},
    {0xA8FDu, 0xA8FEu, 0x0401u},
    {0xA8FFu, 0xA8FFu, 0x0402u},
    {0xA900u, 0xA909u, 0x0404u},
    {0xA90Au, 0xA925u, 0x0401u},
    {0xA926u, 0xA92Du, 0x0402u},
    {0xA92Eu, 0xA92Fu, 0x0408u},
    {0xA930u, 0xA946u, 0x0401u},
    {0xA947u, 0xA953u, 0x0402u},
    {0xA95Fu, 0xA95Fu, 0x0408u},
    {0xA960u, 0xA97Cu, 0x0401u},
    {0xA980u, 0xA983u, 0x0402u},
    {0xA984u, 0xA9B2u, 0x0401u},
    {0xA9B3u, 0xA9C0u, 0x0402u},
    {0xA9C1u, 0xA9CDu, 0x0408u},
    {0xA9CFu, 0xA9CFu, 0x0401u},
    {0xA9D0u, 0xA9D9u, 0x0404u},
    {0xA9DEu, 0xA9DFu, 0x0408u},
    {0xA9E0u, 0xA9E4u, 0x0401u},
    {0xA9E5u, 0xA9E5u, 0x0402u},
    {0xA9E6u, 0xA9EFu, 0x0401u},
    {0xA9F0u, 0xA9F9u, 0x0404u},
    {0xA9FAu, 0xA9FEu, 0x0401u},
    {0xAA00u, 0xAA28u, 0x0401u},
    {0xAA29u, 0xAA36u, 0x0402u},
    {0xAA40u, 0xAA42u, 0x0401u},
    {0xAA43u, 0xAA43u, 0x0402u},
    {0xAA44u, 0xAA4Bu, 0x0401u},
    {0xAA4Cu, 0xAA4Du, 0x0402u},
    {0xAA50u, 0xAA59u, 0x0404u},
    {0xAA5Cu, 0xAA5Fu, 0x0408u},
    {0xAA60u, 0xAA76u, 0x0401u},
    {0xAA77u, 0xAA79u, 0x0410u},
    {0xAA7Au, 0xAA7Au, 0x0401u},
    {0xAA7Bu, 0xAA7Du, 0x0402u},
    {0xAA7Eu, 0xAAAFu, 0x0401u},
    {0xAAB0u, 0xAAB0u, 0x0402u},
    {0xAAB1u, 0xAAB1u, 0x0401u},
    {0xAAB2u, 0xAAB4u, 0x0402u},
    {0xAAB5u, 0xAAB6u, 0x0401u},
    {0xAAB7u, 0xAAB8u, 0x0402u},
    {0xAAB9u, 0xAABDu, 0x0401u},
    {0xAABEu, 0xAABFu, 0x0402u},
    {0xAAC0u, 0xAAC0u, 0x0401u},
    {0xAAC1u, 0xAAC1u, 0x0402u},
    {0xAAC2u, 0xAAC2u, 0x0401u},
    {0xAADBu, 0xAADDu, 0x0401u},
    {0xAADEu, 0xAADFu, 0x0408u},
    {0xAAE0u, 0xAAEAu, 0x0401u},
    {0xAAEBu, 0xAAEFu, 0x0402u},
    {0xAAF0u, 0xAAF1u, 0x0408u},
    {0xAAF2u, 0xAAF4u, 0x0401u},
    {0xAAF5u, 0xAAF6u, 0x0402u},
    {0xAB01u, 0xAB06u, 0x0401u},
    {0xAB09u, 0xAB0Eu, 0x0401u},
    {0xAB11u, 0xAB16u, 0x0401u},
    {0xAB20u, 0xAB26u, 0x0401u},
    {0xAB28u, 0xAB2Eu, 0x0401u},
    {0xAB30u, 0xAB5Au, 0x0701u},
    {0xAB5Bu, 0xAB5Bu, 0x0410u},
    {0xAB5Cu, 0xAB68u, 0x0701u},
    {0xAB69u, 0xAB69u, 0x0401u},
    {0xAB6Au, 0xAB6Bu, 0x0410u},
    {0xAB70u, 0xABBFu, 0x0701u},
    {0xABC0u, 0xABE2u, 0x0401u},
    {0xABE3u, 0xABEAu, 0x0402u},
    {0xABEBu, 0xABEBu, 0x0408u},
    {0xABECu, 0xABEDu, 0x0402u},
    {0xABF0u, 0xABF9u, 0x0404u},
    {0xAC00u, 0xD7A3u, 0x0401u},
    {0xD7B0u, 0xD7C6u, 0x0401u},
    {0xD7CBu, 0xD7FBu, 0x0401u},
    {0xF900u, 0xF96Au, 0x0401u},
    {0xF96Bu, 0xF96Bu, 0x0405u},
    {0xF96Cu, 0xF972u, 0x0401u},
    {0xF973u, 0xF973u, 0x0405u},
    {0xF974u, 0xF977u, 0x0401u},
    {0xF978u, 0xF978u, 0x0405u},
    {0xF979u, 0xF9B1u, 0x0401u},
    {0xF9B2u, 0xF9B2u, 0x0405u},
    {0xF9B3u, 0xF9D0u, 0x0401u},
    {0xF9D1u, 0xF9D1u, 0x0405u},
    {0xF9D2u, 0xF9D2u, 0x0401u},
    {0xF9D3u, 0xF9D3u, 0x0405u},
    {0xF9D4u, 0xF9FCu, 0x0401u},
    {0xF9FDu, 0xF9FDu, 0x0405u},
    {0xF9FEu, 0xFA6Du, 0x0401u},
    {0xFA70u, 0xFAD9u, 0x0401u},
    {0xFB00u, 0xFB06u, 0x0701u},
    {0xFB13u, 0xFB17u, 0x0701u},
    {0xFB1Du, 0xFB1Du, 0x0401u},
    {0xFB1Eu, 0xFB1Eu, 0x0402u},
    {0xFB1Fu, 0xFB28u, 0x0401u},
    {0xFB29u, 0xFB29u, 0x0410u},
    {0xFB2Au, 0xFB36u, 0x0401u},
    {0xFB38u, 0xFB3Cu, 0x0401u},
    {0xFB3Eu, 0xFB3Eu, 0x0401u},
    {0xFB40u, 0xFB41u, 0x0401u},
    {0xFB43u, 0xFB44u, 0x0401u},
    {0xFB46u, 0xFBB1u, 0x0401u},
    {0xFBB2u, 0xFBC1u, 0x0410u},
    {0xFBD3u, 0xFD3Du, 0x0401u},
    {0xFD3Eu, 0xFD3Fu, 0x0408u},
    {0xFD50u, 0xFD8Fu, 0x0401u},
    {0xFD92u, 0xFDC7u, 0x0401u},
    {0xFDF0u, 0xFDFBu, 0x0401u},
    {0xFDFCu, 0xFDFDu, 0x0410u},
    {0xFE00u, 0xFE0Fu, 0x0402u},
    {0xFE10u, 0xFE19u, 0x0408u},
    {0xFE20u, 0xFE2Fu, 0x0402u},
    {0xFE30u, 0xFE52u, 0x0408u},
    {0xFE54u, 0xFE61u, 0x0408u},
    {0xFE62u, 0xFE62u, 0x0410u},
    {0xFE63u, 0xFE63u, 0x0408u},
    {0xFE64u, 0xFE66u, 0x0410u},
    {0xFE68u, 0xFE68u, 0x0408u},
    {0xFE69u, 0xFE69u, 0x0410u},
    {0xFE6Au, 0xFE6Bu, 0x0408u},
    {0xFE70u, 0xFE74u, 0x0401u},
    {0xFE76u, 0xFEFCu, 0x0401u},
    {0xFF01u, 0xFF03u, 0x0408u},
    {0xFF04u, 0xFF04u, 0x0410u},
    {0xFF05u, 0xFF0Au, 0x0408u},
    {0xFF0Bu, 0xFF0Bu, 0x0410u},
    {0xFF0Cu, 0xFF0Fu, 0x0408u},
    {0xFF10u, 0xFF19u, 0x0404u},
    {0xFF1Au, 0xFF1Bu, 0x0408u},
    {0xFF1Cu, 0xFF1Eu, 0x0410u},
    {0xFF1Fu, 0xFF20u, 0x0408u},
    {0xFF21u, 0xFF3Au, 0x0681u},
    {0xFF3Bu, 0xFF3Du, 0x0408u},
    {0xFF3Eu, 0xFF3Eu, 0x0410u},
    {0xFF3Fu, 0xFF3Fu, 0x0408u},
    {0xFF40u, 0xFF40u, 0x0410u},
    {0xFF41u, 0xFF5Au, 0x0701u},
    {0xFF5Bu, 0xFF5Bu, 0x0408u},
    {0xFF5Cu, 0xFF5Cu, 0x0410u},
    {0xFF5Du, 0xFF5Du, 0x0408u},
    {0xFF5Eu, 0xFF5Eu, 0x0410u},
    {0xFF5Fu, 0xFF65u, 0x0408u},
    {0xFF66u, 0xFFBEu, 0x0401u},
    {0xFFC2u, 0xFFC7u, 0x0401u},
    {0xFFCAu, 0xFFCFu, 0x0401u},
    {0xFFD2u, 0xFFD7u, 0x0401u},
    {0xFFDAu, 0xFFDCu, 0x0401u},
    {0xFFE0u, 0xFFE6u, 0x0410u},
    {0xFFE8u, 0xFFEEu, 0x0410u},
    {0xFFFCu, 0xFFFDu, 0x0410u},
    {0x10000u, 0x1000Bu, 0x0401u},
    {0x1000Du, 0x10026u, 0x0401u},
    {0x10028u, 0x1003Au, 0x0401u},
    {0x1003Cu, 0x1003Du, 0x0401u},
    {0x1003Fu, 0x1004Du, 0x0401u},
    {0x10050u, 0x1005Du, 0x0401u},
    {0x10080u, 0x100FAu, 0x0401u},
    {0x10100u, 0x10102u, 0x0408u},
    {0x10107u, 0x10133u, 0x0404u},
    {0x10137u, 0x1013Fu, 0x0410u},
    {0x10140u, 0x10178u, 0x0404u},
    {0x10179u, 0x10189u, 0x0410u},
    {0x1018Au, 0x1018Bu, 0x0404u},
    {0x1018Cu, 0x1018Eu, 0x0410u},
    {0x10190u, 0x1019Cu, 0x0410u},
    {0x101A0u, 0x101A0u, 0x0410u},
    {0x101D0u, 0x101FCu, 0x0410u},
    {0x101FDu, 0x101FDu, 0x0402u},
    {0x10280u, 0x1029Cu, 0x0401u},
    {0x102A0u, 0x102D0u, 0x0401u},
    {0x102E0u, 0x102E0u, 0x0402u},
    {0x102E1u, 0x102FBu, 0x0404u},
    {0x10300u, 0x1031Fu, 0x0401u},
    {0x10320u, 0x10323u, 0x0404u},
    {0x1032Du, 0x10340u, 0x0401u},
    {0x10341u, 0x10341u, 0x0404u},
    {0x10342u, 0x10349u, 0x0401u},
    {0x1034Au, 0x1034Au, 0x0404u},
    {0x10350u, 0x10375u, 0x0401u},
    {0x10376u, 0x1037Au, 0x0402u},
    {0x10380u, 0x1039Du, 0x0401u},
    {0x1039Fu, 0x1039Fu, 0x0408u},
    {0x103A0u, 0x103C3u, 0x0401u},
    {0x103C8u, 0x103CFu, 0x0401u},
    {0x103D0u, 0x103D0u, 0x0408u},
    {0x103D1u, 0x103D5u, 0x0404u},
    {0x10400u, 0x10427u, 0x0681u},
    {0x10428u, 0x1044Fu, 0x0701u},
    {0x10450u, 0x1049Du, 0x0401u},
    {0x104A0u, 0x104A9u, 0x0404u},
    {0x104B0u, 0x104D3u, 0x0681u},
    {0x104D8u, 0x104FBu, 0x0701u},
    {0x10500u, 0x10527u, 0x0401u},
    {0x10530u, 0x10563u, 0x0401u},
    {0x1056Fu, 0x1056Fu, 0x0408u},
    {0x10600u, 0x10736u, 0x0401u},
    {0x10740u, 0x10755u, 0x0401u},
    {0x10760u, 0x10767u, 0x0401u},
    {0x10800u, 0x10805u, 0x0401u},
    {0x10808u, 0x10808u, 0x0401u},
    {0x1080Au, 0x10835u, 0x0401u},
    {0x10837u, 0x10838u, 0x0401u},
    {0x1083Cu, 0x1083Cu, 0x0401u},
    {0x1083Fu, 0x10855u, 0x0401u},
    {0x10857u, 0x10857u, 0x0408u},
    {0x10858u, 0x1085Fu, 0x0404u},
    {0x10860u, 0x10876u, 0x0401u},
    {0x10877u, 0x10878u, 0x0410u},
    {0x10879u, 0x1087Fu, 0x0404u},
    {0x10880u, 0x1089Eu, 0x0401u},
    {0x108A7u, 0x108AFu, 0x0404u},
    {0x108E0u, 0x108F2u, 0x0401u},
    {0x108F4u, 0x108F5u, 0x0401u},
    {0x108FBu, 0x108FFu, 0x0404u},
    {0x10900u, 0x10915u, 0x0401u},
    {0x10916u, 0x1091Bu, 0x0404u},
    {0x1091Fu, 0x1091Fu, 0x0408u},
    {0x10920u, 0x10939u, 0x0401u},
    {0x1093Fu, 0x1093Fu, 0x0408u},
    {0x10980u, 0x109B7u, 0x0401u},
    {0x109BCu, 0x109BDu, 0x0404u},
    {0x109BEu, 0x109BFu, 0x0401u},
    {0x109C0u, 0x109CFu, 0x0404u},
    {0x109D2u, 0x109FFu, 0x0404u},
    {0x10A00u, 0x10A00u, 0x0401u},
    {0x10A01u, 0x10A03u, 0x0402u},
    {0x10A05u, 0x10A06u, 0x0402u},
    {0x10A0Cu, 0x10A0Fu, 0x0402u},
    {0x10A10u, 0x10A13u, 0x0401u},
    {0x10A15u, 0x10A17u, 0x0401u},
    {0x10A19u, 0x10A35u, 0x0401u},
    {0x10A38u, 0x10A3Au, 0x0402u},
    {0x10A3Fu, 0x10A3Fu, 0x0402u},
    {0x10A40u, 0x10A48u, 0x0404u},
    {0x10A50u, 0x10A58u, 0x0408u},
    {0x10A60u, 0x10A7Cu, 0x0401u},
    {0x10A7Du, 0x10A7Eu, 0x0404u},
    {0x10A7Fu, 0x10A7Fu, 0x0408u},
    {0x10A80u, 0x10A9Cu, 0x0401u},
    {0x10A9Du, 0x10A9Fu, 0x0404u},
    {0x10AC0u, 0x10AC7u, 0x0401u},
    {0x10AC8u, 0x10AC8u, 0x0410u},
    {0x10AC9u, 0x10AE4u, 0x0401u},
    {0x10AE5u, 0x10AE6u, 0x0402u},
    {0x10AEBu, 0x10AEFu, 0x0404u},
    {0x10AF0u, 0x10AF6u, 0x0408u},
    {0x10B00u, 0x10B35u, 0x0401u},
    {0x10B39u, 0x10B3Fu, 0x0408u},
    {0x10B40u, 0x10B55u, 0x0401u},
    {0x10B58u, 0x10B5Fu, 0x0404u},
    {0x10B60u, 0x10B72u, 0x0401u},
    {0x10B78u, 0x10B7Fu, 0x0404u},
    {0x10B80u, 0x10B91u, 0x0401u},
    {0x10B99u, 0x10B9Cu, 0x0408u},
    {0x10BA9u, 0x10BAFu, 0x0404u},
    {0x10C00u, 0x10C48u, 0x0401u},
    {0x10C80u, 0x10CB2u, 0x0681u},
    {0x10CC0u, 0x10CF2u, 0x0701u},
    {0x10CFAu, 0x10CFFu, 0x0404u},
    {0x10D00u, 0x10D23u, 0x0401u},
    {0x10D24u, 0x10D27u, 0x0402u},
    {0x10D30u, 0x10D39u, 0x0404u},
    {0x10E60u, 0x10E7Eu, 0x0404u},
    {0x10E80u, 0x10EA9u, 0x0401u},
    {0x10EABu, 0x10EACu, 0x0402u},
    {0x10EADu, 0x10EADu, 0x0408u},
    {0x10EB0u, 0x10EB1u, 0x0401u},
    {0x10F00u, 0x10F1Cu, 0x0401u},
    {0x10F1Du, 0x10F26u, 0x0404u},
    {0x10F27u, 0x10F27u, 0x0401u},
    {0x10F30u, 0x10F45u, 0x0401u},
    {0x10F46u, 0x10F50u, 0x0402u},
    {0x10F51u, 0x10F54u, 0x0404u},
    {0x10F55u, 0x10F59u, 0x0408u},
    {0x10FB0u, 0x10FC4u, 0x0401u},
    {0x10FC5u, 0x10FCBu, 0x0404u},
    {0x10FE0u, 0x10FF6u, 0x0401u},
    {0x11000u, 0x11002u, 0x0402u},
    {0x11003u, 0x11037u, 0x0401u},
    {0x11038u, 0x11046u, 0x0402u},
    {0x11047u, 0x1104Du, 0x0408u},
    {0x11052u, 0x1106Fu, 0x0404u},
    {0x1107Fu, 0x11082u, 0x0402u},
    {0x11083u, 0x110AFu, 0x0401u},
    {0x110B0u, 0x110BAu, 0x0402u},
    {0x110BBu, 0x110BCu, 0x0408u},
    {0x110BEu, 0x110C1u, 0x0408u},
    {0x110D0u, 0x110E8u, 0x0401u},
    {0x110F0u, 0x110F9u, 0x0404u},
    {0x11100u, 0x11102u, 0x0402u},
    {0x11103u, 0x11126u, 0x0401u},
    {0x11127u, 0x11134u, 0x0402u},
    {0x11136u, 0x1113Fu, 0x0404u},
    {0x11140u, 0x11143u, 0x0408u},
    {0x11144u, 0x11144u, 0x0401u},
    {0x11145u, 0x11146u, 0x0402u},
    {0x11147u, 0x11147u, 0x0401u},
    {0x11150u, 0x11172u, 0x0401u},
    {0x11173u, 0x11173u, 0x0402u},
    {0x11174u, 0x11175u, 0x0408u},
    {0x11176u, 0x11176u, 0x0401u},
    {0x11180u, 0x11182u, 0x0402u},
    {0x11183u, 0x111B2u, 0x0401u},
    {0x111B3u, 0x111C0u, 0x0402u},
    {0x111C1u, 0x111C4u, 0x0401u},
    {0x111C5u, 0x111C8u, 0x0408u},
    {0x111C9u, 0x111CCu, 0x0402u},
    {0x111CDu, 0x111CDu, 0x0408u},
    {0x111CEu, 0x111CFu, 0x0402u},
    {0x111D0u, 0x111D9u, 0x0404u},
    {0x111DAu, 0x111DAu, 0x0401u},
    {0x111DBu, 0x111DBu, 0x0408u},
    {0x111DCu, 0x111DCu, 0x0401u},
    {0x111DDu, 0x111DFu, 0x0408u},
    {0x111E1u, 0x111F4u, 0x0404u},
    {0x11200u, 0x11211u, 0x0401u},
    {0x11213u, 0x1122Bu, 0x0401u},
    {0x1122Cu, 0x11237u, 0x0402u},
    {0x11238u, 0x1123Du, 0x0408u},
    {0x1123Eu, 0x1123Eu, 0x0402u},
    {0x11280u, 0x11286u, 0x0401u},
    {0x11288u, 0x11288u, 0x0401u},
    {0x1128Au, 0x1128Du, 0x0401u},
    {0x1128Fu, 0x1129Du, 0x0401u},
    {0x1129Fu, 0x112A8u, 0x0401u},
    {0x112A9u, 0x112A9u, 0x0408u},
    {0x112B0u, 0x112DEu, 0x0401u},
    {0x112DFu, 0x112EAu, 0x0402u},
    {0x112F0u, 0x112F9u, 0x0404u},
    {0x11300u, 0x11303u, 0x0402u},
    {0x11305u, 0x1130Cu, 0x0401u},
    {0x1130Fu, 0x11310u, 0x0401u},
    {0x11313u, 0x11328u, 0x0401u},
    {0x1132Au, 0x11330u, 0x0401u},
    {0x11332u, 0x11333u, 0x0401u},
    {0x11335u, 0x11339u, 0x0401u},
    {0x1133Bu, 0x1133Cu, 0x0402u},
    {0x1133Du, 0x1133Du, 0x0401u},
    {0x1133Eu, 0x11344u, 0x0402u},
    {0x11347u, 0x11348u, 0x0402u},
    {0x1134Bu, 0x1134Du, 0x0402u},
    {0x11350u, 0x11350u, 0x0401u},
    {0x11357u, 0x11357u, 0x0402u},
    {0x1135Du, 0x11361u, 0x0401u},
    {0x11362u, 0x11363u, 0x0402u},
    {0x11366u, 0x1136Cu, 0x0402u},
    {0x11370u, 0x11374u, 0x0402u},
    {0x11400u, 0x11434u, 0x0401u},
    {0x11435u, 0x11446u, 0x0402u},
    {0x11447u, 0x1144Au, 0x0401u},
    {0x1144Bu, 0x1144Fu, 0x0408u},
    {0x11450u, 0x11459u, 0x0404u},
    {0x1145Au, 0x1145Bu, 0x0408u},
    {0x1145Du, 0x1145Du, 0x0408u},
    {0x1145Eu, 0x1145Eu, 0x0402u},
    {0x1145Fu, 0x11461u, 0x0401u},
    {0x11480u, 0x114AFu, 0x0401u},
    {0x114B0u, 0x114C3u, 0x0402u},
    {0x114C4u, 0x114C5u, 0x0401u},
    {0x114C6u, 0x114C6u, 0x0408u},
    {0x114C7u, 0x114C7u, 0x0401u},
    {0x114D0u, 0x114D9u, 0x0404u},
    {0x11580u, 0x115AEu, 0x0401u},
    {0x115AFu, 0x115B5u, 0x0402u},
    {0x115B8u, 0x115C0u, 0x0402u},
    {0x115C1u, 0x115D7u, 0x0408u},
    {0x115D8u, 0x115DBu, 0x0401u},
    {0x115DCu, 0x115DDu, 0x0402u},
    {0x11600u, 0x1162Fu, 0x0401u},
    {0x11630u, 0x11640u, 0x0402u},
    {0x11641u, 0x11643u, 0x0408u},
    {0x11644u, 0x11644u, 0x0401u},
    {0x11650u, 0x11659u, 0x0404u},
    {0x11660u, 0x1166Cu, 0x0408u},
    {0x11680u, 0x116AAu, 0x0401u},
    {0x116ABu, 0x116B7u, 0x0402u},
    {0x116B8u, 0x116B8u, 0x0401u},
    {0x116C0u, 0x116C9u, 0x0404u},
    {0x11700u, 0x1171Au, 0x0401u},
    {0x1171Du, 0x1172Bu, 0x0402u},
    {0x11730u, 0x1173Bu, 0x0404u},
    {0x1173Cu, 0x1173Eu, 0x0408u},
    {0x1173Fu, 0x1173Fu, 0x0410u},
    {0x11800u, 0x1182Bu, 0x0401u},
    {0x1182Cu, 0x1183Au, 0x0402u},
    {0x1183Bu, 0x1183Bu, 0x0408u},
    {0x118A0u, 0x118BFu, 0x0681u},
    {0x118C0u, 0x118DFu, 0x0701u},
    {0x118E0u, 0x118F2u, 0x0404u},
    {0x118FFu, 0x11906u, 0x0401u},
    {0x11909u, 0x11909u, 0x0401u},
    {0x1190Cu, 0x11913u, 0x0401u},
    {0x11915u, 0x11916u, 0x0401u},
    {0x11918u, 0x1192Fu, 0x0401u},
    {0x11930u, 0x11935u, 0x0402u},
    {0x11937u, 0x11938u, 0x0402u},
    {0x1193Bu, 0x1193Eu, 0x0402u},
    {0x1193Fu, 0x1193Fu, 0x0401u},
    {0x11940u, 0x11940u, 0x0402u},
    {0x11941u, 0x11941u, 0x0401u},
    {0x11942u, 0x11943u, 0x0402u},
    {0x11944u, 0x11946u, 0x0408u},
    {0x11950u, 0x11959u, 0x0404u},
    {0x119A0u, 0x119A7u, 0x0401u},
    {0x119AAu, 0x119D0u, 0x0401u},
    {0x119D1u, 0x119D7u, 0x0402u},
    {0x119DAu, 0x119E0u, 0x0402u},
    {0x119E1u, 0x119E1u, 0x0401u},
    {0x119E2u, 0x119E2u, 0x0408u},
    {0x119E3u, 0x119E3u, 0x0401u},
    {0x119E4u, 0x119E4u, 0x0402u},
    {0x11A00u, 0x11A00u, 0x0401u},
    {0x11A01u, 0x11A0Au, 0x0402u},
    {0x11A0Bu, 0x11A32u, 0x0401u},
    {0x11A33u, 0x11A39u, 0x0402u},
    {0x11A3Au, 0x11A3Au, 0x0401u},
    {0x11A3Bu, 0x11A3Eu, 0x0402u},
    {0x11A3Fu, 0x11A46u, 0x0408u},
    {0x11A47u, 0x11A47u, 0x0402u},
    {0x11A50u, 0x11A50u, 0x0401u},
    {0x11A51u, 0x11A5Bu, 0x0402u},
    {0x11A5Cu, 0x11A89u, 0x0401u},
    {0x11A8Au, 0x11A99u, 0x0402u},
    {0x11A9Au, 0x11A9Cu, 0x0408u},
    {0x11A9Du, 0x11A9Du, 0x0401u},
    {0x11A9Eu, 0x11AA2u, 0x0408u},
    {0x11AC0u, 0x11AF8u, 0x0401u},
    {0x11C00u, 0x11C08u, 0x0401u},
    {0x11C0Au, 0x11C2Eu, 0x0401u},
    {0x11C2Fu, 0x11C36u, 0x0402u},
    {0x11C38u, 0x11C3Fu, 0x0402u},
    {0x11C40u, 0x11C40u, 0x0401u},
    {0x11C41u, 0x11C45u, 0x0408u},
    {0x11C50u, 0x11C6Cu, 0x0404u},
    {0x11C70u, 0x11C71u, 0x0408u},
    {0x11C72u, 0x11C8Fu, 0x0401u},
    {0x11C92u, 0x11CA7u, 0x0402u},
    {0x11CA9u, 0x11CB6u, 0x0402u},
    {0x11D00u, 0x11D06u, 0x0401u},
    {0x11D08u, 0x11D09u, 0x0401u},
    {0x11D0Bu, 0x11D30u, 0x0401u},
    {0x11D31u, 0x11D36u, 0x0402u},
    {0x11D3Au, 0x11D3Au, 0x0402u},
    {0x11D3Cu, 0x11D3Du, 0x0402u},
    {0x11D3Fu, 0x11D45u, 0x0402u},
    {0x11D46u, 0x11D46u, 0x0401u},
    {0x11D47u, 0x11D47u, 0x0402u},
    {0x11D50u, 0x11D59u, 0x0404u},
    {0x11D60u, 0x11D65u, 0x0401u},
    {0x11D67u, 0x11D68u, 0x0401u},
    {0x11D6Au, 0x11D89u, 0x0401u},
    {0x11D8Au, 0x11D8Eu, 0x0402u},
    {0x11D90u, 0x11D91u, 0x0402u},
    {0x11D93u, 0x11D97u, 0x0402u},
    {0x11D98u, 0x11D98u, 0x0401u},
    {0x11DA0u, 0x11DA9u, 0x0404u},
    {0x11EE0u, 0x11EF2u, 0x0401u},
    {0x11EF3u, 0x11EF6u, 0x0402u},
    {0x11EF7u, 0x11EF8u, 0x0408u},
    {0x11FB0u, 0x11FB0u, 0x0401u},
    {0x11FC0u, 0x11FD4u, 0x0404u},
    {0x11FD5u, 0x11FF1u, 0x0410u},
    {0x11FFFu, 0x11FFFu, 0x0408u},
    {0x12000u, 0x12399u, 0x0401u},
    {0x12400u, 0x1246Eu, 0x0404u},
    {0x12470u, 0x12474u, 0x0408u},
    {0x12480u, 0x12543u, 0x0401u},
    {0x13000u, 0x1342Eu, 0x0401u},
    {0x14400u, 0x14646u, 0x0401u},
    {0x16800u, 0x16A38u, 0x0401u},
    {0x16A40u, 0x16A5Eu, 0x0401u},
    {0x16A60u, 0x16A69u, 0x0404u},
    {0x16A6Eu, 0x16A6Fu, 0x0408u},
    {0x16AD0u, 0x16AEDu, 0x0401u},
    {0x16AF0u, 0x16AF4u, 0x0402u},
    {0x16AF5u, 0x16AF5u, 0x0408u},
    {0x16B00u, 0x16B2Fu, 0x0401u},
    {0x16B30u, 0x16B36u, 0x0402u},
    {0x16B37u, 0x16B3Bu, 0x0408u},
    {0x16B3Cu, 0x16B3Fu, 0x0410u},
    {0x16B40u, 0x16B43u, 0x0401u},
    {0x16B44u, 0x16B44u, 0x0408u},
    {0x16B45u, 0x16B45u, 0x0410u},
    {0x16B50u, 0x16B59u, 0x0404u},
    {0x16B5Bu, 0x16B61u, 0x0404u},
    {0x16B63u, 0x16B77u, 0x0401u},
    {0x16B7Du, 0x16B8Fu, 0x0401u},
    {0x16E40u, 0x16E5Fu, 0x0681u},
    {0x16E60u, 0x16E7Fu, 0x0701u},
    {0x16E80u, 0x16E96u, 0x0404u},
    {0x16E97u, 0x16E9Au, 0x0408u},
    {0x16F00u, 0x16F4Au, 0x0401u},
    {0x16F4Fu, 0x16F4Fu, 0x0402u},
    {0x16F50u, 0x16F50u, 0x0401u},
    {0x16F51u, 0x16F87u, 0x0402u},
    {0x16F8Fu, 0x16F92u, 0x0402u},
    {0x16F93u, 0x16F9Fu, 0x0401u},
    {0x16FE0u, 0x16FE1u, 0x0401u},
    {0x16FE2u, 0x16FE2u, 0x0408u},
    {0x16FE3u, 0x16FE3u, 0x0401u},
    {0x16FE4u, 0x16FE4u, 0x0402u},
    {0x16FF0u, 0x16FF1u, 0x0402u},
    {0x17000u, 0x187F7u, 0x0401u},
    {0x18800u, 0x18CD5u, 0x0401u},
    {0x18D00u, 0x18D08u, 0x0401u},
    {0x1B000u, 0x1B11Eu, 0x0401u},
    {0x1B150u, 0x1B152u, 0x0401u},
    {0x1B164u, 0x1B167u, 0x0401u},
    {0x1B170u, 0x1B2FBu, 0x0401u},
    {0x1BC00u, 0x1BC6Au, 0x0401u},
    {0x1BC70u, 0x1BC7Cu, 0x0401u},
    {0x1BC80u, 0x1BC88u, 0x0401u},
    {0x1BC90u, 0x1BC99u, 0x0401u},
    {0x1BC9Cu, 0x1BC9Cu, 0x0410u},
    {0x1BC9Du, 0x1BC9Eu, 0x0402u},
    {0x1BC9Fu, 0x1BC9Fu, 0x0408u},
    {0x1D000u, 0x1D0F5u, 0x0410u},
    {0x1D100u, 0x1D126u, 0x0410u},
    {0x1D129u, 0x1D164u, 0x0410u},
    {0x1D165u, 0x1D169u, 0x0402u},
    {0x1D16Au, 0x1D16Cu, 0x0410u},
    {0x1D16Du, 0x1D172u, 0x0402u},
    {0x1D17Bu, 0x1D182u, 0x0402u},
    {0x1D183u, 0x1D184u, 0x0410u},
    {0x1D185u, 0x1D18Bu, 0x0402u},
    {0x1D18Cu, 0x1D1A9u, 0x0410u},
    {0x1D1AAu, 0x1D1ADu, 0x0402u},
    {0x1D1AEu, 0x1D1E8u, 0x0410u},
    {0x1D200u, 0x1D241u, 0x0410u},
    {0x1D242u, 0x1D244u, 0x0402u},
    {0x1D245u, 0x1D245u, 0x0410u},
    {0x1D2E0u, 0x1D2F3u, 0x0404u},
    {0x1D300u, 0x1D356u, 0x0410u},
    {0x1D360u, 0x1D378u, 0x0404u},
    {0x1D400u, 0x1D419u, 0x0681u},
    {0x1D41Au, 0x1D433u, 0x0701u},
    {0x1D434u, 0x1D44Du, 0x0681u},
    {0x1D44Eu, 0x1D454u, 0x0701u},
    {0x1D456u, 0x1D467u, 0x0701u},
    {0x1D468u, 0x1D481u, 0x0681u},
    {0x1D482u, 0x1D49Bu, 0x0701u},
    {0x1D49Cu, 0x1D49Cu, 0x0681u},
    {0x1D49Eu, 0x1D49Fu, 0x0681u},
    {0x1D4A2u, 0x1D4A2u, 0x0681u},
    {0x1D4A5u, 0x1D4A6u, 0x0681u},
    {0x1D4A9u, 0x1D4ACu, 0x0681u},
    {0x1D4AEu, 0x1D4B5u, 0x0681u},
    {0x1D4B6u, 0x1D4B9u, 0x0701u},
    {0x1D4BBu, 0x1D4BBu, 0x0701u},
    {0x1D4BDu, 0x1D4C3u, 0x0701u},
    {0x1D4C5u, 0x1D4CFu, 0x0701u},
    {0x1D4D0u, 0x1D4E9u, 0x0681u},
    {0x1D4EAu, 0x1D503u, 0x0701u},
    {0x1D504u, 0x1D505u, 0x0681u},
    {0x1D507u, 0x1D50Au, 0x0681u},
    {0x1D50Du, 0x1D514u, 0x0681u},
    {0x1D516u, 0x1D51Cu, 0x0681u},
    {0x1D51Eu, 0x1D537u, 0x0701u},
    {0x1D538u, 0x1D539u, 0x0681u},
    {0x1D53Bu, 0x1D53Eu, 0x0681u},
    {0x1D540u, 0x1D544u, 0x0681u},
    {0x1D546u, 0x1D546u, 0x0681u},
    {0x1D54Au, 0x1D550u, 0x0681u},
    {0x1D552u, 0x1D56Bu, 0x0701u},
    {0x1D56Cu, 0x1D585u, 0x0681u},
    {0x1D586u, 0x1D59Fu, 0x0701u},
    {0x1D5A0u, 0x1D5B9u, 0x0681u},
    {0x1D5BAu, 0x1D5D3u, 0x0701u},
    {0x1D5D4u, 0x1D5EDu, 0x0681u},
    {0x1D5EEu, 0x1D607u, 0x0701u},
    {0x1D608u, 0x1D621u, 0x0681u},
    {0x1D622u, 0x1D63Bu, 0x0701u},
    {0x1D63Cu, 0x1D655u, 0x0681u},
    {0x1D656u, 0x1D66Fu, 0x0701u},
    {0x1D670u, 0x1D689u, 0x0681u},
    {0x1D68Au, 0x1D6A5u, 0x0701u},
    {0x1D6A8u, 0x1D6C0u, 0x0681u},
    {0x1D6C1u, 0x1D6C1u, 0x0410u},
    {0x1D6C2u, 0x1D6DAu, 0x0701u},
    {0x1D6DBu, 0x1D6DBu, 0x0410u},
    {0x1D6DCu, 0x1D6E1u, 0x0701u},
    {0x1D6E2u, 0x1D6FAu, 0x0681u},
    {0x1D6FBu, 0x1D6FBu, 0x0410u},
    {0x1D6FCu, 0x1D714u, 0x0701u},
    {0x1D715u, 0x1D715u, 0x0410u},
    {0x1D716u, 0x1D71Bu, 0x0701u},
    {0x1D71Cu, 0x1D734u, 0x0681u},
    {0x1D735u, 0x1D735u, 0x0410u},
    {0x1D736u, 0x1D74Eu, 0x0701u},
    {0x1D74Fu, 0x1D74Fu, 0x0410u},
    {0x1D750u, 0x1D755u, 0x0701u},
    {0x1D756u, 0x1D76Eu, 0x0681u},
    {0x1D76Fu, 0x1D76Fu, 0x0410u},
    {0x1D770u, 0x1D788u, 0x0701u},
    {0x1D789u, 0x1D789u, 0x0410u},
    {0x1D78Au, 0x1D78Fu, 0x0701u},
    {0x1D790u, 0x1D7A8u, 0x0681u},
    {0x1D7A9u, 0x1D7A9u, 0x0410u},
    {0x1D7AAu, 0x1D7C2u, 0x0701u},
    {0x1D7C3u, 0x1D7C3u, 0x0410u},
    {0x1D7C4u, 0x1D7C9u, 0x0701u},
    {0x1D7CAu, 0x1D7CAu, 0x0681u},
    {0x1D7CBu, 0x1D7CBu, 0x0701u},
    {0x1D7CEu, 0x1D7FFu, 0x0404u},
    {0x1D800u, 0x1D9FFu, 0x0410u},
    {0x1DA00u, 0x1DA36u, 0x0402u},
    {0x1DA37u, 0x1DA3Au, 0x0410u},
    {0x1DA3Bu, 0x1DA6Cu, 0x0402u},
    {0x1DA6Du, 0x1DA74u, 0x0410u},
    {0x1DA75u, 0x1DA75u, 0x0402u},
    {0x1DA76u, 0x1DA83u, 0x0410u},
    {0x1DA84u, 0x1DA84u, 0x0402u},
    {0x1DA85u, 0x1DA86u, 0x0410u},
    {0x1DA87u, 0x1DA8Bu, 0x0408u},
    {0x1DA9Bu, 0x1DA9Fu, 0x0402u},
    {0x1DAA1u, 0x1DAAFu, 0x0402u},
    {0x1E000u, 0x1E006u, 0x0402u},
    {0x1E008u, 0x1E018u, 0x0402u},
    {0x1E01Bu, 0x1E021u, 0x0402u},
    {0x1E023u, 0x1E024u, 0x0402u},
    {0x1E026u, 0x1E02Au, 0x0402u},
    {0x1E100u, 0x1E12Cu, 0x0401u},
    {0x1E130u, 0x1E136u, 0x0402u},
    {0x1E137u, 0x1E13Du, 0x0401u},
    {0x1E140u, 0x1E149u, 0x0404u},
    {0x1E14Eu, 0x1E14Eu, 0x0401u},
    {0x1E14Fu, 0x1E14Fu, 0x0410u},
    {0x1E2C0u, 0x1E2EBu, 0x0401u},
    {0x1E2ECu, 0x1E2EFu, 0x0402u},
    {0x1E2F0u, 0x1E2F9u, 0x0404u},
    {0x1E2FFu, 0x1E2FFu, 0x0410u},
    {0x1E800u, 0x1E8C4u, 0x0401u},
    {0x1E8C7u, 0x1E8CFu, 0x0404u},
    {0x1E8D0u, 0x1E8D6u, 0x0402u},
    {0x1E900u, 0x1E921u, 0x0681u},
    {0x1E922u, 0x1E943u, 0x0701u},
    {0x1E944u, 0x1E94Au, 0x0402u},
    {0x1E94Bu, 0x1E94Bu, 0x0401u},
    {0x1E950u, 0x1E959u, 0x0404u},
    {0x1E95Eu, 0x1E95Fu, 0x0408u},
    {0x1EC71u, 0x1ECABu, 0x0404u},
    {0x1ECACu, 0x1ECACu, 0x0410u},
    {0x1ECADu, 0x1ECAFu, 0x0404u},
    {0x1ECB0u, 0x1ECB0u, 0x0410u},
    {0x1ECB1u, 0x1ECB4u, 0x0404u},
    {0x1ED01u, 0x1ED2Du, 0x0404u},
    {0x1ED2Eu, 0x1ED2Eu, 0x0410u},
    {0x1ED2Fu, 0x1ED3Du, 0x0404u},
    {0x1EE00u, 0x1EE03u, 0x0401u},
    {0x1EE05u, 0x1EE1Fu, 0x0401u},
    {0x1EE21u, 0x1EE22u, 0x0401u},
    {0x1EE24u, 0x1EE24u, 0x0401u},
    {0x1EE27u, 0x1EE27u, 0x0401u},
    {0x1EE29u, 0x1EE32u, 0x0401u},
    {0x1EE34u, 0x1EE37u, 0x0401u},
    {0x1EE39u, 0x1EE39u, 0x0401u},
    {0x1EE3Bu, 0x1EE3Bu, 0x0401u},
    {0x1EE42u, 0x1EE42u, 0x0401u},
    {0x1EE47u, 0x1EE47u, 0x0401u},
    {0x1EE49u, 0x1EE49u, 0x0401u},
    {0x1EE4Bu, 0x1EE4Bu, 0x0401u},
    {0x1EE4Du, 0x1EE4Fu, 0x0401u},
    {0x1EE51u, 0x1EE52u, 0x0401u},
    {0x1EE54u, 0x1EE54u, 0x0401u},
    {0x1EE57u, 0x1EE57u, 0x0401u},
    {0x1EE59u, 0x1EE59u, 0x0401u},
    {0x1EE5Bu, 0x1EE5Bu, 0x0401u},
    {0x1EE5Du, 0x1EE5Du, 0x0401u},
    {0x1EE5Fu, 0x1EE5Fu, 0x0401u},
    {0x1EE61u, 0x1EE62u, 0x0401u},
    {0x1EE64u, 0x1EE64u, 0x0401u},
    {0x1EE67u, 0x1EE6Au, 0x0401u},
    {0x1EE6Cu, 0x1EE72u, 0x0401u},
    {0x1EE74u, 0x1EE77u, 0x0401u},
    {0x1EE79u, 0x1EE7Cu, 0x0401u},
    {0x1EE7Eu, 0x1EE7Eu, 0x0401u},
    {0x1EE80u, 0x1EE89u, 0x0401u},
    {0x1EE8Bu, 0x1EE9Bu, 0x0401u},
    {0x1EEA1u, 0x1EEA3u, 0x0401u},
    {0x1EEA5u, 0x1EEA9u, 0x0401u},
    {0x1EEABu, 0x1EEBBu, 0x0401u},
    {0x1EEF0u, 0x1EEF1u, 0x0410u},
    {0x1F000u, 0x1F02Bu, 0x0410u},
    {0x1F030u, 0x1F093u, 0x0410u},
    {0x1F0A0u, 0x1F0AEu, 0x0410u},
    {0x1F0B1u, 0x1F0BFu, 0x0410u},
    {0x1F0C1u, 0x1F0CFu, 0x0410u},
    {0x1F0D1u, 0x1F0F5u, 0x0410u},
    {0x1F100u, 0x1F10Cu, 0x0404u},
    {0x1F10Du, 0x1F12Fu, 0x0410u},
    {0x1F130u, 0x1F149u, 0x0690u},
    {0x1F14Au, 0x1F14Fu, 0x0410u},
    {0x1F150u, 0x1F169u, 0x0690u},
    {0x1F16Au, 0x1F16Fu, 0x0410u},
    {0x1F170u, 0x1F189u, 0x0690u},
    {0x1F18Au, 0x1F1ADu, 0x0410u},
    {0x1F1E6u, 0x1F202u, 0x0410u},
    {0x1F210u, 0x1F23Bu, 0x0410u},
    {0x1F240u, 0x1F248u, 0x0410u},
    {0x1F250u, 0x1F251u, 0x0410u},
    {0x1F260u, 0x1F265u, 0x0410u},
    {0x1F300u, 0x1F6D7u, 0x0410u},
    {0x1F6E0u, 0x1F6ECu, 0x0410u},
    {0x1F6F0u, 0x1F6FCu, 0x0410u},
    {0x1F700u, 0x1F773u, 0x0410u},
    {0x1F780u, 0x1F7D8u, 0x0410u},
    {0x1F7E0u, 0x1F7EBu, 0x0410u},
    {0x1F800u, 0x1F80Bu, 0x0410u},
    {0x1F810u, 0x1F847u, 0x0410u},
    {0x1F850u, 0x1F859u, 0x0410u},
    {0x1F860u, 0x1F887u, 0x0410u},
    {0x1F890u, 0x1F8ADu, 0x0410u},
    {0x1F8B0u, 0x1F8B1u, 0x0410u},
    {0x1F900u, 0x1F978u, 0x0410u},
    {0x1F97Au, 0x1F9CBu, 0x0410u},
    {0x1F9CDu, 0x1FA53u, 0x0410u},
    {0x1FA60u, 0x1FA6Du, 0x0410u},
    {0x1FA70u, 0x1FA74u, 0x0410u},
    {0x1FA78u, 0x1FA7Au, 0x0410u},
    {0x1FA80u, 0x1FA86u, 0x0410u},
    {0x1FA90u, 0x1FAA8u, 0x0410u},
    {0x1FAB0u, 0x1FAB6u, 0x0410u},
    {0x1FAC0u, 0x1FAC2u, 0x0410u},
    {0x1FAD0u, 0x1FAD6u, 0x0410u},
    {0x1FB00u, 0x1FB92u, 0x0410u},
    {0x1FB94u, 0x1FBCAu, 0x0410u},
    {0x1FBF0u, 0x1FBF9u, 0x0404u},
    {0x20000u, 0x20000u, 0x0401u},
    {0x20001u, 0x20001u, 0x0405u},
    {0x20002u, 0x20063u, 0x0401u},
    {0x20064u, 0x20064u, 0x0405u},
    {0x20065u, 0x200E1u, 0x0401u},
    {0x200E2u, 0x200E2u, 0x0405u},
    {0x200E3u, 0x20120u, 0x0401u},
    {0x20121u, 0x20121u, 0x0405u},
    {0x20122u, 0x20929u, 0x0401u},
    {0x2092Au, 0x2092Au, 0x0405u},
    {0x2092Bu, 0x20982u, 0x0401u},
    {0x20983u, 0x20983u, 0x0405u},
    {0x20984u, 0x2098Bu, 0x0401u},
    {0x2098Cu, 0x2098Cu, 0x0405u},
    {0x2098Du, 0x2099Bu, 0x0401u},
    {0x2099Cu, 0x2099Cu, 0x0405u},
    {0x2099Du, 0x20AE9u, 0x0401u},
    {0x20AEAu, 0x20AEAu, 0x0405u},
    {0x20AEBu, 0x20AFCu, 0x0401u},
    {0x20AFDu, 0x20AFDu, 0x0405u},
    {0x20AFEu, 0x20B18u, 0x0401u},
    {0x20B19u, 0x20B19u, 0x0405u},
    {0x20B1Au, 0x2238Fu, 0x0401u},
    {0x22390u, 0x22390u, 0x0405u},
    {0x22391u, 0x22997u, 0x0401u},
    {0x22998u, 0x22998u, 0x0405u},
    {0x22999u, 0x23B1Au, 0x0401u},
    {0x23B1Bu, 0x23B1Bu, 0x0405u},
    {0x23B1Cu, 0x2626Cu, 0x0401u},
    {0x2626Du, 0x2626Du, 0x0405u},
    {0x2626Eu, 0x2A6DDu, 0x0401u},
    {0x2A700u, 0x2B734u, 0x0401u},
    {0x2B740u, 0x2B81Du, 0x0401u},
    {0x2B820u, 0x2CEA1u, 0x0401u},
    {0x2CEB0u, 0x2EBE0u, 0x0401u},
    {0x2F800u, 0x2F88Fu, 0x0401u},
    {0x2F890u, 0x2F890u, 0x0405u},
    {0x2F891u, 0x2FA1Du, 0x0401u},
    {0x30000u, 0x3134Au, 0x0401u},
    {0xE0100u, 0xE01EFu, 0x0402u},
};
#define KORAL_RUNE_PROPERTY_RANGE_COUNT \
    (sizeof(koral_rune_property_ranges) / sizeof(koral_rune_property_ranges[0]))

uint32_t __koral_rune_properties(uint32_t cp) {
    size_t lo = 0, hi = KORAL_RUNE_PROPERTY_RANGE_COUNT;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < koral_rune_property_ranges[mid][0]) hi = mid;
        else if (cp > koral_rune_property_ranges[mid][1]) lo = mid + 1;
        else return koral_rune_property_ranges[mid][2];
    }
    return 0;
}

int32_t __koral_rune_is_alpha(uint32_t cp) {
    return (__koral_rune_properties(cp) & KORAL_RUNE_PROP_LETTER) != 0;
}

int32_t __koral_rune_is_numeric(uint32_t cp) {
    return (__koral_rune_properties(cp) & KORAL_RUNE_PROP_NUMBER) != 0;
}

int32_t __koral_rune_is_upper(uint32_t cp) {
    return (__koral_rune_properties(cp) & KORAL_RUNE_PROP_UPPER) != 0;
}

int32_t __koral_rune_is_lower(uint32_t cp) {
    return (__koral_rune_properties(cp) & KORAL_RUNE_PROP_LOWER) != 0;
}
