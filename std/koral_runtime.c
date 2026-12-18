#include "runtime/internal.h"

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

void __koral_guarded_drop(_Bool* initialized, void* value, __koral_Dtor dtor) {
    if (!*initialized) {
        return;
    }
    if (dtor) {
        dtor(value);
    }
    *initialized = 0;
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
KORAL_NORETURN void __koral_panic_print(const char* msg, const char* loc);

// 单块 String 分配（见 koral_runtime.h 的声明注释）。计数初始化与 codegen 的
// 受管构造一致（strong=1 / weak=1，含隐式 weak）。
void* __koral_string_alloc(uintptr_t len) {
    // 长度溢出闸：`len` 走 unchecked 路径（foreign / unchecked 算术）进来时，
    // `overhead + len` 会回绕成小 need，随后 `tail[len] = 0` 越界写。先按最大
    // 开销收口再算 need——Koral 层的 `+` 自带溢出 panic，这里是 C 侧最后一道。
    // 统一块形（slice-design）：
    // [Control | payload{len,cap,transient_depth} | 字节区]，字节区内联在
    // payload+24（与 Block[T].borrow_ptr() 同一公式）。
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
    payload->transient_depth = 0;
    return payload;
}

int32_t __koral_memcmp(uint8_t* a, uint8_t* b, uintptr_t n) {
    return (int32_t)memcmp(a, b, (size_t)n);
}

// ---- 统一存储块（布局与哨兵契约见 koral_runtime.h）----

// immortal 空块：strong = weak = -1、len = cap = transient_depth = 0。
// 放**可写段**（非 const）——
// 增长/放块路径对负数哨兵跳过 len 写是承重条款，可写段是双保险。
static struct __koral_EmptyBlockStorage {
    struct __koral_Control control;
    uintptr_t len;
    uintptr_t cap;
    uintptr_t transient_depth;
} __koral_empty_block_storage = {
    { KORAL_IMMORTAL_REFCOUNT, KORAL_IMMORTAL_REFCOUNT }, 0, 0, 0
};

void* __koral_empty_block(void) {
    return __koral_payload_of(&__koral_empty_block_storage.control);
}

void* __koral_block_alloc(uint64_t cap, uint64_t elem_size, uint64_t elem_align) {
    // Alignment cap 8 = the Koral side's element-area formula (payload + 24)
    // assumes align_up(32, alignof(T)) == 32, true exactly for alignof <= 8.
    // Every Koral type's alignment is <= 8 (pointers/Int/Float64).
    if (elem_align == 0 || elem_align > 8 || (elem_align & (elem_align - 1)) != 0) {
        __koral_panic_print("block element alignment must be a power of two in 1..8", NULL);
    }
    const uint64_t offset =
        ((uint64_t)sizeof(struct __koral_Control) +
         (uint64_t)sizeof(struct __koral_BlockPayload) + elem_align - 1u)
        & ~(elem_align - 1u);
    // 容量闸与 __koral_alloc_array 同口径（panic 词汇严格区分）：请求的**元素
    // 字节**超过 Int.max = caller bug，报 `capacity overflow`；上限之内而机器
    // 发不出报 `oom`。头开销不占索引上限（32B 是块的固定开销，不是请求）。
    if (elem_size != 0 && cap > (uint64_t)INT64_MAX / elem_size) {
        __koral_panic_print("capacity overflow", NULL);
    }
    const uint64_t need = offset + cap * elem_size;
    if (need > (uint64_t)SIZE_MAX) {
        __koral_panic_print("oom", NULL);
    }
    // len/cap/transient_depth 在 payload 头 24B（块偏移 8..32），
    // offset ≥ 32 恒不重叠。
    struct __koral_Control* control = (struct __koral_Control*)malloc((size_t)need);
    if (control == NULL) {
        __koral_panic_print("oom", NULL);
    }
    control->strong_count = 1;
    control->weak_count = 1;
    uintptr_t* payload = (uintptr_t*)__koral_payload_of(control);
    payload[0] = 0;                  // len
    payload[1] = (uintptr_t)cap;     // cap
    payload[2] = 0;                  // transient_depth
    return payload;
}

int32_t __koral_strong_count(uint8_t* payload) {
    return atomic_load_explicit(&__koral_control_of(payload)->strong_count,
                                memory_order_relaxed);
}

void __koral_block_transient_enter(uint8_t* payload) {
    uintptr_t* fields = (uintptr_t*)payload;
    fields[2] += 1;
}

void __koral_block_transient_leave(uint8_t* payload) {
    uintptr_t* fields = (uintptr_t*)payload;
    fields[2] -= 1;
}

int32_t __koral_block_transient_depth(uint8_t* payload) {
    return ((uintptr_t*)payload)[2] == 0 ? 0 : 1;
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
static char* __koral_test_result_path_storage = NULL;

void __koral_test_set_result_path(const uint8_t* path, size_t length) {
    char* replacement = (char*)malloc(length + 1);
    if (!replacement) {
        return;
    }
    if (length > 0) {
        memcpy(replacement, path, length);
    }
    replacement[length] = '\0';
    free(__koral_test_result_path_storage);
    __koral_test_result_path_storage = replacement;
}

static void __koral_test_record_panic_text(const char* msg, size_t len) {
    const char* path = __koral_test_result_path_storage;
    if (!path || !path[0]) {
        return;
    }
    FILE* file = NULL;
#if defined(_WIN32) || defined(_WIN64)
    if (fopen_s(&file, path, "wb") != 0) {
        return;
    }
#else
    file = fopen(path, "wb");
#endif
    if (!file) {
        return;
    }
    fputs("PANIC\n", file);
    if (msg && len > 0) {
        (void)fwrite(msg, 1, len, file);
    }
    fflush(file);
    fclose(file);
}

void __koral_test_record_panic(const uint8_t* message, size_t length) {
    __koral_test_record_panic_text((const char*)message, length);
}

KORAL_NORETURN void __koral_panic_print(const char* msg, const char* loc) {
    __koral_test_record_panic_text(msg, msg ? strlen(msg) : 0);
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
