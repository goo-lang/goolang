#include "src/codegen/call_arguments.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/nullable.h"
#include <string.h>

// Builtin numeric type-conversion name (F2): mirrors
// builtin_conversion_target() in the type checker — the names that produce an
// actual value conversion. This set is intentionally numeric-only: the checker
// recognizes `string`/`bool` as conversion names too (full set in
// name_is_builtin_conv_name) but REJECTS them as unsupported in v1, so a
// `string(x)`/`bool(x)` program fails type-check and never reaches codegen.
// Codegen therefore only ever needs the names it can actually lower.
// Change-together: function_codegen.c's global_init_is_conversion_call has its
// own copy of this set — update both when the kind list changes.
int codegen_is_numeric_type_name(const char* name) {
    if (!name) return 0;
    static const char* kinds[] = {
        "int", "int8", "int16", "int32", "int64",
        "uint", "uint8", "uint16", "uint32", "uint64",
        "byte", "rune", "float32", "float64",
    };
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (strcmp(name, kinds[i]) == 0) return 1;
    }
    return 0;
}

// fix/builtin-shadow-seeding (task 8 contingency): mirror of
// tc_context.c's name_is_user_shadowed, scoped to what codegen
// actually needs. type_checker_lookup_variable is a bare
// scope_lookup_variable wrapper — it does NOT exclude is_builtin entries.
// len/cap/append/copy/close/delete/clear/min/max are seeded ONCE into the
// persisted global scope as is_builtin Variables (type_checker_add_
// builtin_functions) and stay there for every name this arc does NOT make
// user-declarable at that identifier — so a bare type_checker_lookup_variable
// hit is not proof of shadowing, only of "a Variable with this name exists in
// scope," which is true for the builtin's OWN registration too. Without this
// exclusion an ordinary (unshadowed) `append(...)` call's guard would read
// "shadowed" from finding append's own builtin entry, skip the builtin arm,
// and fail codegen with "Undefined identifier 'append'" — this is the
// literal failure this contingency was written to catch.
//
// No comptime-registry fallback is needed here (unlike name_is_user_shadowed
// at check time): codegen runs only after type-checking's two-pass
// declaration walk has FULLY completed for the whole program, so every
// top-level function's Variable — builtin-evicted-and-replaced or not — is
// already resolvable via the persisted scope alone, regardless of source
// order (the "string" conversion arm in call_codegen.c has the same assumption).
//
// Change-together: used by every codegen call-dispatch arm that must agree
// with the checker's shadowing decision (the eight builtins gated in task 8,
// PLUS the pre-existing string/numeric-conversion arms) so the two
// families of guards can't drift apart.
int call_codegen_name_is_user_shadowed(TypeChecker* checker, const char* name) {
    Variable* v = type_checker_lookup_variable(checker, name);
    return v && !v->is_builtin;
}

bool codegen_call_is_conversion(TypeChecker* checker, const CallExprNode* call) {
    if (!call->function || (call->function->type != AST_IDENTIFIER)) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    if (call_codegen_name_is_user_shadowed(checker, name)) {
        return false;
    }
    const Variable* named = type_checker_lookup_variable(checker, name);
    const bool is_type = named && named->type && (named->type->kind != TYPE_FUNCTION);
    return is_type || codegen_is_numeric_type_name(name) || (strcmp(name, "string") == 0);
}

