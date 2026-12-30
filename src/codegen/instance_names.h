// The names of the instances of a generic or comptime function: which function a call names, and
// the symbol of one instance. This module needs no LLVM.
//
// A symbol is `base`, then `__<type>` for each type argument, then `__n<value>` for each comptime
// value: `kernel` + {int64} + {4} -> `kernel__int64__n4`. The declaration of a function fixes the
// number of its type and value arguments, so two instances of one function never share a symbol.
//
// Each symbol is malloc'd, and the caller frees it.
#ifndef INSTANCE_NAMES_H
#define INSTANCE_NAMES_H

#include "ast.h"
#include "types.h"
#include <stddef.h>
#include <stdint.h>

// The identifier `f` of a call `f(...)` or `f[int](...)`, and NULL for each other callee.
//
// `f[int](...)` and `table[i](...)` have the same shape. For the second one the result is `table`,
// so use the result only if the call has type arguments or comptime values.
IdentifierNode* codegen_call_ident_callee(ASTNode* func_node);

// The type arguments only. A type is its type_identity, so two different types never share an
// instance.
char* codegen_mangle_instance(const char* base, Type* const* args, size_t n);

// The comptime values only. `n` is a fixed mark and not the name of the parameter: the symbol does
// not change when a parameter gets another name. NULL if `base` is NULL.
char* codegen_mangle_comptime_instance(const char* base, const int64_t* values, size_t n);

// Both. With no values the result is that of codegen_mangle_instance. NULL if `base` is NULL.
char* codegen_mangle_combined_instance(const char* base, Type* const* targs, size_t nt,
                                       const int64_t* values, size_t nv);

#endif
