// Pins the unified storage block (slice design) runtime contract:
//   [Control | len | cap | transient_depth | elements...]   32B header,
//   element area at block_start + align_up(32, elem_align),
//   handle = payload (&len).
//
// What is pinned here:
//   1. the header ABI (Control 8B, payload fields at [0..2], element offset),
//   2. __koral_block_alloc init contract (strong = 1, weak = 1, len = 0),
//   3. the immortal empty block: strong = weak = -1,
//      len = cap = transient_depth = 0, and every
//      RC/weak op on it is a no-op -- it must NEVER reach free().  Empty
//      owners/windows hold this block instead of NULL because release(NULL)
//      would compute NULL - sizeof(Control).
//   4. __koral_strong_count read-only observation (including the sentinels),
//   5. transient depth is independent of complete-width len/cap.
//
// The "growth/detach paths skip the len write on negative sentinels" rule is
// emitted-code discipline (empty blocks live in read-only memory), not
// runtime behavior; the C side only guarantees the constant never needs one.
//
// Build (see the "runtime stress" stage in scripts/verify.sh):
//   See scripts/verify.sh for the multi-unit tracked runtime build.
//   clang block_sentinel_pin.c rt.o -o pin
// `-Dfree=koral_test_free` routes every free() inside the runtime units through
// the tracker below, so a free of the immortal block aborts the test on any
// platform, without sanitizers.

#include "koral_runtime.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- tracked free -----------------------------------------------------------

static void* g_block = NULL;          // the one malloc'd block under test
static void* g_immortal = NULL;       // must never be freed
static _Atomic int g_frees = 0;
static _Atomic int g_reused = 0;      // a new allocation landed on g_block's address

static void track_register(void* p) {
    g_block = p;
    atomic_store(&g_frees, 0);
    atomic_store(&g_reused, 0);
}

// Renamed allocators/free of the runtime units. The wrappers make the tracker
// ADDRESS-REUSE AWARE: once a new allocation lands on the registered address
// (the block was freed and the slot got handed to a younger object), frees at
// that address belong to the new occupant -- an address-based tracker without
// this reports them as double frees of the registered block.
void* koral_test_malloc(size_t n) {
    void* p = malloc(n);
    if (p != NULL && p == g_block) {
        atomic_store(&g_reused, 1);
    }
    return p;
}

void* koral_test_calloc(size_t n, size_t m) {
    void* p = calloc(n, m);
    if (p != NULL && p == g_block) {
        atomic_store(&g_reused, 1);
    }
    return p;
}

void* koral_test_realloc(void* q, size_t n) {
    void* p = realloc(q, n);
    if (p != NULL && p == g_block && p != q) {
        atomic_store(&g_reused, 1);
    }
    return p;
}

void koral_test_free(void* p) {
    if (!p) return;
    if (p == g_immortal) {
        fprintf(stderr, "immortal empty block reached free()\n");
        abort();
    }
    if (p == g_block && !atomic_load(&g_reused)) {
        int n = atomic_fetch_add(&g_frees, 1) + 1;
        if (n > 1) {
            fprintf(stderr, "double-free detected: block freed %d times\n", n);
            abort();
        }
    }
    free(p);  // real libc free: this TU is compiled without the rename
}

static void expect_frees(int want, const char* what) {
    int got = atomic_load(&g_frees);
    if (got != want) {
        fprintf(stderr, "%s: expected %d free(s), got %d\n", what, want, got);
        abort();
    }
}

static void expect(int cond, const char* what) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", what);
        abort();
    }
}

// The block's dtor hook: counts invocations so the release call site's
// monomorphized dtor contract is exercised through the tracked free.
static _Atomic int g_dtor_calls = 0;
static void count_dtor(void* payload) {
    (void)payload;
    atomic_fetch_add(&g_dtor_calls, 1);
}

// ---- 1. header ABI ----------------------------------------------------------

static void pin_header_abi(void) {
    expect(sizeof(struct __koral_Control) == 8, "Control is 8B");
    expect(sizeof(struct __koral_BlockPayload) == 24, "Block payload is 24B");
    // len/cap/transient_depth are the payload's three words; the element area
    // starts at block_start + align_up(32, elem_align).
    uintptr_t shapes[4][3] = {
        { 8, 8, 8 }, { 1, 1, 1 }, { 3, 16, 8 }, { 5, 2, 2 },
    };
    for (int i = 0; i < 4; i++) {
        uint64_t cap = shapes[i][0];
        uint64_t esz = shapes[i][1];
        uint64_t eal = shapes[i][2];
        void* payload = __koral_block_alloc(cap, esz, eal);
        uintptr_t* words = (uintptr_t*)payload;
        expect(words[0] == 0, "len starts at 0");
        expect(words[1] == (uintptr_t)cap, "cap is stored");
        expect(words[2] == 0, "transient_depth starts at 0");
        char* block = (char*)payload - sizeof(struct __koral_Control);
        uint64_t off = (32u + eal - 1u) & ~(eal - 1u);
        char* elem = block + off;
        expect((uintptr_t)elem % eal == 0, "element area is aligned");
        expect(elem >= (char*)payload + 24,
               "elements do not overlap len/cap/transient_depth");
        // Touch first and last slot: the allocation must cover them.
        elem[0] = 1;
        elem[(size_t)(cap * esz - 1)] = 2;
        g_immortal = NULL;
        track_register((char*)payload - sizeof(struct __koral_Control));
        __koral_release_value(payload, count_dtor);
        expect_frees(1, "layout probe block freed exactly once");
    }
}

