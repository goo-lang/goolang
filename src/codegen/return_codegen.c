// Lowers the return statement.
#include "codegen.h"
#include "types.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/nullable.h"
#include "src/codegen/scope_exit.h"
#include "src/codegen/values.h"
#include <string.h>
#include "src/codegen/statement_codegen_internal.h"

#if LLVM_AVAILABLE

// The type of result `i` of a function, or NULL.
static Type* result_type(const Type* results, size_t i) {
    return (results && (results->kind == TYPE_STRUCT) &&
            (i < results->data.struct_type.field_count))
               ? results->data.struct_type.fields[i].type
               : NULL;
}

// Runs the calls of each value in `values` before the statement uses them.
// Value `i` gets the type of result `i`. The values stay held until the enclosing
// statement drops them (codegen_drop_held). False on failure.
static bool hold_returned_values(CodeGenerator* codegen, TypeChecker* checker, ASTNode* values,
                                 const Type* results) {
    size_t i = 0;
    for (ASTNode* value = values; value; value = value->next) {
        if (!codegen_hold_for(codegen, checker, value, result_type(results, i))) {
            return false;
        }
        i++;
    }
    return true;
}
#endif

static bool is_result_tuple(const Type* type) {
    return type && (type->kind == TYPE_STRUCT) && !type->name && !type->data.struct_type.name;
}

// `return f()` for a function f with more than one result: each result goes
// into the result type of this function, which can be another interface.
static LLVMValueRef forwarded_results(CodeGenerator* codegen, TypeChecker* checker, Type* to,
                                      const Type* from, LLVMValueRef value, Position pos) {
    if (!is_result_tuple(to) || !is_result_tuple(from) ||
        (to->data.struct_type.field_count != from->data.struct_type.field_count)) {
        return value;
    }
    LLVMValueRef results = LLVMGetUndef(codegen_type_to_llvm(codegen, to));
    for (size_t i = 0; i < to->data.struct_type.field_count; i++) {
        ValueInfo result = {
            .llvm_value = LLVMBuildExtractValue(codegen->builder, value, (unsigned)i, "fwd"),
            .goo_type = from->data.struct_type.fields[i].type,
        };
        if (!codegen_coerce_arg_to_param(codegen, checker, to->data.struct_type.fields[i].type,
                                         &result, pos)) {
            return NULL;
        }
        results = LLVMBuildInsertValue(codegen->builder, results, result.llvm_value, (unsigned)i,
                                       "fwd.to");
    }
    return results;
}
#if LLVM_AVAILABLE

// The declared result type of the function that codegen is in, or NULL.
static Type* current_return_type(const CodeGenerator* codegen) {
    return codegen->current_function_info ? codegen->current_function_info->goo_type : NULL;
}

// A bare `nil` for a `?T` slot, or (P2.2 option A) for a slot whose type is a bare
// pointer, slice, map, channel or function. Without the slot type it is lowered as a
// void* null, which does not match the slot, and module verification fails.
static bool is_typed_nil(const Type* type, const ASTNode* value) {
    return type && (type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(type)) &&
           value->type == AST_LITERAL && ((const LiteralNode*)value)->literal_type == TOKEN_NIL;
}

// One slot of the result tuple.
typedef struct {
    Type* type;             // the declared type of the slot
    LLVMTypeRef tuple_type; // the LLVM type of the whole tuple
    unsigned index;
} TupleSlot;

// Make `raw` fit a nullable or interface slot.
static bool adapt_to_slot(CodeGenerator* codegen, TypeChecker* checker, Type* slot_type,
                          const ValueInfo* vv, Position pos, LLVMValueRef* raw) {
    // Auto-wrap a bare `T` into a `?T` slot (e.g. `return 1, x` where
    // the field is nullable and x is a bare value).
    if (slot_type && slot_type->kind == TYPE_NULLABLE && vv->goo_type &&
        vv->goo_type->kind != TYPE_NULLABLE) {
        *raw = codegen_create_nullable_with_value(codegen, slot_type, *raw, vv->goo_type);
        if (!*raw) {
            return false;
        }
    }
    // Box a concrete return value into an interface-typed return
    // field. Without this the raw concrete bits land in an
    // interface-shaped slot (empty/garbage output, or a verifier
    // failure for the variable form). Mirrors the nullable
    // auto-wrap above and the map/assignment interface-box arms.
    if (codegen_needs_interface_box(codegen, slot_type, vv->goo_type)) {
        LLVMValueRef boxed =
            codegen_interface_box(codegen, checker, slot_type, vv->goo_type, *raw, pos);
        if (!boxed) {
            codegen_error(codegen, pos, "failed to box concrete return value into interface");
            return false;
        }
        *raw = boxed;
    }
    return true;
}

