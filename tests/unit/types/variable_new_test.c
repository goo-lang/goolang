// variable_new() must give every field a defined value, whatever the allocator
// hands it.
//
// WHY THIS EXISTS. 9dfe5e28 (2026-07-11) added `owner_pkg` to struct Variable,
// and variable_new() -- which sets each field by hand after an xmalloc --
// never set it. Only the package export copy and the monomorphization alias
// assign it, so every other Variable carried whatever bytes the heap block
// held. comptime_instantiate() reads fn_var->owner_pkg for a LOCAL comptime
// function, and under ASan (which fills new blocks with 0xbe) the compiler
// crashed with a SEGV at monomorphize.c:827. A plain build usually got a fresh,
// zeroed page and read NULL by luck, which is why it survived five months.
//
// HOW THE HEAP IS MADE DIRTY. A test that allocates on a fresh heap proves
// nothing, because fresh pages are zero. So each row first frees a block of
// sizeof(Variable) filled with 0xbe; glibc's per-thread cache hands that same
// block to the next malloc of the size. Under ASan the quarantine stops the
// reuse, but ASan fills every new block with 0xbe itself. If neither holds,
// the row FAILS with "could not dirty the heap" instead of passing on clean
// memory -- a silent pass is the failure this suite exists to prevent.
//
// ROW 1 IS THE LOAD-BEARING ONE (the field that crashed the compiler). The
// other rows are the remaining fields whose default is zero, so a future field
// is caught the same way the moment someone adds its row.

#include "types.h"
#include "../goo_check.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SANITIZE_ADDRESS__)
#define GOO_UNDER_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define GOO_UNDER_ASAN 1
#endif
#endif
#ifndef GOO_UNDER_ASAN
#define GOO_UNDER_ASAN 0
#endif

typedef struct {
    int         row;
    const char* field;
    size_t      offset;
    size_t      size;
} TestRow;

#define FIELD(n, f) { n, #f, offsetof(Variable, f), sizeof(((Variable*)0)->f) }

static TestRow rows[] = {
    FIELD(1, owner_pkg),
    FIELD(2, comptime_value),
    FIELD(3, package),
    FIELD(4, next),
    FIELD(5, decl_node),
    FIELD(6, generic_decl),
    FIELD(7, func_decl_node),
    FIELD(8, type_param_count),
    FIELD(9, const_int_value),
    FIELD(10, is_captured),
    FIELD(11, is_loop_var),
    FIELD(12, is_generic),
};

// Leaves a freed, 0xbe-filled block of sizeof(Variable) at the head of the
// allocator's cache and returns its address, for the reuse check. The address
// is kept as an integer: a pointer to freed memory may not even be compared.
static uintptr_t dirty_one_block(void) {
    unsigned char* p = malloc(sizeof(Variable));
    if (!p) return 0;
    memset(p, 0xbe, sizeof(Variable));
    uintptr_t at = (uintptr_t)p;
    free(p);
    return at;
}

static int all_zero(const unsigned char* bytes, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (bytes[i] != 0) return 0;
    }
    return 1;
}

int main(void) {
    size_t nrows = sizeof(rows) / sizeof(rows[0]);
    goo_check_expect((int)nrows);

    Position pos = {1, 1, 0, "variable_new_test.goo"};
    char ctx[320];

    for (size_t r = 0; r < nrows; r++) {
        TestRow* row = &rows[r];
        goo_check_row(row->row, row->field);

        uintptr_t dirty = dirty_one_block();
        Variable* v = variable_new("x", NULL, pos);
        snprintf(ctx, sizeof(ctx), "row %d: variable_new returned a Variable", row->row);
        goo_check(v != NULL, ctx);
        if (!v) continue;

        int dirtied = GOO_UNDER_ASAN || (uintptr_t)v == dirty;
        snprintf(ctx, sizeof(ctx),
                 "row %d: could not dirty the heap (the allocator did not reuse the "
                 "0xbe block, and this is not an ASan build), so the row proves nothing",
                 row->row);
        goo_check(dirtied, ctx);

        if (dirtied) {
            snprintf(ctx, sizeof(ctx),
                     "row %d: %s is zero on a new Variable built from a dirty block",
                     row->row, row->field);
            goo_check(all_zero((const unsigned char*)v + row->offset, row->size), ctx);
        }
        variable_free(v);
    }

    return goo_check_done("variable_new");
}
