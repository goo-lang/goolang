// What the files of the interfaces module share. It is in the srcs of the Bazel target, so a
// file outside the module cannot include it.
#ifndef INTERFACES_INTERNAL_H
#define INTERFACES_INTERNAL_H

#include "codegen.h"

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
// `pos`: see codegen_get_or_emit_type_desc (interface_codegen.c) — threaded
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
