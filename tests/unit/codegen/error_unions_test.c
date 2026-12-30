// The value of a !T: the flag, the value and the error, and the result of `return`.
//
// Each part is a constant, so LLVM gives constants back and no function is necessary.

#include "codegen.h"
#include "types.h"
#include "goo_check.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/generator.h"
#include <llvm-c/Core.h>

static LLVMValueRef part(LLVMValueRef error_union, unsigned index) {
    return LLVMGetAggregateElement(LLVMGetAggregateElement(error_union, 1), index);
}

static long long number(LLVMValueRef value) { return LLVMConstIntGetSExtValue(value); }

int main(void) {
    goo_check_expect(6);
    TypeChecker* checker = type_checker_new();
    CodeGenerator* cg = codegen_new("error_unions_test");
    Type* i64 = type_checker_get_builtin(checker, TYPE_INT64);
    Type* i32 = type_checker_get_builtin(checker, TYPE_INT32);
    Type* i8 = type_checker_get_builtin(checker, TYPE_INT8);
    Type* wide = type_error_union(i64, type_checker_error_type(checker));
    Type* narrow = type_error_union(i8, type_checker_error_type(checker));
    LLVMTypeRef wide_l = codegen_type_to_llvm(cg, wide);
    LLVMTypeRef narrow_l = codegen_type_to_llvm(cg, narrow);
    LLVMValueRef seven = LLVMConstInt(codegen_type_to_llvm(cg, i64), 7, 0);
    LLVMValueRef message = LLVMConstNull(LLVMStructGetTypeAtIndex(LLVMStructGetTypeAtIndex(wide_l, 1), 1));

    goo_check_row(1, "a success");
    LLVMValueRef success = codegen_create_error_union_success(cg, wide_l, seven);
    goo_check(LLVMTypeOf(success) == wide_l, "the type");
    goo_check(LLVMIsNull(codegen_error_union_is_error(cg, success)), "the flag");
    goo_check(codegen_error_union_get_value(cg, success) == seven, "the value");
    goo_check(LLVMIsUndef(part(success, 1)), "no error");

    goo_check_row(2, "an error");
    LLVMValueRef error = codegen_create_error_union_error(cg, wide_l, message);
    goo_check(LLVMTypeOf(error) == wide_l, "the type");
    goo_check(number(codegen_error_union_is_error(cg, error)) != 0, "the flag");
    goo_check(codegen_error_union_get_error(cg, error) == message, "the error");
    goo_check(LLVMIsUndef(part(error, 0)), "no value");

    goo_check_row(3, "a narrow integer gets the width of the T, with its sign");
    LLVMValueRef minus = LLVMConstInt(codegen_type_to_llvm(cg, i32), (unsigned long long)-5, 1);
    success = codegen_create_error_union_success(cg, wide_l, minus);
    LLVMValueRef value = codegen_error_union_get_value(cg, success);
    goo_check(number(value) == -5, "-5");
    goo_check(LLVMTypeOf(value) == codegen_type_to_llvm(cg, i64), "64 bits");
    goo_check_row(4, "a wide integer too");
    success = codegen_create_error_union_success(cg, narrow_l, seven);
    value = codegen_error_union_get_value(cg, success);
    goo_check(number(value) == 7, "7");
    goo_check(LLVMTypeOf(value) == codegen_type_to_llvm(cg, i8), "8 bits");

    goo_check_row(5, "return of a T in a function that gives a !T");
    LLVMValueRef result = codegen_generate_error_return(cg, seven, i64, wide);
    goo_check(result && LLVMTypeOf(result) == wide_l, "the type");
    goo_check(result && LLVMIsNull(codegen_error_union_is_error(cg, result)), "a success");
    goo_check(result && codegen_error_union_get_value(cg, result) == seven, "the value");

    goo_check_row(6, "each other return gives its value as it is");
    goo_check(codegen_generate_error_return(cg, error, wide, wide) == error, "a !T for a !T");
    goo_check(codegen_generate_error_return(cg, seven, i64, i64) == seven, "a T for a T");

    codegen_free(cg);
    type_checker_free(checker);
    return goo_check_done("the value of a !T");
}
