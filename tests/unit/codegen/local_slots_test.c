// codegen_alloc_local(): a stack slot comes in the entry block, a heap slot at the declaration.
//
// The place matters in a loop. An alloca at the declaration takes stack in each iteration. A heap
// slot in the entry block gives one variable to all iterations, and Go gives each its own.

#include "ast.h"
#include "codegen.h"
#include "parser.h"
#include "goo_check.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/generator.h"
#include "src/codegen/local_slots.h"
#include <llvm-c/Core.h>

static void check_slot(CodeGenerator* cg, LLVMBasicBlockRef body, LLVMValueRef slot,
                       bool on_heap) {
    goo_check(slot != NULL, "there is a slot");
    if (!slot) { return; }
    LLVMBasicBlockRef entry = cg->current_function_info->entry_block;
    goo_check((LLVMIsACallInst(slot) != NULL) == on_heap, "a call of goo_alloc only for the heap");
    goo_check((LLVMIsAAllocaInst(slot) != NULL) == !on_heap, "an alloca only for the stack");
    goo_check(LLVMGetInstructionParent(slot) == (on_heap ? body : entry), "the block of the slot");
    goo_check(LLVMGetInsertBlock(cg->builder) == body, "the insert point does not move");
}

int main(void) {
    goo_check_expect(4);
    goo_check_row(1, "the fixture parses");
    const bool ready =
        parse_input("package main\nfunc f() { x := 1; y := 2; p := &y }\n", "test.goo") == 0 &&
        ast_root;
    goo_check(ready, "parse_input");
    if (!ready) { return goo_check_done("the slot of a local"); }

    CodeGenerator* cg = codegen_new("local_slots_test");
    LLVMTypeRef none = LLVMVoidTypeInContext(cg->context);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(cg->context);
    LLVMValueRef fn = LLVMAddFunction(cg->module, "f", LLVMFunctionType(none, NULL, 0, 0));
    FunctionInfo* info = function_info_new("f", fn, NULL);
    info->entry_block = LLVMAppendBasicBlockInContext(cg->context, fn, "entry");
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(cg->context, fn, "body");
    codegen_enter_function(cg, info);
    LLVMPositionBuilderAtEnd(cg->builder, body);
    // No declaration: each local with an address goes to the heap.
    FuncDeclNode* f = (FuncDeclNode*)((ProgramNode*)ast_root)->decls;
    escape_prepass_compute(cg, NULL, f->body, NULL);

    goo_check_row(2, "a local with no address: the stack");
    check_slot(cg, body, codegen_alloc_local(cg, i64, "x"), false);
    goo_check_row(3, "a local with an address, in a body with no declaration: the heap");
    check_slot(cg, body, codegen_alloc_local(cg, i64, "y"), true);
    goo_check_row(4, "a captured local: the heap, with no address of it");
    check_slot(cg, body, codegen_alloc_local_promoted(cg, i64, "x", 1), true);

    codegen_exit_function(cg);
    function_info_free(info);
    codegen_free(cg);
    ast_node_free(ast_root);
    ast_root = NULL;
    return goo_check_done("the slot of a local");
}
