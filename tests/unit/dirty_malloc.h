#ifndef DIRTY_MALLOC_H
#define DIRTY_MALLOC_H

// A dirty heap for the "every field is defined" suites.
//
// WHY. A constructor that fills a struct field by field after a malloc leaves
// any field it forgets holding whatever the heap block held. A test on a fresh
// heap cannot see that: fresh pages are zero, so the forgotten field reads
// NULL by luck. That luck hid the variable_new owner_pkg SEGV (#466) for five
// months, and the 2026-12-11 audit found the same shape in type_checker_new
// and function_info_new.
//
// HOW. The test target links statically with -Wl,--wrap=malloc. Each malloc
// call in an object of that static link (the code under test, and xmalloc,
// which is inline) then goes through __wrap_malloc (dirty_malloc.c), which
// fills the block with 0xbe. Allocations made inside libc itself are not
// wrapped; no constructor under test relies on one. calloc is not wrapped:
// its memory is zero by contract, which is exactly the fix these suites check
// for. linkstatic is required, because --wrap rewrites only references the
// static link resolves.
//
// WHY NOT REUSE A FREED BLOCK. The first variable_new test freed a 0xbe block
// and counted on malloc handing it back. glibc 2.39 (CI's Ubuntu 24.04) does
// not hand it to calloc, so that version could not tell a fixed constructor
// from an untestable one. Wrapping malloc dirties every block, every time.
//
// THE GUARD. If the link flag is lost, nothing is dirty and every row passes
// on clean memory. dirty_check_zero_field() therefore also checks that the
// wrapper ran since the caller's snapshot, so a silent pass is a FAIL.
//
// The wrapper lives in dirty_malloc.c. Its cc_library is alwayslink: the
// references that select it exist only after --wrap rewrites malloc, so a
// plain archive member could be passed over before the linker needs it.

#include "goo_check.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

void* __real_malloc(size_t size);
void* __wrap_malloc(size_t size);

// The wrapper's call count. Snapshot it before the constructor under test and
// pass the snapshot to dirty_check_zero_field().
unsigned long dirty_malloc_count(void);

// Checks one table row: the wrapper ran since `before`, and the `size` bytes
// of `obj` at `offset` are all zero. `type_name` and `field` only label the
// messages. Returns whether the field is zero, so a suite can avoid passing a
// garbage pointer to its destructor.
static inline bool dirty_check_zero_field(int row, const char* type_name, const char* field,
                                          const void* obj, size_t offset, size_t size,
                                          unsigned long before) {
    char ctx[320];
    bool wrapped = dirty_malloc_count() > before;
    snprintf(ctx, sizeof(ctx),
             "row %d: -Wl,--wrap=malloc reached the code under test (no 0xbe fill "
             "means the row would pass on clean memory)",
             row);
    goo_check(wrapped, ctx);
    if (!wrapped) {
        return false;
    }
    const unsigned char* bytes = (const unsigned char*)obj + offset;
    bool zero = true;
    for (size_t i = 0; i < size; i++) {
        if (bytes[i] != 0) {
            zero = false;
            break;
        }
    }
    snprintf(ctx, sizeof(ctx), "row %d: %s is zero on a fresh %s when malloc returns 0xbe",
             row, field, type_name);
    goo_check(zero, ctx);
    return zero;
}

#endif // DIRTY_MALLOC_H
