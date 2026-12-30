// The thunks behind a function value: `<name>.__thunk` and `<name>.__bound_thunk`.
//
// The name is the only key of a thunk. Two functions that get one thunk call the wrong function
// with no message, so a symbol must stay complete, whatever its length.

#include "codegen.h"
#include "types.h"
#include "goo_check.h"
#include "src/codegen/function_values.h"
#include "src/codegen/generator.h"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <string.h>

enum { LONG_NAME = 600 };

static LLVMValueRef add_function(CodeGenerator* cg, const char* name, Type* type) {
    return LLVMAddFunction(cg->module, name, codegen_get_function_type(cg, type));
}

// The call in a thunk.
static LLVMValueRef call_in(LLVMValueRef thunk) {
    for (LLVMValueRef i = LLVMGetFirstInstruction(LLVMGetEntryBasicBlock(thunk)); i;
         i = LLVMGetNextInstruction(i)) {
        if (LLVMIsACallInst(i)) { return i; }
    }
    return NULL;
}

static LLVMValueRef callee_of(LLVMValueRef thunk) {
    LLVMValueRef call = call_in(thunk);
    return call ? LLVMGetCalledValue(call) : NULL;
}

// Argument `arg` of the call is parameter `param` of the thunk.
static bool passes(LLVMValueRef thunk, unsigned arg, unsigned param) {
    LLVMValueRef call = call_in(thunk);
    return call && arg < LLVMGetNumArgOperands(call) &&
           LLVMGetOperand(call, arg) == LLVMGetParam(thunk, param);
}

// The first argument of the call is a load from the env, which is parameter 0 of the thunk.
static bool loads_receiver(LLVMValueRef thunk) {
    LLVMValueRef call = call_in(thunk);
    LLVMValueRef receiver = call ? LLVMGetOperand(call, 0) : NULL;
    return receiver && LLVMIsALoadInst(receiver) &&
           LLVMGetOperand(receiver, 0) == LLVMGetParam(thunk, 0);
}

int main(void) {
    goo_check_expect(5);
    TypeChecker* checker = type_checker_new();
    CodeGenerator* cg = codegen_new("function_values_test");
    Type* i64 = type_checker_get_builtin(checker, TYPE_INT64);
    Type* two[] = {i64, i64};
    Type* binary = type_function(two, 2, i64);
    Type* unary = type_function(two, 1, i64);

    LLVMValueRef outer = add_function(cg, "outer", unary);
    LLVMBasicBlockRef block = LLVMAppendBasicBlockInContext(cg->context, outer, "entry");
    LLVMPositionBuilderAtEnd(cg->builder, block);

    LLVMValueRef add = add_function(cg, "add", binary);
    LLVMValueRef thunk = codegen_get_func_thunk(cg, checker, binary, add, "add");
    goo_check_row(1, "a thunk calls its function, and the env comes before the parameters");
    goo_check(thunk && LLVMCountParams(thunk) == 3U, "env and two parameters");
    goo_check(thunk && callee_of(thunk) == add, "the callee");
    goo_check(thunk && passes(thunk, 0, 1) && passes(thunk, 1, 2), "each argument");
    goo_check(LLVMGetInsertBlock(cg->builder) == block, "the insert point does not move");

    goo_check_row(2, "a second value of one function gets the same thunk, with one body");
    goo_check(codegen_get_func_thunk(cg, checker, binary, add, "add") == thunk, "the thunk");
    goo_check(thunk && LLVMCountBasicBlocks(thunk) == 1U, "one block");

    goo_check_row(3, "a bound method takes its receiver from the env");
    LLVMValueRef method = add_function(cg, "T__add", binary);
    LLVMValueRef bound = codegen_get_method_bound_thunk(cg, unary, binary, method, "T__add");
    goo_check(bound && LLVMCountParams(bound) == 2U, "env and one parameter");
    goo_check(bound && callee_of(bound) == method, "the callee");
    goo_check(bound && loads_receiver(bound), "the receiver");
    goo_check(bound && passes(bound, 1, 1), "the argument");
    goo_check(LLVMGetInsertBlock(cg->builder) == block, "the insert point does not move");

    goo_check_row(4, "two long names that differ in the last character");
    char name[LONG_NAME + 1];
    memset(name, 'a', LONG_NAME);
    name[LONG_NAME] = '\0';
    LLVMValueRef first = add_function(cg, name, unary);
    name[LONG_NAME - 1] = 'b';
    LLVMValueRef second = add_function(cg, name, unary);
    LLVMValueRef first_thunk = codegen_get_func_thunk(cg, checker, unary, first, "first");
    LLVMValueRef second_thunk = codegen_get_func_thunk(cg, checker, unary, second, "second");
    goo_check(first_thunk != second_thunk, "two thunks");
    goo_check(second_thunk && callee_of(second_thunk) == second, "the callee of the second");

    goo_check_row(5, "LLVM accepts each thunk");
    goo_check(!LLVMVerifyFunction(thunk, LLVMReturnStatusAction), "the thunk");
    goo_check(!LLVMVerifyFunction(bound, LLVMReturnStatusAction), "the bound thunk");

    type_free(binary);
    type_free(unary);
    codegen_free(cg);
    type_checker_free(checker);
    return goo_check_done("the function values");
}
