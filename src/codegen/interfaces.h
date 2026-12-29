// Interface values: boxing, dispatch, assertions, conversion, and the %v format of a value.
#ifndef INTERFACES_H
#define INTERFACES_H

#include "codegen.h"

// `pos`: the boxing expression's own source position (e.g. a var-decl
// initializer, call argument, or struct/slice/map literal element) —
// threaded through codegen_interface_vtable to the per-type descriptor/
// formatter synthesis so a user-facing diagnostic from the boxed %v leg
// (codegen_get_or_emit_type_fmt) carries a real file:line instead of a
// hardcoded zero position (Arc 15 item l).
LLVMValueRef codegen_interface_box(CodeGenerator* codegen, TypeChecker* checker,
                                   Type* iface, Type* concrete, LLVMValueRef value,
                                   Position pos);
// fmt's Stringer rule: the result of `val.String()` when static type `ty` has
// `String() string` in its method set, else NULL (no error is reported).
LLVMValueRef codegen_stringer_string(CodeGenerator* codegen, TypeChecker* checker,
                                     LLVMValueRef val, Type* ty, Position pos);
// ADR 0001 (T3 review, Important finding #1): this function OWNS the
// nil-vtable check — it extracts `iface_val`'s vtable (field 0) and
// nil-checks it internally, via `expr`, before ever loading through it.
// Callers must NOT nil-check the vtable themselves first; do not add a
// second dispatch call site without confirming this still holds. A null
// vtable otherwise causes a null-function-pointer call (SIGSEGV, the exact
// pre-Task-3 bug this ADR exists to close).
ValueInfo* codegen_interface_dispatch(CodeGenerator* codegen, TypeChecker* checker,
                                      LLVMValueRef iface_val, Type* iface_type,
                                      const char* method_name,
                                      LLVMValueRef* args, size_t argc,
                                      ASTNode* expr);
// Get-or-emit the implementation of a SEEDED SHIM METHOD (os.File.Write) —
// a method the checker exports for a bespoke shim type that has no Goo source,
// so no compiled function exists for it anywhere in the module.
//
// Named with the ORDINARY mangled package symbol, so the direct method-call
// path and build_thunk both resolve it with no special case: whichever asks
// first emits it. One owner for the seeded-method-to-runtime-symbol mapping,
// per docs/superpowers/specs/2026-07-28-seeded-shim-vtable-spike.md.
//
// Returns NULL when the triple is not a seeded shim method — the signal to
// fall through to the caller's own "no such implementation" handling.
LLVMValueRef codegen_get_or_emit_shim_method_adapter(CodeGenerator* codegen,
                                                     const char* pkg_name,
                                                     const char* type_name,
                                                     const char* method_name,
                                                     Type* method_type);
// Task 2 (type assertions): shared vtable-pointer-compare + unbox lowering
// for `x.(T)` (comma-ok and single-return) and Task 3's type switch. See
// interface_codegen.c's doc comments on each for the exact contract.
// `pos`: the assertion/type-switch-case expression's own source position
// (review finding on Arc 15 item l — d30a22e threaded a real Position into
// the codegen_interface_box leg only; this function ALSO cascades into
// codegen_interface_vtable -> codegen_get_or_emit_type_desc ->
// codegen_get_or_emit_type_fmt, which unconditionally synthesizes `target`'s
// %v formatter as a side effect of the vtable lookup, so a program that
// first reaches `target`'s formatter via `x.(target)` / `case target:`
// rather than a direct box needs a real position here too, not a hardcoded
// zero).
LLVMValueRef codegen_interface_assert_match(CodeGenerator* codegen, TypeChecker* checker,
                                            LLVMValueRef iface_val, Type* iface_type,
                                            Type* target, LLVMValueRef* data_out,
                                            Position pos);
LLVMValueRef codegen_interface_assert_unbox(CodeGenerator* codegen, Type* target,
                                            LLVMValueRef data);
// Whether a value of type `from` must go through codegen_interface_box before
// it is stored as a `to`: true for an interface `to` and any other type.
bool codegen_needs_interface_box(const CodeGenerator* codegen, Type* to, Type* from);
// `value` as it goes into a slot of type `to`: converted when `from` and `to` are
// different interfaces, else unchanged. For a slot inside a ?T or a !T.
LLVMValueRef codegen_interface_payload(CodeGenerator* codegen, Type* to, Type* from,
                                       LLVMValueRef value);
// `x.(I)` and `case I:` for an interface I. Gives the i1 match bit, and in
// *built_out the I value, which is nil on a miss.
LLVMValueRef codegen_interface_target_match(CodeGenerator* codegen, LLVMValueRef iface_val,
                                            Type* target_iface, LLVMValueRef* built_out);
// Call this one time, after the last function body and before the optimiser.
int codegen_fill_interface_rows(CodeGenerator* codegen, TypeChecker* checker);
void codegen_interface_rows_free(struct InterfaceRows* rows);

#if LLVM_AVAILABLE
// The parts of the %v format (value_format.c) that the print calls in call_codegen.c
// use too.

// The formatters walk the types at compile time, and a type can contain itself.
#define FMT_MAX_DEPTH 6

// Whether fmt can call a method on the struct field `name`.
int fmt_field_exported(const char* name);

// The precision argument of goo_format_float for a value of the float kind `kind`.
LLVMValueRef fmt_float_bits(CodeGenerator* codegen, TypeKind kind);

// Given a loaded `error` value {i1 has_value, i8* handle}, produce the goo_string
// to display: "<nil>" when nil, else goo_error_message(handle). Shared by
// fmt.Println's error case and the %v verb. NULL after a diagnostic.
LLVMValueRef codegen_error_display_string(CodeGenerator* codegen, LLVMValueRef err_loaded, Position pos);

// The goo_string of the C string `s`, as a constant.
LLVMValueRef fmt_sprintf_lit(CodeGenerator* codegen, LLVMTypeRef string_llvm, const char* s);

// fmt.Sprintf %v value formatter: the string-building counterpart to
// codegen_emit_fmt_value in call_codegen.c. Same recursive dispatch/shape (struct,
// pointer-to-struct, depth cap) but CONCATENATES into a goo_string
// accumulator (via goo_string_concat) instead of calling goo_print. See its
// definition (value_format.c) for the full contract.
LLVMValueRef codegen_build_fmt_value_string(CodeGenerator* codegen, TypeChecker* checker,
                                                    LLVMValueRef acc, LLVMValueRef val,
                                                    Type* ty, int depth, Position pos,
                                                    int stringer_ok);
#endif // LLVM_AVAILABLE

#endif