bool codegen_call_boxes_args(const CallExprNode* call) {
    if (call->function->type == AST_IDENTIFIER) {
        const char* name = ((const IdentifierNode*)call->function)->name;
        return (strcmp(name, "print") == 0) || (strcmp(name, "println") == 0);
    }
    if (call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const SelectorExprNode* callee = (const SelectorExprNode*)call->function;
    if (callee->package_path) {
        return strcmp(callee->package_path, "fmt") == 0;
    }
    const ASTNode* base = callee->expr;
    const Package* owner = type_receiver_owner_package(base->node_type);
    return owner && owner->import_path && (strcmp(owner->import_path, "testing") == 0);
}

// Emit a numeric value conversion `T(x)` (F2). Picks the LLVM cast from the
// source/target LLVM kinds and the SOURCE signedness (so int(byte(200)) is
// 200, not -56): widen with SExt for signed sources, ZExt for unsigned;
// narrow with Trunc; int<->float via {S,U}IToFP / FPTo{S,U}I; float<->float
// via FPExt/FPTrunc. `from`/`to` are the Goo types; `to_l` the target LLVM type.
LLVMValueRef codegen_numeric_convert(CodeGenerator* codegen, LLVMValueRef v,
                                            Type* from, Type* to, LLVMTypeRef to_l) {
    LLVMTypeRef from_l = LLVMTypeOf(v);
    if (from_l == to_l) return v;
    LLVMTypeKind fk = LLVMGetTypeKind(from_l), tk = LLVMGetTypeKind(to_l);
    int from_signed = type_is_signed(from);
    int to_signed = type_is_signed(to);

    if (fk == LLVMIntegerTypeKind && tk == LLVMIntegerTypeKind) {
        unsigned fb = LLVMGetIntTypeWidth(from_l), tb = LLVMGetIntTypeWidth(to_l);
        if (fb < tb) {
            return from_signed
                ? LLVMBuildSExt(codegen->builder, v, to_l, "conv_sext")
                : LLVMBuildZExt(codegen->builder, v, to_l, "conv_zext");
        }
        if (fb > tb) return LLVMBuildTrunc(codegen->builder, v, to_l, "conv_trunc");
        return v;  // same width: signedness is not represented in LLVM ints
    }
    if (fk == LLVMIntegerTypeKind && (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
        return from_signed
            ? LLVMBuildSIToFP(codegen->builder, v, to_l, "conv_sitofp")
            : LLVMBuildUIToFP(codegen->builder, v, to_l, "conv_uitofp");
    }
    if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) && tk == LLVMIntegerTypeKind) {
        return to_signed
            ? LLVMBuildFPToSI(codegen->builder, v, to_l, "conv_fptosi")
            : LLVMBuildFPToUI(codegen->builder, v, to_l, "conv_fptoui");
    }
    if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) &&
        (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
        if (fk == LLVMFloatTypeKind && tk == LLVMDoubleTypeKind)
            return LLVMBuildFPExt(codegen->builder, v, to_l, "conv_fpext");
        if (fk == LLVMDoubleTypeKind && tk == LLVMFloatTypeKind)
            return LLVMBuildFPTrunc(codegen->builder, v, to_l, "conv_fptrunc");
        return v;
    }
    return v;
}

// Coerce an ALREADY-EVALUATED argument to its declared parameter type:
// nullable auto-wrap (`?T`) followed by interface boxing. Both arms need the
// parameter's GOO `Type*`, not just its LLVM lowering — `{i1, T}` and
// `{ptr, ptr}` cannot be reconstructed from the lowered parameter type alone
// — and both load an lvalue argument internally before wrapping. The general
// lvalue-load fallthrough at each call site covers the case where NEITHER arm
// fires (see its comment in the plain-call loop for why that is not a
// duplicate of the loads here).
//
// Shared by the plain-call and method-call argument loops. The method loop
// originally mirrored only that general-load arm (ef51fda), so a method with
// an interface- or nullable-typed parameter failed LLVM module verification
// for EVERY argument shape — the raw concrete value was handed to a
// signature declaring `{ptr, ptr}` or `{i1, T}`. Extracted rather than
// copied a third time: three near-identical arms across two loops is what
// let them drift apart in the first place.
//
// Mutates arg_val->llvm_value / ->goo_type in place. Returns 1 on success, 0
// on failure (codegen_interface_box has already emitted the diagnostic); the
// caller owns arg_val either way.
int codegen_coerce_arg_to_param(CodeGenerator* codegen, TypeChecker* checker,
                                Type* param_type, ValueInfo* arg_val, Position pos) {
    if (!param_type || !arg_val) return 1;

    // Auto-wrap a bare value into the param's nullable type. If the
    // argument is already nullable (e.g. passing a `?int` variable),
    // no wrapping is needed.
    if (param_type->kind == TYPE_NULLABLE &&
        arg_val->goo_type && arg_val->goo_type->kind != TYPE_NULLABLE) {
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "argld");
                arg_val->is_lvalue = 0;
            }
        }
        arg_val->llvm_value = codegen_create_nullable_with_value(
            codegen, param_type, arg_val->llvm_value, arg_val->goo_type);
        if (!arg_val->llvm_value) {
            return 0;
        }
        arg_val->goo_type = param_type;
    }

    // Box a concrete argument into an interface parameter (P4-5).
    if (codegen_needs_interface_box(codegen, param_type, arg_val->goo_type)) {
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "ifargld");
                arg_val->is_lvalue = 0;
            }
        }
        LLVMValueRef boxed = codegen_interface_box(codegen, checker, param_type,
                                                   arg_val->goo_type, arg_val->llvm_value, pos);
        if (!boxed) return 0;
        arg_val->llvm_value = boxed;
        arg_val->goo_type = param_type;
    }

    return 1;
}
