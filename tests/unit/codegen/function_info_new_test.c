// function_info_new() must give every field a defined value, whatever the
// allocator hands it.
//
// WHY THIS EXISTS. function_info_new() sets each field by hand after an
// xmalloc, and the three ARC release fields were set only later, in
// codegen_enter_function(). Every caller reaches that call before anything
// reads them, so no build misbehaves today. But function_info_free() calls
// free(info->arc_release_slots), so a caller that freed a FunctionInfo before
// entering it would free a garbage pointer. Correctness should not depend on a
// second function running. Found by the 2026-12-11 audit of xmalloc'd structs
// filled field by field (the class of the variable_new SEGV, #466).
//
// HOW THE HEAP IS MADE DIRTY, AND THE GUARD: tests/unit/dirty_malloc.h.
//
// A FunctionInfo whose release fields are not zero is NOT freed: freeing it
// would pass 0xbe bytes to free() and abort the run before the verdict. The
// leak is the price of a readable failure.

#include "codegen.h"
#include "dirty_malloc.h"
#include "goo_check.h"
#include "src/codegen/function_frame.h"
#include <llvm-c/Core.h>
#include <stddef.h>

typedef struct {
    int         row;
    const char* field;
    size_t      offset;
    size_t      size;
} TestRow;

#define FIELD(n, f) { n, #f, offsetof(FunctionInfo, f), sizeof(((FunctionInfo*)0)->f) }

static TestRow rows[] = {
    FIELD(1, arc_release_slots),
    FIELD(2, arc_release_count),
    FIELD(3, arc_release_capacity),
};

int main(void) {
    size_t nrows = sizeof(rows) / sizeof(rows[0]);
    goo_check_expect((int)nrows);

    LLVMContextRef context = LLVMContextCreate();
    LLVMModuleRef module = LLVMModuleCreateWithNameInContext("function_info_new_test", context);
    LLVMTypeRef fn_type = LLVMFunctionType(LLVMVoidTypeInContext(context), NULL, 0, 0);
    LLVMValueRef fn = LLVMAddFunction(module, "f", fn_type);

    for (size_t r = 0; r < nrows; r++) {
        TestRow* row = &rows[r];
        goo_check_row(row->row, row->field);

        unsigned long before = dirty_malloc_count();
        FunctionInfo* info = function_info_new("f", fn, NULL);
        goo_check(info != NULL, "function_info_new returned a FunctionInfo");
        if (!info) continue;

        dirty_check_zero_field(row->row, "FunctionInfo", row->field, info, row->offset,
                               row->size, before);
        if (info->arc_release_slots == NULL && info->arc_release_count == 0 &&
            info->arc_release_capacity == 0) {
            function_info_free(info);
        }
    }

    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    return goo_check_done("function_info_new");
}