// The value of a slot whose expression is not a typed nil.
static bool tuple_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* v,
                        const TupleSlot* slot, LLVMValueRef* out) {
    ValueInfo* vv = codegen_generate_expression(codegen, checker, v);
    if (!vv) {
        return false;
    }
    LLVMValueRef raw = vv->llvm_value;
    if (vv->is_lvalue && vv->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, vv->goo_type);
        if (lt) {
            raw = LLVMBuildLoad2(codegen->builder, lt, raw, "ret_load");
        }
    }
    if (!adapt_to_slot(codegen, checker, slot->type, vv, v->pos, &raw)) {
        value_info_free(vv);
        return false;
    }
    // Width-coerce a plain number to the result slot. An untyped
    // integer constant is generated as i64 and a float constant as
    // double, so `return 'A', 0` from a `(rune, int)` function
    // produced `ret { i32, i64 } { i64 65, i64 0 }` — element 0
    // declared i32, constant i64. That is not valid LLVM IR:
    // `opt -passes=verify` rejects it, and at -O2 the backend
    // aborted with "Cannot emit physreg copy instruction" on some
    // shapes. goostd/utf8 returns `RuneError, 0` from a
    // `(rune, int)` function, so EVERY program importing strings
    // carried it. int8/int16/int32/rune/float32 were all affected;
    // bool already worked, which is why nothing caught it.
    //
    // codegen_coerce_to_type is the single owner of this rule (its
    // own doc comment lists the four sites that previously
    // re-broke it) — this was a fifth site that never adopted it.
    // It returns the value unchanged for matching types, pointers
    // and aggregates, so the nullable and interface arms of
    // adapt_to_slot are unaffected. Runs AFTER them on purpose: both
    // already produce a value whose type matches the slot.
    LLVMTypeRef slot_ty = LLVMStructGetTypeAtIndex(slot->tuple_type, slot->index);
    if (slot_ty) {
        int src_signed = vv->goo_type ? type_is_signed(vv->goo_type) : 1;
        raw = codegen_coerce_to_type(codegen, raw, src_signed, slot_ty);
    }
    *out = raw;
    value_info_free(vv);
    return true;
}

// Evaluate one result and put it into its slot of the tuple `*agg`.
static bool return_tuple_field(CodeGenerator* codegen, TypeChecker* checker, ASTNode* v,
                               const TupleSlot* slot, LLVMValueRef* agg) {
    // The tuple slot's declared type. A nullable slot (e.g. `error`
    // is ?*int8, so `(int, error)` has a nullable 2nd field) needs a
    // context-typed value: a bare `nil`/value lowered without it is
    // an i8* null / scalar that mismatches the {i1,T} slot and emits
    // malformed IR (crashes the LLVM backend). Mirrors the single-
    // return nil intercept and composite-literal nullable auto-wrap.
    if (is_typed_nil(slot->type, v)) {
        ValueInfo* nil_vi = codegen_generate_null_literal(codegen, checker, slot->type);
        if (!nil_vi) {
            return false;
        }
        *agg = LLVMBuildInsertValue(codegen->builder, *agg, nil_vi->llvm_value, slot->index,
                                    "ret_field");
        value_info_free(nil_vi);
        return true;
    }

    LLVMValueRef raw = NULL;
    if (!tuple_value(codegen, checker, v, slot, &raw)) {
        return false;
    }
    *agg = LLVMBuildInsertValue(codegen->builder, *agg, raw, slot->index, "ret_field");
    return true;
}

// Multi-value return: `return a, b` parses as values=[a]->next=b.
// Build an anonymous struct via LLVMBuildInsertValue, then ret that
// struct. The function's declared return type is already a TYPE_STRUCT
// (anonymous, from the parser's multi_return_type_list rule).
static int return_several(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt) {
    const ReturnStmtNode* return_stmt = (const ReturnStmtNode*)stmt;
    Type* function_return_type = current_return_type(codegen);
    if (!hold_returned_values(codegen, checker, return_stmt->values, function_return_type)) {
        return 0;
    }
    if (!function_return_type || function_return_type->kind != TYPE_STRUCT) {
        codegen_error(codegen, stmt->pos,
                      "Multi-value return but function return type is not a tuple");
        return 0;
    }
    LLVMTypeRef ret_llvm = codegen_type_to_llvm(codegen, function_return_type);
    LLVMValueRef agg = LLVMGetUndef(ret_llvm);
    unsigned i = 0;
    for (ASTNode* v = return_stmt->values; v; v = v->next, i++) {
        TupleSlot slot = {result_type(function_return_type, i), ret_llvm, i};
        if (!return_tuple_field(codegen, checker, v, &slot, &agg)) {
            return 0;
        }
    }
    codegen_emit_return(codegen, agg);
    return 1;
}

