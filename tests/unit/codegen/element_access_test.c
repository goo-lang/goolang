// The index of an element, its bounds check, and the store of a whole array.
//
// A check that lets one bad index through is a read outside the array, so the rows look at the
// comparison, at both of its operands and at the block of each result.

#include "ast.h"
#include "codegen.h"
#include "types.h"
#include "goo_check.h"
#include "src/codegen/element_access.h"
#include "src/codegen/generator.h"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <string.h>

static LLVMValueRef function_new(CodeGenerator* cg, const char* name, LLVMTypeRef param, unsigned count) {
    LLVMTypeRef params[] = {param, param};
    LLVMTypeRef type = LLVMFunctionType(LLVMVoidTypeInContext(cg->context), params, count, 0);
    LLVMValueRef fn = LLVMAddFunction(cg->module, name, type);
    LLVMPositionBuilderAtEnd(cg->builder, LLVMAppendBasicBlockInContext(cg->context, fn, "entry"));
    return fn;
}

static long long widened(CodeGenerator* cg, Type* type, unsigned bits, unsigned long long value) {
    LLVMTypeRef llvm_type = LLVMIntTypeInContext(cg->context, bits);
    ValueInfo index = {.llvm_value = LLVMConstInt(llvm_type, value, 0), .goo_type = type};
    LLVMValueRef result = codegen_widen_index(cg, &index);
    goo_check(LLVMGetIntTypeWidth(LLVMTypeOf(result)) == 64U, "64 bits");
    return LLVMConstIntGetSExtValue(result);
}

static void check_bounds_check(CodeGenerator* cg, int row) {
    LLVMTypeRef i64 = LLVMInt64TypeInContext(cg->context);
    LLVMValueRef fn = function_new(cg, "element", i64, 2);
    LLVMBasicBlockRef entry = LLVMGetInsertBlock(cg->builder);
    ASTNode expr = {.pos = {.filename = "test.goo", .line = 42}};
    codegen_emit_bounds_check(cg, LLVMGetParam(fn, 0), LLVMGetParam(fn, 1), &expr);
    LLVMBasicBlockRef after = LLVMGetInsertBlock(cg->builder);
    LLVMBuildRetVoid(cg->builder);

    goo_check_row(row, "index >= length as unsigned numbers");
    LLVMValueRef branch = LLVMGetBasicBlockTerminator(entry);
    const bool conditional = branch && LLVMIsACondBrInst(branch);
    goo_check(conditional, "a branch");
    if (!conditional) { return; }
    LLVMValueRef test = LLVMGetCondition(branch);
    goo_check(LLVMGetICmpPredicate(test) == LLVMIntUGE, "a negative index is a large number");
    goo_check(LLVMGetOperand(test, 0) == LLVMGetParam(fn, 0), "the index");
    goo_check(LLVMGetOperand(test, 1) == LLVMGetParam(fn, 1), "the length");

    goo_check_row(row + 1, "a bad index calls goo_bounds_fail and does not come back");
    LLVMBasicBlockRef bad = LLVMGetSuccessor(branch, 0);
    LLVMValueRef end = LLVMGetBasicBlockTerminator(bad);
    LLVMValueRef call = end ? LLVMGetPreviousInstruction(end) : NULL;
    goo_check(end && LLVMIsAUnreachableInst(end), "unreachable");
    goo_check(call && LLVMIsACallInst(call) &&
                  LLVMGetCalledValue(call) == LLVMGetNamedFunction(cg->module, "goo_bounds_fail"),
              "goo_bounds_fail");
    goo_check(call && LLVMGetOperand(call, 0) == LLVMGetParam(fn, 0), "the index for the message");
    goo_check(call && LLVMGetOperand(call, 1) == LLVMGetParam(fn, 1), "the length for the message");
    goo_check(call && LLVMConstIntGetZExtValue(LLVMGetOperand(call, 3)) == 42U, "the line");

    goo_check_row(row + 2, "a good index goes on, and the next code comes there");
    goo_check(LLVMGetSuccessor(branch, 1) == after, "the insert point");
    goo_check(!LLVMVerifyFunction(fn, LLVMPrintMessageAction), "LLVM accepts the function");
}

