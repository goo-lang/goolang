// What the files of the interfaces module share. It is in the srcs of the Bazel target, so a
// file outside the module cannot include it.
#ifndef INTERFACES_INTERNAL_H
#define INTERFACES_INTERNAL_H

#include "codegen.h"

// Interface codegen (P4-5): vtable construction, boxing, dynamic dispatch.
// `pointer_form` (Task 5): 0 builds/reuses the value-form global
// `goo.vtable.<concrete>.<iface>` (thunks against `concrete` directly); 1
// builds/reuses the DISTINCTLY-NAMED pointer-form global
// `goo.vtable.$ptr$<concrete>.<iface>` — same thunk slots (built against the
// same `concrete`, since a pointer box's `data` also points at a `concrete`),
// but a different global so a pointer-boxed `*T` and a value-boxed `T` no
// longer alias the same vtable address. See interface_codegen.c's callers
// (codegen_interface_box's two branches, codegen_interface_assert_match) for
// which form each site must request.
// Per-concrete-type descriptor reached behind interface vtable slot 0 (Go's
// itab->_type shape): a private-constant global `goo.typedesc.<T>` (or
// `goo.typedesc.$ptr$<T>` for pointer_form), layout { ptr eq_fn, ptr
// type_name, ptr fmt_fn, ptr vtables }. eq_fn is field 0 so goo_iface_key_eq's slot-0 hop
// is a single extra deref; type_name is a C string (e.g. "int", "*Point");
// fmt_fn is null until a later task fills it. Name-deduped by concrete type,
// like the vtable globals — see interface_codegen.c.
// `pos`: the boxing call site that first requests this concrete type's
// descriptor (Arc 15 item l). The per-type descriptor/formatter is cached
// (dedup by concrete+pointer_form), so `pos` is only the FIRST box site's
// position — acceptable, since the goal is a real file:line reaching the
// user instead of none, not attribution to every box site.
LLVMValueRef codegen_get_or_emit_type_desc(CodeGenerator* codegen, TypeChecker* checker,
                                           Type* concrete, int pointer_form, Position pos);
// Per-type %v formatter reached via the descriptor's fmt_fn field (field
// index 2). Emits (or reuses) `goo.fmt.<T>` / `goo.fmt.$ptr$<T>` of LLVM
// type `goo_string(ptr)`: loads the concrete value from the `data` param
// and returns its %v string. v1 scalar kinds, and value-boxed structs, slices
// and arrays via codegen_fmt_value_to_string below; pointer_form or any other
// concrete kind (map, func, ...) falls back to a goo_string copy of the type
// name. See interface_codegen.c.
// `pos`: see codegen_get_or_emit_type_desc's `pos` doc above — threaded down
// so the unsupported-kind diagnostic codegen_fmt_value_to_string may emit
// (struct field of an unsupported kind, e.g. map/func) carries a real
// file:line instead of a hardcoded zero position (Arc 15 item l).
LLVMValueRef codegen_get_or_emit_type_fmt(CodeGenerator* codegen, TypeChecker* checker,
                                          Type* concrete, int pointer_form, Position pos);
// Public entry point onto value_format.c's recursive %v value-to-string
// formatter (codegen_build_fmt_value_string — struct/pointer-to-struct/
// slice/array, the same machinery fmt.Sprintf's %v verb uses), for
// interface_codegen.c. Seeds an empty accumulator and formats `val` (of
// goo type `ty`) as a single goo_string. See value_format.c for the full
// contract; `pos` is only used for a codegen_error should `ty` contain an
// unsupported shape.
LLVMValueRef codegen_fmt_value_to_string(CodeGenerator* codegen, TypeChecker* checker,
                                         LLVMValueRef val, Type* ty, Position pos);
// Whether that formatter has a format for each part of `ty`. When it does not,
// the formatter gives an error for the program.
bool codegen_fmt_value_supported(CodeGenerator* codegen, TypeChecker* checker, Type* ty);
// Whether codegen_stringer_string gives a string for a value of type `ty`.
bool codegen_has_stringer(TypeChecker* checker, Type* ty);
// `pos`: see codegen_get_or_emit_type_desc's `pos` doc above — threaded
// through to it (Arc 15 item l).
LLVMValueRef codegen_interface_vtable(CodeGenerator* codegen, TypeChecker* checker,
                                      Type* iface, Type* concrete, int pointer_form,
                                      Position pos);
// The interface value `value` as a value of the interface type `iface`. The
// caller knows that the dynamic type implements `iface`. A nil stays nil.
LLVMValueRef codegen_interface_convert(CodeGenerator* codegen, Type* iface, LLVMValueRef value);
// Whether `iface` asks for a method of a shim type that has no function, for
// example sync.Mutex.Lock, which codegen expands at each direct call.
bool codegen_shim_method_lacks_code(CodeGenerator* codegen, TypeChecker* checker, Type* concrete,
                                    const Type* iface);
// `desc` is the new type descriptor of `type`, which holds no type parameter:
// the bindings of a generic instance are gone when the rows are filled.
void codegen_record_boxed_type(CodeGenerator* codegen, Type* type, int pointer_form,
                               LLVMValueRef desc);

#endif