// The one returned value in the form of the declared return type: error union,
// nullable, forwarded results or interface. NULL if it cannot be made.
static LLVMValueRef adapt_returned_value(CodeGenerator* codegen, TypeChecker* checker,
                                         Type* function_return_type,
                                         const ValueInfo* return_value, Position pos) {
    LLVMValueRef final_return_value = return_value->llvm_value;
    if (function_return_type) {
        final_return_value = codegen_generate_error_return(
            codegen, return_value->llvm_value, return_value->goo_type, function_return_type);
    }

    // Nullable auto-wrap: `return Point{...}` inside a `?Point` function.
    // When the function's declared return type is ?T (TYPE_NULLABLE) and the
    // actual return value has the inner type T (not already nullable), wrap it
    // in an {has_value=1, value} aggregate — same InsertValue pattern used in
    // var_decl for `var hit ?int = 42`. This is the core ABI fix for M4 Task 3:
    // the {i1, BigStruct} wrapper struct is what LLVM's backend sees as the
    // "large" return type (>16 bytes on x86-64), so fixing the wrapper here
    // makes the by-pointer return convention apply to the correct aggregate.
    if (function_return_type && function_return_type->kind == TYPE_NULLABLE &&
        return_value->goo_type && return_value->goo_type->kind != TYPE_NULLABLE) {
        // Delegate to the shared nullable-wrap helper (the same one
        // the multi-value return, call-arg, and struct/array-literal
        // wrap sites use) instead of reimplementing the InsertValue
        // pair inline. The helper's coercion covers both narrow->wide
        // int widening (what the old inline SExt guard here handled)
        // and cross-kind int->float coercion (which the old guard
        // did not) — fixes `return n` (typed int) into a ?float64
        // return slot, which crashed the LLVM verifier the same way
        // the var-decl path did before it was routed through this
        // helper. A `return` always executes inside a function body,
        // so the builder is guaranteed positioned here.
        final_return_value = codegen_create_nullable_with_value(
            codegen, function_return_type, final_return_value, return_value->goo_type);
    }

    final_return_value = forwarded_results(codegen, checker, function_return_type,
                                           return_value->goo_type, final_return_value, pos);
    if (!final_return_value) {
        return NULL;
    }

    // Interface return-boxing (P4-5): `return Sq{...}` from a function whose
    // declared return type is an interface — box the concrete value into the
    // {vtable, data} interface value before returning it.
    if (codegen_needs_interface_box(codegen, function_return_type, return_value->goo_type)) {
        return codegen_interface_box(codegen, checker, function_return_type,
                                     return_value->goo_type, final_return_value, pos);
    }
    return final_return_value;
}

// Integer width coercion: match the return value to the function's
// declared LLVM return type. Widening (`return 0` as i32 from an i64
// function) always applies. Narrowing (`return 1` from an int8
// function) is only reachable for an untyped integer CONSTANT that
// the checker has already confirmed is representable at the target
// width (Go representability rule) — a non-constant narrowing return,
// or a constant that doesn't fit, is rejected before codegen (see the
// int_const_coerce gate and its const_range_int_fits range check in
// type_check_return_stmt) — so here we rebuild the constant at the
// target width rather than emit a Trunc on a runtime value. Mirrors
// var_decl's narrowing/widening const path.
static LLVMValueRef fit_return_width(CodeGenerator* codegen, LLVMValueRef value,
                                     const Type* from) {
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMTypeRef fn_ret = LLVMGetReturnType(LLVMGlobalGetValueType(cur_fn));
    LLVMTypeRef val_ty = LLVMTypeOf(value);
    if (LLVMGetTypeKind(val_ty) != LLVMIntegerTypeKind ||
        LLVMGetTypeKind(fn_ret) != LLVMIntegerTypeKind) {
        return value;
    }
    unsigned from_bits = LLVMGetIntTypeWidth(val_ty);
    unsigned to_bits = LLVMGetIntTypeWidth(fn_ret);
    int is_signed = from ? type_is_signed(from) : 1;
    if (from_bits < to_bits) {
        // Arc 10 (o): extend by the VALUE's own signedness — an
        // unconditional SExt turned a uint8 const 200 returned
        // from an int16 function into -56. Mirrors the
        // narrowing arm's convention below (default signed when
        // no goo_type is attached).
        return is_signed ? LLVMBuildSExt(codegen->builder, value, fn_ret, "ret_sext")
                          : LLVMBuildZExt(codegen->builder, value, fn_ret, "ret_zext");
    }
    if (from_bits > to_bits && LLVMIsConstant(value)) {
        unsigned long long raw = is_signed ? (unsigned long long)LLVMConstIntGetSExtValue(value)
                                           : LLVMConstIntGetZExtValue(value);
        return LLVMConstInt(fn_ret, raw, is_signed);
    }
    if (from_bits > to_bits) {
        // Arc 10 (o): a checker-admitted narrowing return that
        // did NOT materialize as an LLVM constant — a const
        // identifier codegen resolves through its slot load.
        // The checker's shared-core gate only admits values
        // representable at the target width, so the Trunc is
        // exact; every other narrowing shape is still rejected
        // before codegen.
        return LLVMBuildTrunc(codegen->builder, value, fn_ret, "ret_trunc");
    }
    return value;
}