// The instruction that a store of `value` gives.
static LLVMValueRef stored(CodeGenerator* cg, LLVMValueRef value) {
    LLVMValueRef slot = LLVMBuildAlloca(cg->builder, LLVMTypeOf(value), "slot");
    codegen_build_store(cg, value, slot);
    return LLVMGetLastInstruction(LLVMGetInsertBlock(cg->builder));
}

static bool is_store(LLVMValueRef instruction) { return LLVMIsAStoreInst(instruction) != NULL; }

// The length of a memset, or 0 for each other instruction.
static unsigned long long memset_bytes(LLVMValueRef instruction) {
    return LLVMIsAMemSetInst(instruction) ? LLVMConstIntGetZExtValue(LLVMGetOperand(instruction, 2)) : 0U;
}

static void check_stores(CodeGenerator* cg, int row) {
    // The driver sets the layout of the target. The default one aligns an i64 to 4 bytes.
    LLVMSetDataLayout(cg->module, "e-i64:64");
    LLVMValueRef fn = function_new(cg, "stores", LLVMInt64TypeInContext(cg->context), 0);
    LLVMTypeRef i8 = LLVMInt8TypeInContext(cg->context);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(cg->context);

    goo_check_row(row, "a zero array of 1024 bytes is a memset, and a smaller one is a store");
    goo_check(memset_bytes(stored(cg, LLVMConstNull(LLVMArrayType2(i64, 128)))) == 1024U, "1024 bytes");
    goo_check(is_store(stored(cg, LLVMConstNull(LLVMArrayType2(i64, 127)))), "1016 bytes");

    goo_check_row(row + 1, "the length counts the gaps in a struct");
    LLVMTypeRef fields[] = {i8, i64};
    LLVMTypeRef padded = LLVMStructTypeInContext(cg->context, fields, 2, 0);
    goo_check(memset_bytes(stored(cg, LLVMConstNull(LLVMArrayType2(padded, 100)))) == 1600U, "1600 bytes");
    LLVMTypeRef large[] = {LLVMArrayType2(padded, 100), i8};
    goo_check(memset_bytes(stored(cg, LLVMConstNull(LLVMStructTypeInContext(cg->context, large, 2, 0)))) == 1608U,
              "a struct too, with the gap at its end");

    goo_check_row(row + 2, "a value that is not zero is a store");
    LLVMValueRef ones[128];
    for (size_t i = 0; i < 128U; i++) { ones[i] = LLVMConstInt(i64, 1, 0); }
    goo_check(is_store(stored(cg, LLVMConstArray2(i64, ones, 128))), "ones");
    goo_check(is_store(stored(cg, LLVMConstNull(i64))), "one zero number");

    LLVMBuildRetVoid(cg->builder);
    goo_check(!LLVMVerifyFunction(fn, LLVMPrintMessageAction), "LLVM accepts the function");
}

int main(void) {
    goo_check_expect(9);
    TypeChecker* checker = type_checker_new();
    CodeGenerator* cg = codegen_new("element_access_test");

    goo_check_row(1, "an unsigned index of 255 is not -1");
    goo_check(widened(cg, type_checker_get_builtin(checker, TYPE_UINT8), 8, 255) == 255, "uint8");
    goo_check_row(2, "a signed index keeps its sign, so the check sees a negative one");
    goo_check(widened(cg, type_checker_get_builtin(checker, TYPE_INT8), 8, 255) == -1, "int8");
    goo_check_row(3, "an index of 64 bits stays, and a wider one is cut");
    goo_check(widened(cg, type_checker_get_builtin(checker, TYPE_INT64), 64, 9) == 9, "int64");
    goo_check(widened(cg, NULL, 128, 9) == 9, "128 bits");

    check_bounds_check(cg, 4);
    check_stores(cg, 7);

    codegen_free(cg);
    type_checker_free(checker);
    return goo_check_done("the access to an element");
}
