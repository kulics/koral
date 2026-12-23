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

// ── Small String cache ─────────────────────────────────────────────────────
// One malloc/free pair costs about 14 ns and dominates short strings such as
// `to_string` results, dictionary keys, and interpolations. Small blocks
// allocated by `__koral_string_alloc` (64-byte slots = Control + StringPayload
// + at most a 39-byte tail) now reuse slots from one reserved region. Reclaim
// membership is determined by an address-range check (O(1), with no lookup
// table), while the RC protocol, block layout, and ABI remain unchanged.
// Blocks outside the region (large strings and other managed types) continue
// to use malloc/free. Slot allocation combines a thread-local freelist (single-
// thread access, no ABA) with a thread-local slab (slabs are atomically carved
// from a global bump allocator inside the region). The first 8 bytes of a
// dead block (where the strong/weak slots are already dead) link the freelist.
// The region is allocated once with malloc (large POSIX allocations use mmap
// with demand paging, so untouched pages consume no RSS); exhaustion falls
// back to malloc.
#define KORAL_STR_SLOT 64
#define KORAL_STR_SLAB_BYTES ((uintptr_t)256 * KORAL_STR_SLOT)
#define KORAL_STR_REGION_BYTES ((uintptr_t)32 * 1024 * 1024)

// The region pointer and bounds are **shared across threads**: every thread
// reads the range during every block free (__koral_str_in_region), not just
// once. All accesses are atomic (2026-11-12): publication writes top/end
// first and release-publishes the region pointer last; readers acquire-read
// region before reading end (thin-pointer-design.md, memory ordering under
// concurrency).
static _Atomic(char*) __koral_str_region = NULL;
static _Atomic(uintptr_t) __koral_str_region_end = 0;
static _Atomic(uintptr_t) __koral_str_region_top = 0;

static _Thread_local void* __koral_str_freelist = NULL;
static _Thread_local char* __koral_str_slab_next = NULL;
static _Thread_local char* __koral_str_slab_end = NULL;

// Lazily create the region; a losing CAS competitor spins until publication.
// Publication order (top/end before the region pointer) guarantees that any
// thread that sees region also sees the bounds.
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
            return NULL; /* Region exhausted/unavailable: fall back to malloc. */
        }
        __koral_str_slab_next = (char*)base;
        __koral_str_slab_end = (char*)base + KORAL_STR_SLAB_BYTES;
    }
    void* slot = __koral_str_slab_next;
    __koral_str_slab_next += KORAL_STR_SLOT;
    return slot;
}

// The sole free seam in the RC protocol (shared by release_slow and
// weak_release): blocks in the region return to the thread-local freelist;
// all others are freed normally.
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