static void pin_transient_independence(void) {
    const uint64_t caps[] = {
        UINT64_C(0),
        (UINT64_C(1) << 56) - 1,
        UINT64_C(1) << 56,
        (UINT64_C(1) << 56) | UINT64_C(0x12345),
    };
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        void* payload = __koral_block_alloc(caps[i], 0, 1);
        uintptr_t* words = (uintptr_t*)payload;
        words[0] = (uintptr_t)(caps[i] / 3 + 7);
        uint8_t len_cap_before[2 * sizeof(uintptr_t)];
        memcpy(len_cap_before, payload, sizeof(len_cap_before));
        expect(__koral_block_transient_depth((uint8_t*)payload) == 0,
               "stable high-cap block is readable");
        __koral_block_transient_enter((uint8_t*)payload);
        expect(words[2] == 1, "transient enter reaches one");
        expect(__koral_block_transient_depth((uint8_t*)payload) != 0,
               "transient state is visible");
        __koral_block_transient_enter((uint8_t*)payload);
        expect(words[2] == 2, "nested transient enter reaches two");
        expect(memcmp(payload, len_cap_before, sizeof(len_cap_before)) == 0,
               "nested enter leaves len/cap unchanged");
        __koral_block_transient_leave((uint8_t*)payload);
        expect(words[2] == 1, "nested leave reaches one");
        expect(memcmp(payload, len_cap_before, sizeof(len_cap_before)) == 0,
               "partial leave leaves len/cap unchanged");
        __koral_block_transient_leave((uint8_t*)payload);
        expect(words[2] == 0, "outer leave returns to zero");
        expect(__koral_block_transient_depth((uint8_t*)payload) == 0,
               "stable state returns after nested leave");
        expect(memcmp(payload, len_cap_before, sizeof(len_cap_before)) == 0,
               "transient cycle preserves len/cap");
        g_immortal = NULL;
        track_register((char*)payload - sizeof(struct __koral_Control));
        __koral_release_value(payload, count_dtor);
        expect_frees(1, "capacity boundary block freed exactly once");
    }
}

// ---- 2. alloc init contract -------------------------------------------------

static void pin_alloc_init(void) {
    void* payload = __koral_block_alloc(4, 8, 8);
    expect(__koral_strong_count(payload) == 1, "fresh block strong == 1");
    // weak == 1 (implicit weak) is the codegen/runtime init contract, pinned
    // elsewhere by the emitted-C grep; read it here too via the control.
    struct __koral_Control* control = __koral_control_of(payload);
    expect(atomic_load(&control->weak_count) == 1, "fresh block weak == 1");
    int base = atomic_load(&g_dtor_calls);
    __koral_retain(control);
    expect(__koral_strong_count(payload) == 2, "retain bumps strong");
    __koral_release_value(payload, count_dtor);
    expect(__koral_strong_count(payload) == 1, "release drops strong");
    expect(atomic_load(&g_dtor_calls) == base, "dtor not run at strong 1");

    track_register(control);
    __koral_release_value(payload, count_dtor);
    expect(atomic_load(&g_dtor_calls) == base + 1, "dtor runs exactly once at RC-0");
    expect_frees(1, "block freed exactly once");
}

// ---- 3. immortal empty block ------------------------------------------------

static void pin_empty_block(void) {
    void* payload = __koral_empty_block();
    expect(payload != NULL, "empty block payload exists");
    struct __koral_Control* control = __koral_control_of(payload);
    g_immortal = control;
    expect(atomic_load(&control->strong_count) == KORAL_IMMORTAL_REFCOUNT,
           "empty block strong == -1");
    expect(atomic_load(&control->weak_count) == KORAL_IMMORTAL_REFCOUNT,
           "empty block weak == -1");
    uintptr_t* words = (uintptr_t*)payload;
    expect(words[0] == 0, "empty block len == 0");
    expect(words[1] == 0, "empty block cap == 0");
    expect(words[2] == 0, "empty block transient_depth == 0");
    expect(__koral_strong_count(payload) == KORAL_IMMORTAL_REFCOUNT,
           "strong_count observes the sentinel");

    // Every RC/weak op must be a no-op: counters unchanged, nothing freed.
    int base = atomic_load(&g_dtor_calls);
    __koral_retain(control);
    __koral_retain(control);
    __koral_release_value(payload, count_dtor);
    __koral_release_value(payload, count_dtor);
    __koral_weak_retain(control);
    __koral_weak_release(control);
    expect(atomic_load(&control->strong_count) == KORAL_IMMORTAL_REFCOUNT,
           "retain/release leave strong at -1");
    expect(atomic_load(&control->weak_count) == KORAL_IMMORTAL_REFCOUNT,
           "weak ops leave weak at -1");
    expect(atomic_load(&g_dtor_calls) == base, "dtor never runs for the empty block");

    // Weak upgrade of an immortal block fails (no resurrection path).
    struct __koral_WeakRef w = { control };
    int ok = 1;
    struct __koral_Ref r = __koral_upgrade_ref(w, &ok);
    (void)r;
    expect(ok == 0, "weak upgrade of the empty block fails");
    expect(atomic_load(&control->strong_count) == KORAL_IMMORTAL_REFCOUNT,
           "failed upgrade leaves strong at -1");

    // Same block returned every call (a single constant).
    expect(__koral_empty_block() == payload, "empty block is a single constant");
}

int main(void) {
    pin_header_abi();
    pin_transient_independence();
    pin_alloc_init();
    pin_empty_block();
    printf("block sentinel pin OK\n");
    return 0;
}
