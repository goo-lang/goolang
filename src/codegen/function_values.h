// A function as a value: the thunks that give a named function or a bound method the calling
// convention of the `{ fn_ptr, env_ptr }` pair.
#ifndef FUNCTION_VALUES_H
#define FUNCTION_VALUES_H

#include "codegen.h"

// Get-or-create the value-thunk for named function `name` (Goo type
// `fn_type`, LLVM global `named_fn`): `<name>.__thunk(env, params...) =
// named_fn(params...)`. See its definition (function_values.c) for the
// env-FIRST ABI contract and the #30/interface_codegen.c precedents mirrored.
LLVMValueRef codegen_get_func_thunk(CodeGenerator* codegen, TypeChecker* checker,
                                    Type* fn_type, LLVMValueRef named_fn,
                                    const char* name);
// P3.6 (method values): get-or-create the BOUND thunk for method `mangled_name`
// (`<mangled_name>.__bound_thunk(env, args...) = <mangled_name>(<recv from
// env>, args...)`) — `stripped_type` is the method value's own (receiver-
// less) func type, `method_type` is the method's full signature (receiver
// spliced as params[0]). See its definition (function_values.c) for the
// env-cell contract the bind site (composite_codegen.c) must uphold.
LLVMValueRef codegen_get_method_bound_thunk(CodeGenerator* codegen, Type* stripped_type,
                                            Type* method_type, LLVMValueRef named_method_fn,
                                            const char* mangled_name);

#endif
