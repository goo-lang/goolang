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
// nothing, because fresh pages are zero. The BUILD target links this test
// statically with -Wl,--wrap=malloc, so every malloc in the code under test
// goes through __wrap_malloc below, which fills the block with 0xbe. calloc is
// not wrapped: memory it returns is zero by contract. The first version of
// this test instead freed a 0xbe block and counted on malloc handing it back;
// glibc 2.39 (CI's Ubuntu 24.04) does not hand it to calloc, so that version
// could not tell a fixed variable_new from an untestable one.
//
// THE GUARD. If the link flag is lost, nothing is dirty and every row would
// pass on clean memory. variable_new copies its name with types.c's own
// malloc, so each row also checks that __wrap_malloc ran during the call. A
// silent pass is the failure this suite exists to prevent.
//
// ROW 1 IS THE LOAD-BEARING ONE (the field that crashed the compiler). The
// other rows are the remaining fields whose default is zero, so a future field
// is caught the same way the moment someone adds its row.

#include "types.h"
#include "../goo_check.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void* __real_malloc(size_t size);
void* __wrap_malloc(size_t size);

static unsigned long g_wrapped_mallocs;

void* __wrap_malloc(size_t size) {
    void* p = __real_malloc(size);
    if (p) {
        memset(p, 0xbe, size);
        g_wrapped_mallocs++;
    }
    return p;
}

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

        unsigned long before = g_wrapped_mallocs;
        Variable* v = variable_new("x", NULL, pos);
        snprintf(ctx, sizeof(ctx), "row %d: variable_new returned a Variable", row->row);
        goo_check(v != NULL, ctx);
        if (!v) continue;

        int wrapped = g_wrapped_mallocs > before;
        snprintf(ctx, sizeof(ctx),
                 "row %d: -Wl,--wrap=malloc reached types.c (no 0xbe fill means "
                 "the row would pass on clean memory)",
                 row->row);
        goo_check(wrapped, ctx);

        if (wrapped) {
            snprintf(ctx, sizeof(ctx),
                     "row %d: %s is zero on a new Variable when malloc returns 0xbe",
                     row->row, row->field);
            goo_check(all_zero((const unsigned char*)v + row->offset, row->size), ctx);
        }
        variable_free(v);
    }

    return goo_check_done("variable_new");
}
