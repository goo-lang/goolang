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

// Interface-typed map keys, Task 1 (vtable ABI shift): get (or synthesize,
// on first request) the per-concrete-type VALUE-equality comparator emitted
// at interface vtable slot 0 (codegen_interface_vtable, interface_codegen.c)
// — an LLVM function `i32 @goo.typeeq.<id>(i64 a, i64 b)` (or the shared
// `i32 @goo.uncmpeq(i64,i64)` panic stub for uncomparable dynamic types).
// `a`/`b` are the two interface `data` words for the SAME concrete type (the
// runtime only calls a vtable-slot-0 eq after a vtable-pointer match, so both
// data words are guaranteed to be that one concrete's boxed representation):
//   - TYPE_POINTER (aliased boxing: data IS the pointer) -> icmp eq the two
//     i64 words directly.
//   - integer/bool/char -> inttoptr each word to T*, load, icmp eq.
//   - float32/float64 -> same shape, fcmp oeq.
//   - string -> inttoptr each word to the `{i8*,i64}` aggregate, load,
//     extractvalue the char* (field 0), strcmp == 0.
//   - struct -> delegates directly to codegen_get_or_emit_struct_key_eq
//     (#129) — its ptr-to-heap-copy signature already matches; NOT cached
//     here (structeq_cache_keys/vals already memoizes it).
//   - slice/map/func (uncomparable) -> the single shared `goo.uncmpeq`
//     stub: calls `goo_panic("comparing uncomparable map key type")` and is
//     `unreachable` (Go-faithful — Go panics comparing an uncomparable
//     dynamic value). Any other concrete kind not yet reachable as an
//     interface concrete (TYPE_ARRAY, TYPE_ENUM, TYPE_CHANNEL, ...) falls
//     back to the same stub rather than miscompiling.
// Cached by concrete Type* IDENTITY, mirroring codegen_get_or_emit_struct_
// key_eq's cache. Saves/restores the caller's builder insert position.
// Returns NULL on failure (concrete's LLVM type can't be resolved, or
// `goo_panic` isn't declared in the module yet).
LLVMValueRef codegen_get_or_emit_type_eq(CodeGenerator* codegen, TypeChecker* checker,
                                         Type* concrete);

#endif