// `return x` with one value.
static int return_one(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value) {
    // Get function return type early — needed for the nil-return
    // intercept below (before the expression is evaluated).
    Type* function_return_type = current_return_type(codegen);

    // Nil-return intercept: generate the correct {has_value=0, zero_value}
    // struct (or bare zero value) and return it directly — same pattern as
    // var_decl's `var b ?T = nil` fix.
    if (is_typed_nil(function_return_type, value)) {
        ValueInfo* nil_vi =
            codegen_generate_null_literal(codegen, checker, function_return_type);
        if (!nil_vi) {
            return 0;
        }
        codegen_emit_return(codegen, nil_vi->llvm_value);
        value_info_free(nil_vi);
        return 1;
    }

    ValueInfo* return_value = codegen_generate_expression(codegen, checker, value);
    if (!return_value) {
        return 0;
    }
    // Without the load, `return p.x` emits `ret ptr`.
    codegen_load_lvalue_in_place(codegen, return_value, "retval");
    LLVMValueRef final_return_value = adapt_returned_value(
        codegen, checker, function_return_type, return_value, value->pos);
    if (!final_return_value) {
        value_info_free(return_value);
        return 0;
    }
    codegen_emit_return(codegen,
                        fit_return_width(codegen, final_return_value, return_value->goo_type));
    value_info_free(return_value);
    return 1;
}

// Named return parameters (P3-5): `func f() (x int, y int) { ...; return }`
// returns what the named results hold. As in Go, a local that hides a
// result makes a bare return an error, because it looks like the result.
static int return_named_results(CodeGenerator* codegen, const FunctionInfo* fi, Position pos) {
    for (size_t i = 0; i < fi->named_result_count; i++) {
        const NamedResult* result = &fi->named_results[i];
        const ValueInfo* visible = codegen_lookup_value(codegen, result->name);
        if (strcmp(result->name, "_") != 0 &&
            (!visible || visible->llvm_value != result->slot)) {
            codegen_error(codegen, pos, "named result '%s' not in scope for bare return",
                          result->name);
            return 0;
        }
    }
    codegen_emit_return(codegen, NULL);
    return 1;
}

// `return` with no value.
static int return_bare(CodeGenerator* codegen, Position pos) {
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMTypeRef fn_ret = LLVMGetReturnType(LLVMGlobalGetValueType(cur_fn));

    const FunctionInfo* fi = codegen->current_function_info;
    if (fi && fi->named_result_count > 0) {
        return return_named_results(codegen, fi, pos);
    }

    // Otherwise: if the enclosing function has a non-void LLVM signature
    // (e.g. the entry-point main, lowered to `i32 @main`), return a zero of
    // that type so the IR stays well-typed; otherwise a plain void return.
    codegen_emit_deferred_calls(codegen);
    if (LLVMGetTypeKind(fn_ret) != LLVMVoidTypeKind) {
        LLVMBuildRet(codegen->builder, LLVMConstNull(fn_ret));
    } else {
        LLVMBuildRetVoid(codegen->builder);
    }
    return 1;
}
#endif

int codegen_generate_return_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_RETURN_STMT) {
        return 0;
    }

    ReturnStmtNode* return_stmt = (ReturnStmtNode*)stmt;
    if (!return_stmt->values) {
        return return_bare(codegen, stmt->pos);
    }
    if (return_stmt->values->next) {
        return return_several(codegen, checker, stmt);
    }
    return return_one(codegen, checker, return_stmt->values);
#endif
}
