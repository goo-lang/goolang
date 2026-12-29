// The value of a nullable type ?T: nil, a value with its flag, and the store of one.
#ifndef NULLABLE_H
#define NULLABLE_H

#include "codegen.h"

ValueInfo* codegen_generate_null_literal(CodeGenerator* codegen, const TypeChecker* checker, Type* expected_type);
LLVMValueRef codegen_create_nullable_null(CodeGenerator* codegen, LLVMTypeRef nullable_type, Type* base_type);
// `value` of type `value_type` as a value of the type `nullable`. It is made to
// fit the base type first: widened, or converted to another interface.
LLVMValueRef codegen_create_nullable_with_value(CodeGenerator* codegen, const Type* nullable,
                                               LLVMValueRef value, Type* value_type);
int codegen_generate_nullable_assignment(CodeGenerator* codegen, TypeChecker* checker,
                                        LLVMValueRef nullable_target, LLVMValueRef source_value,
                                        const Type* target_type, Type* source_type, Position pos);

#endif
