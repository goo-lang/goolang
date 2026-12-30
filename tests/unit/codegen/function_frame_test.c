// codegen_enter_function() and codegen_exit_function(): what one function leaves for the next.
//
// The value table is one list for the whole module. A value that stays after its function gives
// an instruction of another function to the next lookup, and LLVM refuses that module. A goto
// label or a release slot that stays gives a jump or a release in the wrong function.

#include "codegen.h"
#include "goo_check.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/values.h"
#include <llvm-c/Core.h>
#include <stdlib.h>

static LLVMValueRef add_function(LLVMModuleRef module, const char* name) {
    LLVMTypeRef none = LLVMVoidTypeInContext(LLVMGetModuleContext(module));
    return LLVMAddFunction(module, name, LLVMFunctionType(none, NULL, 0, 0));
}

static void add_value(CodeGenerator* cg, const char* name) {
    codegen_add_value(cg, value_info_new(name, NULL, NULL));
}

static void check_enter(CodeGenerator* cg, FunctionInfo* f) {
    // What an earlier function left.
    cg->cfctx.goto_label_count = 3;
    f->arc_release_count = 2;

    goo_check_row(1, "enter makes the function current");
    goo_check(codegen_enter_function(cg, f) == 1, "the result is 1");
    goo_check(cg->current_function == f->function, "current_function");
    goo_check(cg->current_function_info == f, "current_function_info");

    goo_check_row(2, "enter starts with no goto label and no release slot");
    goo_check(cg->cfctx.goto_label_count == 0, "goto labels");
    goo_check(f->arc_release_count == 0 && !f->arc_release_slots, "release slots");
}

static void check_exit(CodeGenerator* cg) {
    ValueInfo* local = value_info_new("local", NULL, NULL);
    codegen_add_value(cg, local);

    goo_check_row(3, "a local is in the table, and exit removes it");
    goo_check(codegen_lookup_value(cg, "local") == local, "before the exit");
    codegen_exit_function(cg);
    goo_check(codegen_lookup_value(cg, "local") == NULL, "after the exit");
    value_info_free(local);

    goo_check_row(4, "exit keeps a value from before the function");
    goo_check(codegen_lookup_value(cg, "global") != NULL, "global");

    goo_check_row(5, "after exit no function is current");
    goo_check(!cg->current_function && !cg->current_function_info, "current function");
}

// A function literal: its code comes in the middle of the outer function. The caller keeps the
// mark of the outer function, as codegen_generate_func_lit does.
static void check_nested(CodeGenerator* cg, FunctionInfo* outer, FunctionInfo* inner) {
    codegen_enter_function(cg, outer);
    ValueInfo* outer_local = value_info_new("outer_local", NULL, NULL);
    codegen_add_value(cg, outer_local);
    const size_t mark = cg->value_table_function_start;

    codegen_enter_function(cg, inner);
    ValueInfo* inner_local = value_info_new("inner_local", NULL, NULL);
    codegen_add_value(cg, inner_local);
    codegen_exit_function(cg);
    cg->value_table_function_start = mark;

    goo_check_row(6, "the exit of a literal keeps the locals of the outer function");
    goo_check(codegen_lookup_value(cg, "inner_local") == NULL, "inner_local");
    goo_check(codegen_lookup_value(cg, "outer_local") == outer_local, "outer_local");
    codegen_exit_function(cg);
    goo_check(codegen_lookup_value(cg, "outer_local") == NULL, "outer_local after its exit");
    value_info_free(inner_local);
    value_info_free(outer_local);
}

int main(void) {
    goo_check_expect(7);
    LLVMContextRef context = LLVMContextCreate();
    LLVMModuleRef module = LLVMModuleCreateWithNameInContext("function_frame_test", context);
    FunctionInfo* f = function_info_new("f", add_function(module, "f"), NULL);
    FunctionInfo* literal = function_info_new("literal", add_function(module, "literal"), NULL);
    CodeGenerator* cg = calloc(1, sizeof(CodeGenerator));
    if (!f || !literal || !cg) { return 2; }
    add_value(cg, "global");

    check_enter(cg, f);
    check_exit(cg);
    check_nested(cg, f, literal);

    goo_check_row(7, "enter refuses a missing argument");
    goo_check(codegen_enter_function(cg, NULL) == 0, "no function");
    goo_check(codegen_enter_function(NULL, f) == 0, "no generator");
    codegen_exit_function(NULL);

    value_info_free(codegen_lookup_value(cg, "global"));
    free(cg->value_table);
    free(cg);
    function_info_free(literal);
    function_info_free(f);
    LLVMDisposeModule(module);
    LLVMContextDispose(context);
    return goo_check_done("the frame of a function");
}
