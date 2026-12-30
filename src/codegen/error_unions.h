// The value of a !T: { i1 is_error, { value, error } }. The two getters read their part and do
// not test the flag.
#ifndef ERROR_UNIONS_H
#define ERROR_UNIONS_H

#include "codegen.h"
#include "types.h"

// `union_type` is the LLVM type of the !T. An integer `value` gets the width of the T.
LLVMValueRef codegen_create_error_union_success(CodeGenerator* codegen, LLVMTypeRef union_type,
                                                LLVMValueRef value, Type* value_type);
LLVMValueRef codegen_create_error_union_error(CodeGenerator* codegen, LLVMTypeRef union_type,
                                              LLVMValueRef error_value);

LLVMValueRef codegen_error_union_is_error(CodeGenerator* codegen, LLVMValueRef error_union);
LLVMValueRef codegen_error_union_get_value(CodeGenerator* codegen, LLVMValueRef error_union);
LLVMValueRef codegen_error_union_get_error(CodeGenerator* codegen, LLVMValueRef error_union);

// The value that `return` gives: a T in a function with the result !T becomes a success.
LLVMValueRef codegen_generate_error_return(CodeGenerator* codegen, LLVMValueRef return_value,
                                           Type* return_type, Type* function_return_type);

#endif
