// type_checker_new() must give every field a defined value, whatever the
// allocator hands it.
//
// WHY THIS EXISTS. type_checker_new() sets each field by hand after an xmalloc
// and never set current_return_type. Checking a function saves the field and
// restores it afterwards (type_checker.c, the function-body check), so outside
// every function the checker holds whatever bytes the heap block held. A `try`
// or an `error(...)` outside a function reads it to decide whether to reject
// the expression, and type_is_error_union() then follows that pointer. A plain
// build usually gets a fresh, zeroed page and reads NULL by luck: the same
// shape as the variable_new owner_pkg SEGV (#466). Found by the 2026-12-11
// audit of xmalloc'd structs filled field by field.
//
// HOW THE HEAP IS MADE DIRTY, AND THE GUARD: tests/unit/dirty_malloc.h.
//
// ROW 1 IS THE LOAD-BEARING ONE. Rows 2-5 are fields no code in src/ reads
// today (the registries of the frameworks moved to attic/); they are here so a
// reader that comes back finds them defined.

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

#define FIELD(n, f) { n, #f, offsetof(TypeChecker, f), sizeof(((TypeChecker*)0)->f) }

static TestRow rows[] = {
    FIELD(1, current_return_type),
    FIELD(2, constraint_engine),
    FIELD(3, concept_registry),
    FIELD(4, hkt_registry),
    FIELD(5, protocol_registry),
};

int main(void) {
    size_t nrows = sizeof(rows) / sizeof(rows[0]);
    goo_check_expect((int)nrows);

    for (size_t r = 0; r < nrows; r++) {
        TestRow* row = &rows[r];
        goo_check_row(row->row, row->field);

        unsigned long before = dirty_malloc_count();
        TypeChecker* checker = type_checker_new();
        goo_check(checker != NULL, "type_checker_new returned a TypeChecker");
        if (!checker) continue;

        dirty_check_zero_field(row->row, "TypeChecker", row->field, checker, row->offset,
                               row->size, before);
        type_checker_free(checker);
    }

    return goo_check_done("type_checker_new");
}
