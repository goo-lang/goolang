// The `==` of a value as a function of the module: one comparator for each struct type and for
// each type that an interface holds.
#ifndef EQUALITY_H
#define EQUALITY_H

#include "codegen.h"

// Struct-typed map keys (Task 2): get (or emit, on first request) the
// synthesized per-field equality comparator for `struct_type` — an LLVM
// function `i32 @goo.structeq.<id>(i64 a, i64 b)` that casts both i64 slots
// to `struct_type*` and compares every DECLARED field (int/bool/char/pointer
// via icmp eq, float32/float64 via fcmp oeq, string via strcmp on the char*
// field, nested struct fields via a recursive call to THAT type's
// comparator), returning 1 iff every field matches, else 0. Cached by struct
// Type* identity (see CodeGenerator's structeq_cache_keys/vals) so it is
// emitted exactly once per distinct struct type no matter how many map
// creation sites request it. codegen_emit_map_new passes it to the runtime for a
// struct key. Returns NULL on failure (e.g.
// `struct_type` isn't TYPE_STRUCT, or a field's LLVM type can't be resolved).
LLVMValueRef codegen_get_or_emit_struct_key_eq(CodeGenerator* codegen, TypeChecker* checker,
                                               Type* struct_type);

// The `i32 (i64 a, i64 b)` comparator for field 0 of the type descriptor of
// `concrete`, where `a` and `b` are pointers to two values of that type. The type must
// be comparable (type_uncomparable_part). Each call for a type that is no struct makes
// a new function: the descriptor is the cache. NULL when a type has no LLVM mapping.
LLVMValueRef codegen_emit_type_eq(CodeGenerator* codegen, TypeChecker* checker, Type* concrete);

// The i1 for the equality of two interface values `{vtable, data}`, whose static types can
// be different interfaces. It calls goo_iface_equal, which panics when the dynamic type has
// no `==`. NULL if the module does not declare that function.
LLVMValueRef codegen_emit_interface_eq(CodeGenerator* codegen, LLVMValueRef a, LLVMValueRef b);

#endif
