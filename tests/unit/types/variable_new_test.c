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
// HOW THE HEAP IS MADE DIRTY, AND THE GUARD: tests/unit/dirty_malloc.h.
//
// ROW 1 IS THE LOAD-BEARING ONE (the field that crashed the compiler). The
// other rows are the remaining fields whose default is zero, so a future field
// is caught the same way the moment someone adds its row.

#include "types.h"
#include "dirty_malloc.h"
#include "goo_check.h"
#include <stddef.h>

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
    FIELD(13, generic_home),
};

int main(void) {
    size_t nrows = sizeof(rows) / sizeof(rows[0]);
    goo_check_expect((int)nrows);

    Position pos = {1, 1, 0, "variable_new_test.goo"};

    for (size_t r = 0; r < nrows; r++) {
        TestRow* row = &rows[r];
        goo_check_row(row->row, row->field);

        unsigned long before = dirty_malloc_count();
        Variable* v = variable_new("x", NULL, pos);
        goo_check(v != NULL, "variable_new returned a Variable");
        if (!v) continue;

        dirty_check_zero_field(row->row, "Variable", row->field, v, row->offset, row->size,
                               before);
        variable_free(v);
    }

    return goo_check_done("variable_new");
}
