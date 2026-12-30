// codegen_new() and codegen_free(): a new generator is empty, and two do not share a module.

#include "codegen.h"
#include "goo_check.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/generator.h"
#include <llvm-c/Core.h>

int main(void) {
    goo_check_expect(4);
    CodeGenerator* a = codegen_new("a");
    CodeGenerator* b = codegen_new("b");
    goo_check_row(1, "there is a generator");
    goo_check(a && b, "codegen_new");
    if (!a || !b) { return goo_check_done("the generator"); }

    goo_check_row(2, "it knows the runtime library and no current function");
    goo_check(LLVMGetNamedFunction(a->module, "goo_alloc") != NULL, "goo_alloc");
    goo_check(!a->current_function && !a->current_function_info, "current function");
    goo_check(a->func_lit_counter == 0 && a->value_table_size == 0, "counters");

    // A NULL here makes arc_locals.c refuse each release, which leaks and prints nothing.
    goo_check_row(3, "the release of an object asks the escape pre-pass");
    goo_check(a->object_address_lives_on == codegen_object_address_lives_on, "the hook");

    goo_check_row(4, "two generators have two modules");
    LLVMTypeRef none = LLVMVoidTypeInContext(a->context);
    LLVMAddFunction(a->module, "only_in_a", LLVMFunctionType(none, NULL, 0, 0));
    codegen_free(a);
    goo_check(LLVMGetNamedFunction(b->module, "only_in_a") == NULL, "only_in_a");
    codegen_free(b);
    codegen_free(NULL);
    return goo_check_done("the generator");
}
