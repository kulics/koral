// Pins the erased trait-object identity ABI. The payload/vtable pair remains
// dispatch state; identity is a third stable word copied verbatim with handles.

#include "koral_runtime.h"

#include <stdio.h>
#include <stdlib.h>

static void expect(int condition, const char* message) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        abort();
    }
}

int main(void) {
    expect(sizeof(struct __koral_TraitRef) == 3 * sizeof(void*),
           "TraitRef is ptr/vtable/identity (3 words)");
    expect(sizeof(struct __koral_TraitWeakRef) == 3 * sizeof(void*),
           "TraitWeakRef preserves weak control/vtable/identity");
    int payload = 7;
    int token = 11;
    int vtable = 13;
    struct __koral_TraitRef source = {
        (void*)&payload,
        (const void*)&vtable,
        (void*)&token,
    };
    struct __koral_TraitRef copy = source;
    expect(copy.ptr == source.ptr, "payload copy");
    expect(copy.vtable == source.vtable, "vtable copy");
    expect(copy.identity == source.identity, "identity token copy");
    expect(copy.identity != copy.ptr, "identity token is independent of payload");
    puts("trait identity pin OK");
    return 0;
}