// Allocate a single-block String (see the declaration comment in
// koral_runtime.h). Count initialization matches managed construction in
// codegen (`strong=1` / `weak=1`, including the implicit weak reference).
void* __koral_string_alloc(uintptr_t len) {
    // Length overflow guard: if `len` enters through an unchecked path
    // (foreign/unchecked arithmetic), `overhead + len` can wrap to a small
    // need and `tail[len] = 0` then writes out of bounds. Clamp by the maximum
    // overhead before computing need; Koral-level `+` already panics on
    // overflow, and this is the final C-side defense.
    // Unified block form (slice design):
    // [Control | payload{len,cap,transient_depth} | byte region], with the
    // byte region inlined at payload+24 (the same formula as
    // Block[T].borrow_ptr()).
    const uintptr_t overhead =
        sizeof(struct __koral_Control) + sizeof(struct __koral_BlockPayload) + 1;
    if (len > UINTPTR_MAX - overhead) {
        __koral_panic_print("string length overflow while allocating a string block", NULL);
    }
    // Implementation limit guard (the same 2^31-1 value as
    // `string_length_limit()` in std/string.koral): allocation paths that
    // bypass the Koral-side constructor, such as interpolation, stop here.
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
        /* Region slot: explicit assignments below overwrite zero-initialized
           counts; the byte tail is not guaranteed to be zero. */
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

// ---- Unified storage block (layout and sentinel contracts are in
// koral_runtime.h) ----

// Immortal empty block: strong = weak = -1, and
// len = cap = transient_depth = 0.
// Keep it in a **writable section** (non-const). Growth/block-release paths
// must skip length writes for negative sentinels; writability is a second
// safeguard.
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
    // The capacity guard matches __koral_alloc_array, with intentionally
    // distinct panic terms: requested **element bytes** above Int.max are a
    // caller bug and report `capacity overflow`; failure within that limit
    // reports `oom`. Header overhead does not consume the indexing limit;
    // the 32 bytes are the block's fixed overhead, not part of the request.
    if (elem_size != 0 && cap > (uint64_t)INT64_MAX / elem_size) {
        __koral_panic_print("capacity overflow", NULL);
    }
    const uint64_t need = offset + cap * elem_size;
    if (need > (uint64_t)SIZE_MAX) {
        __koral_panic_print("oom", NULL);
    }
    // `len`/`cap`/`transient_depth` occupy the payload's first 24 bytes
    // (block offsets 8..32), so offsets >= 32 never overlap them.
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

void __koral_block_transient_enter(intptr_t* payload) {
    uintptr_t* fields = (uintptr_t*)payload;
    fields[2] += 1;
}

void __koral_block_transient_leave(intptr_t* payload) {
    uintptr_t* fields = (uintptr_t*)payload;
    fields[2] -= 1;
}

int32_t __koral_block_transient_depth(intptr_t* payload) {
    return ((uintptr_t*)payload)[2] == 0 ? 0 : 1;
}

// Slow path: destruction and release after the strong reference count reaches
// zero. The fast path is inlined in koral_runtime.h. The release call site
// monomorphizes the dtor and passes it in; the header no longer stores a
// destructor.
// ---- RC observation counters (see koral_runtime.h; excluded from the
// release surface) ----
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
        // During destruction the object is in a "non-resurrectable" state:
        // `self` in `drop(self)` is another handle to the same payload. A
        // by-value method call retains the receiver once and releases it when
        // the method returns. With normal counting, retain would raise 0 to 1
        // and the subsequent release would reenter this function with
        // `prev == 1`, causing destructor recursion.
        // `strong_count = -2` (destroying): retain/release preserve the sign
        // (no resurrection or reentry) but **account toward -2** (retain
        // decrements, release increments). Weak upgrade also requires a value
        // greater than 0. If the count is not -2 when the destructor body
        // finishes, a net handle escaped the drop body (for example, `self`
        // was stored elsewhere); report an error instead of allowing a
        // dangling pointer. Then restore 0.
        // The immortal sentinel is -1, distinct from this one: weak operations
        // return early only for -1, while weak decrements during destruction
        // must proceed normally.
        atomic_store(&control->strong_count, KORAL_DESTROYING_REFCOUNT);
        dtor(__koral_payload_of(control));
        if (atomic_load(&control->strong_count) != KORAL_DESTROYING_REFCOUNT) {
            __koral_panic_print("self escaped a drop body", NULL);
        }
        atomic_store(&control->strong_count, 0);
    }
    // Merged layout: control block and payload are in the same allocation.
    // Release the implicit weak held while the "payload is alive" here, and
    // **only after** the dtor runs, because the block must not be freed during
    // destruction. The sole free decision point is the fetch_sub that brings
    // weak_count to 0 (the RcBox protocol): both strong and weak paths use the
    // same decision, leaving exactly one winner. Cross-checking the two
    // counters ("strong reads weak, weak reads strong") permits two releasers;
    // two concurrent threads can each see 0 and double-free.
    // The release decrement publishes writes from the dtor. As in Rust's
    // `Arc::drop_slow`, the winner of the weak decrement must itself take an
    // acquire fence before freeing: it cannot rely solely on the other side
    // (__koral_weak_release), because the winner may be this thread (when the
    // weak count reaches 0 at the implicit +1), leaving no other participant
    // to synchronize with (completed 2026-11-12).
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
    // Sole free decision point: the decrementer that brings the weak count
    // (including the implicit +1) to 0 frees the whole block. Do not inspect
    // strong_count, because cross-checking permits two releasers (see
    // __koral_release_slow).
    if (atomic_fetch_sub_explicit(&control->weak_count, 1, memory_order_release) == 1) {
        // Synchronize with release of the implicit weak in the destructor
        // thread (a release decrement): before free, all dtor writes to the
        // payload must be visible. The RMW chain forms a release sequence,
        // and this acquire fence brings the destructor thread's writes into
        // this thread.
        atomic_thread_fence(memory_order_acquire);
        __koral_control_free(control);
    }
}

void __koral_weakref_drop(void* raw_weak_ref) {
    if (!raw_weak_ref) return;
    struct __koral_WeakRef* weak_ref = (struct __koral_WeakRef*)raw_weak_ref;
    __koral_weak_release(weak_ref->control);
}

// Type-independent trait-object destruction: reinterpret the start of the
// vtable as `__koral_VTableHeader` and obtain the concrete type's drop glue.
// After removing dtor from the header, this is the sole destruction entry
// point for type-erased values.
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
    // Immortal (-1) is not a live count: upgrade always fails (see the
    // contract pinned by tests/runtime-cases/refcount_release_race.c).
    while (old_count > 0) {
        // Acquire: a successful upgrade must synchronize with "the release
        // that decremented the count to old_count", making payload writes
        // visible to this thread. Relaxed is sufficient on failure.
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
        // Follow the same protocol as the control layer: the thread that
        // reaches zero inserts an acquire fence before destruction/release.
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

// ── Non-atomic RC family (concurrency-design.md, RC routing)
// ────────────────────────────────────────────────────────────────────────────
//
// Corresponds entry by entry to the atomic family above, replacing the counter
// operations with ordinary integer operations (accessing the same
// `_Atomic int` storage through `int*`). The protocol, sentinels, and free
// decision point are identical; only memory ordering differs. Semantics remain
// unchanged for single-threaded use (or cross-boundary use where
// `unsafe sendable` promises caller-managed synchronization). A block is
// touched by only one family, selected from the static type at each codegen
// call site; the families are never mixed.

// Slow path: destruction and release after the strong reference count reaches
// zero. Uses the same protocol as __koral_release_slow (the -2 destruction
// window, implicit weak release after the dtor, and free based only on the weak
// zero crossing).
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
    // Sole free decision point: the decrementer that brings the weak count to
    // 0 frees the whole block, as in the atomic family.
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

// Type-independent trait-object destruction (non-atomic family): obtain the
// concrete type's drop glue from the vtable header.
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
    // Immortal (-1) is not a live count: upgrade always fails, matching the
    // atomic-family contract. A non-atomic upgrade is simply "check > 0, then
    // +1"; within one thread this has the same semantics as the CAS loop.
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
        // In the single-threaded case, the thread reaching zero performs
        // destruction/release itself, so no fence is needed (same protocol
        // and free decision point).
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
