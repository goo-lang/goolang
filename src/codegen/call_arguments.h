// What a call does with an argument: T(x) converts it, a print boxes it, and each other call makes
// it fit the parameter.
#ifndef CALL_ARGUMENTS_H
#define CALL_ARGUMENTS_H

#include "codegen.h"
#include "types.h"
#include <stdbool.h>

// Does the program declare `name` itself? Then `name(...)` is not the call of a builtin, and
// `len`, `string` or `int64` can be a function of the program.
int call_codegen_name_is_user_shadowed(TypeChecker* checker, const char* name);

// Is `name` the name of a builtin numeric type? A `string(x)` is a conversion too, but not a
// numeric one.
int codegen_is_numeric_type_name(const char* name);

// True for `T(x)` with the name of a type, and false for `pkg.T(x)` and for a T that is a
// function type.
bool codegen_call_is_conversion(TypeChecker* checker, const CallExprNode* call);

// True for a call that formats its arguments, which Go puts in interfaces: print,
// println, a function of fmt, and a method of testing.T. It reads only the name, so a function of
// the program with the name `print` counts too.
bool codegen_call_boxes_args(const CallExprNode* call);

// The value of T(x) for two numeric types. `to_l` is the LLVM type of `to`. The sign of `from`
// selects how an integer gets wider: int(byte(200)) is 200 and not -56.
LLVMValueRef codegen_numeric_convert(CodeGenerator* codegen, LLVMValueRef v,
                                     const Type* from, const Type* to, LLVMTypeRef to_l);

// Makes `arg_val` a value that a slot of type `param_type` can hold: wraps a T
// for a ?T, and boxes or converts a value for an interface. Other types stay as
// they are. Gives 0 after an error.
int codegen_coerce_arg_to_param(CodeGenerator* codegen, TypeChecker* checker,
                                Type* param_type, ValueInfo* arg_val, Position pos);

#endif
