// Lowers the calls that the language defines: conversions, append, make, len and so on.
#include "codegen.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/element_access.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/map_key.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/values.h"
#include "xalloc.h"
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

#if LLVM_AVAILABLE

// string(x) where x is ANY integer kind (Task 2, port unblocker). The
// checker has already validated x (any integer kind, including
// TYPE_CHAR) and stamped TYPE_STRING on expr->node_type — see the
// "string(x)" arm in expression_checker.c, placed ahead of ITS
// generic numeric-conversion gate for the same reason this arm is
// placed ahead of the generic numeric-conversion codegen below.
// Unlike a numeric conversion, the target width isn't the operand's
// final representation: the runtime helper goo_string_from_rune
// does the real work (UTF-8-encodes the value as a Unicode code
// point), so this lowering only widens/narrows the operand to the
// i32 that helper expects (codegen_numeric_convert, reused from the
// numeric-conversion path below) and calls it. Scope: rune/byte->
// string ONLY — []byte(s)/string([]byte) are out of scope and never
// reach here (the checker rejects a non-integer/non-char source).
static ValueInfo* lower_string_conversion(CodeGenerator* codegen, TypeChecker* checker,
                                          CallExprNode* call) {
    ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
    if (!src) return NULL;
    LLVMValueRef sval = src->llvm_value;
    if (src->is_lvalue && src->goo_type) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
        if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "conv_load");
    }

    // string(b) where b is []byte (Task 2, stdlib unblocker): the
    // checker has already confirmed b's element kind is the byte
    // kind (see the checker's "string" arm, expression_checker.c),
    // ahead of the rune/int path below — a slice source never
    // reaches that path. Go copies on conversion: goo_cstr_from_bytes
    // allocates+memcpy's a fresh NUL-terminated buffer rather than
    // aliasing the slice's backing store.
    if (src->goo_type && src->goo_type->kind == TYPE_SLICE) {
        LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, sval, 0, "strconv_sl_data");
        LLVMValueRef data_len = LLVMBuildExtractValue(codegen->builder, sval, 1, "strconv_sl_len");
        value_info_free(src);

        // goo_cstr_from_bytes is not registered by
        // runtime_functions.def (out of this task's file allowlist)
        // — declare it lazily here on first use, the same
        // lazy-fallback pattern this arm already uses below for
        // goo_string_from_rune.
        LLVMValueRef to_cstr_fn = LLVMGetNamedFunction(codegen->module, "goo_cstr_from_bytes");
        if (!to_cstr_fn) {
            LLVMTypeRef i8_ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
            LLVMTypeRef i64_l = LLVMInt64TypeInContext(codegen->context);
            // data is void* at the C ABI level; i8* is bit-compatible.
            LLVMTypeRef params[] = { i8_ptr, i64_l };
            LLVMTypeRef fn_type = LLVMFunctionType(i8_ptr, params, 2, 0);
            to_cstr_fn = LLVMAddFunction(codegen->module, "goo_cstr_from_bytes", fn_type);
        }
        LLVMValueRef cstr_args[] = { data_ptr, data_len };
        LLVMValueRef cstr = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(to_cstr_fn),
                                           to_cstr_fn, cstr_args, 2, "strconv_cstr");

        LLVMTypeRef string_l = LLVMStructTypeInContext(codegen->context,
            (LLVMTypeRef[]){
                LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                LLVMInt64TypeInContext(codegen->context)
            }, 2, 0);
        LLVMValueRef sresult = LLVMGetUndef(string_l);
        sresult = LLVMBuildInsertValue(codegen->builder, sresult, cstr, 0, "strconv_str_data");
        sresult = LLVMBuildInsertValue(codegen->builder, sresult, data_len, 1, "strconv_str_len");
        return value_info_new(NULL, sresult, type_checker_get_builtin(checker, TYPE_STRING));
    }

    Type* i32_type = type_checker_get_builtin(checker, TYPE_INT32);
    LLVMTypeRef i32_l = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef rune_val = codegen_numeric_convert(codegen, sval, src->goo_type, i32_type, i32_l);
    value_info_free(src);

    // goo_string_from_rune is not registered by runtime_functions.def
    // (out of this task's file allowlist) — declare it lazily here
    // on first use, the same lazy-fallback pattern statement_codegen.c
    // uses for goo_string_new in the map-range lowering (its
    // goo_string_new comment explains why: avoids widening the
    // central runtime_functions.def table for a single call site).
    // The struct layout {i8*, i64} mirrors runtime_functions.c's
    // string type exactly (goo_string_t: {char* data; size_t length}).
    LLVMValueRef from_rune_fn = LLVMGetNamedFunction(codegen->module, "goo_string_from_rune");
    if (!from_rune_fn) {
        LLVMTypeRef string_l = LLVMStructTypeInContext(codegen->context,
            (LLVMTypeRef[]){
                LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                LLVMInt64TypeInContext(codegen->context)
            }, 2, 0);
        LLVMTypeRef params[] = { i32_l };
        LLVMTypeRef fn_type = LLVMFunctionType(string_l, params, 1, 0);
        from_rune_fn = LLVMAddFunction(codegen->module, "goo_string_from_rune", fn_type);
    }
    LLVMValueRef args[] = { rune_val };
    LLVMValueRef result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_rune_fn),
                                         from_rune_fn, args, 1, "str_from_rune");
    return value_info_new(NULL, result, type_checker_get_builtin(checker, TYPE_STRING));
}

// The value of one element of append(slice, e1, ...), in the LLVM type of the slice's
// elements. Returns NULL after an error.
static LLVMValueRef append_element_value(CodeGenerator* codegen, TypeChecker* checker,
                                         Type* slice_t, LLVMTypeRef elem_llvm, ASTNode* elem) {
    ValueInfo* ev = codegen_generate_expression(codegen, checker, elem);
    if (!ev) { return NULL; }
    if (!codegen_coerce_arg_to_param(codegen, checker, slice_t->data.slice.element_type, ev,
                                     elem->pos)) {
        value_info_free(ev);
        return NULL;
    }
    LLVMValueRef elem_val = ev->llvm_value;
    if (ev->is_lvalue) {
        LLVMTypeRef et = ev->goo_type ? codegen_type_to_llvm(codegen, ev->goo_type) : elem_llvm;
        elem_val = LLVMBuildLoad2(codegen->builder, et, elem_val, "append_elem");
    }

    // Coerce the element to the slice's element type — the slot that
    // holds it is elem_llvm-sized and the runtime copies
    // elem_llvm's size, so a mismatched-width value stored raw
    // either leaves undef upper bytes (an int8 -5 appended onto
    // []int64 read back as 251) or OOB-writes past a narrower
    // slot (a float64 appended onto []float32 stores 8 bytes into
    // a 4-byte slot). Same source-signedness rule as the var-decl,
    // constant-rebuild, and literal-element fixes, now centralized
    // in codegen_coerce_to_type.
    int append_src_signed = ev->goo_type ? type_is_signed(ev->goo_type) : 1;
    elem_val = codegen_coerce_to_type(codegen, elem_val, append_src_signed, elem_llvm);
    value_info_free(ev);
    return elem_val;
}

// append(slice, e1, e2, ...) with two or more elements. Go evaluates every element
// before it appends the first: an element can read the array that the call writes
// (`v = append(v, room[1], room[2])`, where v is a part of room). So the elements go
// into an array on the stack, and ONE runtime call copies them. One call also grows the
// array at most once, so the release of a replaced array (`L = append(L, ...)`) has one
// old array to free, as for a single element.
static bool append_many(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                        const CallExprNode* call, LLVMValueRef slice_slot, LLVMTypeRef elem_llvm) {
    LLVMValueRef bulk_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_append_bulk");
    if (!bulk_fn) {
        codegen_error(codegen, expr->pos, "goo_slice_append_bulk not found in module");
        return false;
    }
    unsigned count = 0;
    for (const ASTNode* elem = call->args->next; elem; elem = elem->next) {
        count++;
    }
    LLVMTypeRef array_llvm = LLVMArrayType(elem_llvm, count);
    LLVMValueRef array_slot = codegen_create_entry_alloca(codegen, array_llvm, "append_elems");
    LLVMTypeRef i64_l = LLVMInt64TypeInContext(codegen->context);
    unsigned index = 0;
    for (ASTNode* elem = call->args->next; elem; elem = elem->next) {
        LLVMValueRef value = append_element_value(codegen, checker, expr->node_type, elem_llvm,
                                                  elem);
        if (!value) { return false; }
        LLVMValueRef at[] = { LLVMConstInt(i64_l, 0, 0), LLVMConstInt(i64_l, index, 0) };
        LLVMValueRef slot = LLVMBuildInBoundsGEP2(codegen->builder, array_llvm, array_slot, at, 2,
                                                  "append_elems_at");
        LLVMBuildStore(codegen->builder, value, slot);
        index++;
    }
    LLVMValueRef args[] = { slice_slot, array_slot, LLVMConstInt(i64_l, count, 0),
                            LLVMSizeOf(elem_llvm) };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bulk_fn), bulk_fn, args, 4, "");
    return true;
}

static ValueInfo* lower_append(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call) {
    // append(dst, elems) -> slice, OR append(dst, s...) -> slice (Task
    // 4's bulk arm, selected by `has_spread`). Both share the same
    // dst-in-slot / possibly-regrown-header shape: dst is spilled to
    // a temp alloca so goo_slice_append{,_bulk}'s in-place amortized
    // grow (rewriting {data,len,cap}) is visible to the caller, which
    // stores the reloaded result back via `s = append(s, ...)`.
    Type* slice_t = expr->node_type;  // resolved by the type checker
    if (!slice_t || slice_t->kind != TYPE_SLICE) {
        codegen_error(codegen, expr->pos, "append: missing resolved slice type");
        return NULL;
    }
    LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, slice_t);
    LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, slice_t->data.slice.element_type);

    ValueInfo* sv = codegen_generate_expression(codegen, checker, call->args);
    if (!sv) return NULL;
    LLVMValueRef slice_val = sv->llvm_value;
    if (sv->is_lvalue) slice_val = LLVMBuildLoad2(codegen->builder, slice_llvm, slice_val, "append_slice");
    value_info_free(sv);

    LLVMValueRef slice_slot = codegen_create_entry_alloca(codegen, slice_llvm, "append_slice_slot");
    LLVMBuildStore(codegen->builder, slice_val, slice_slot);

    if (call->has_spread) {
        // src is []E (identical elem to dst) or, when dst's element
        // is byte, a string — extract {data,len} from whichever
        // aggregate it is, same field-0/1 convention the []byte(s)
        // conversion arm (expression_codegen.c AST_SLICE_CONVERSION)
        // uses for a string, and cap()/len() use for a slice.
        LLVMValueRef bulk_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_append_bulk");
        if (!bulk_fn) {
            codegen_error(codegen, expr->pos, "goo_slice_append_bulk not found in module");
            return NULL;
        }
        ValueInfo* src_v = codegen_generate_expression(codegen, checker, call->args->next);
        if (!src_v) return NULL;
        Type* src_t = src_v->goo_type;
        LLVMValueRef src_raw = src_v->llvm_value;
        if (src_v->is_lvalue && src_t) {
            LLVMTypeRef st = codegen_type_to_llvm(codegen, src_t);
            if (st) src_raw = LLVMBuildLoad2(codegen->builder, st, src_raw, "append_spread_src");
        }
        LLVMValueRef src_data, src_len;
        if (src_t && src_t->kind == TYPE_STRING) {
            src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "append_spread_str_ptr");
            src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "append_spread_str_len");
        } else {
            src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "append_spread_slice_data");
            src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "append_spread_slice_len");
        }
        value_info_free(src_v);

        LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
        LLVMValueRef args[] = { slice_slot, src_data, src_len, elem_size };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bulk_fn), bulk_fn, args, 4, "");
    } else if (!call->args->next) {
        // append(s) has no element: the result is s.
    } else if (call->args->next->next) {
        if (!append_many(codegen, checker, expr, call, slice_slot, elem_llvm)) { return NULL; }
    } else {
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_slice_append");
        if (!fn) { codegen_error(codegen, expr->pos, "goo_slice_append not found in module"); return NULL; }

        LLVMValueRef elem_val = append_element_value(codegen, checker, slice_t, elem_llvm,
                                                     call->args->next);
        if (!elem_val) { return NULL; }

        LLVMValueRef elem_slot = codegen_create_entry_alloca(codegen, elem_llvm, "append_elem_slot");
        LLVMBuildStore(codegen->builder, elem_val, elem_slot);

        LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
        LLVMValueRef args[] = { slice_slot, elem_slot, elem_size };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 3, "");
    }

    LLVMValueRef result = LLVMBuildLoad2(codegen->builder, slice_llvm, slice_slot, "append_result");
    return value_info_new(NULL, result, slice_t);
}

// Builtin numeric type conversion `T(x)` (F2). The type checker has
// already validated the single numeric/char argument and stamped the
// target type on expr->node_type. Evaluate the operand and emit the
// appropriate cast.
//
// Mirror the checker's shadowing gate: Go permits a user symbol to
// shadow a predeclared type name, so `func int(n int) int` makes
// `int(5)` a CALL, not a conversion. The name alone is not enough to
// decide — consult the symbol table (call_codegen_name_is_user_
// shadowed, call_arguments.c: a non-builtin hit means the name is shadowed). At
// codegen time every top-level function lives in the (persisted)
// global scope regardless of source order, so this needs no
// forward-reference fallback: fall through to the ordinary call path
// instead of silently converting. Without this, `int(5)` printed 5
// (conversion) rather than 105 (the user's function) — a silent
// miscompile of code that is legal in Go.
static ValueInfo* lower_numeric_conversion(CodeGenerator* codegen, TypeChecker* checker,
                                           ASTNode* expr, CallExprNode* call) {
    Type* target = expr->node_type;
    if (!target) {
        codegen_error(codegen, expr->pos, "conversion: missing resolved target type");
        return NULL;
    }
    ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
    if (!src) return NULL;
    LLVMValueRef sval = src->llvm_value;
    if (src->is_lvalue && src->goo_type) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
        if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "conv_load");
    }
    LLVMTypeRef to_l = codegen_type_to_llvm(codegen, target);
    if (!to_l) { value_info_free(src); return NULL; }
    LLVMValueRef out = codegen_numeric_convert(codegen, sval, src->goo_type, target, to_l);
    value_info_free(src);
    return value_info_new(NULL, out, target);
}

// The value `src` of a struct type as a value of `target`, which has the same fields.
// Each declared struct has an LLVM type of its own, and the two have one layout: a load
// through memory changes the type.
static LLVMValueRef struct_as(CodeGenerator* codegen, const ValueInfo* src, Type* target) {
    LLVMValueRef address = src->llvm_value;
    if (!src->is_lvalue) {
        address = codegen_create_entry_alloca(codegen, LLVMTypeOf(src->llvm_value), "struct_conv");
        LLVMBuildStore(codegen->builder, src->llvm_value, address);
    }
    LLVMTypeRef type = codegen_type_to_llvm(codegen, target);
    return type ? LLVMBuildLoad2(codegen->builder, type, address, "struct_conv_load") : NULL;
}

static bool lower_named_conversion(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   CallExprNode* call, const IdentifierNode* func_name,
                                   ValueInfo** result) {
    // Conversion to a NAMED type: `IntSlice(xs)`, `MyInt(n)`, `Spot(point)`.
    // The checker admitted it and stamped the named target on the node
    // (see its named-type conversion arm), so the only question here is
    // how to lower it.
    //
    // The discriminator matches the checker's: an is_builtin Variable
    // whose type is not a function is a TYPE NAME, not a value. Anything
    // else falls through to the ordinary call path unchanged.
    if (call->args && !call->args->next &&
        !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        Variable* tv = type_checker_lookup_variable(checker, func_name->name);
        Type* named = (tv && tv->is_builtin && tv->type &&
                       tv->type->kind != TYPE_FUNCTION) ? tv->type : NULL;
        int convertible_kind = named &&
            (named->kind == TYPE_SLICE || named->kind == TYPE_MAP ||
             named->kind == TYPE_STRING || named->kind == TYPE_BOOL ||
             named->kind == TYPE_STRUCT || type_is_numeric(named));
        if (convertible_kind) {
            Type* target = expr->node_type ? expr->node_type : named;
            ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
            if (!src) { *result = NULL; return true; }
            if (target->kind == TYPE_STRUCT) {
                LLVMValueRef value = struct_as(codegen, src, target);
                value_info_free(src);
                *result = value ? value_info_new(NULL, value, target) : NULL;
                return true;
            }
            LLVMValueRef sval = src->llvm_value;
            if (src->is_lvalue && src->goo_type) {
                LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
                if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "nconv_load");
            }
            // A named AGGREGATE (slice/map/string) has the identical LLVM
            // representation as its underlying type — the name exists only
            // in the type system, to carry a method set. So the conversion
            // is a pure retype with no instruction emitted. Only the
            // numeric case can actually change bits, and it reuses the
            // same helper the builtin conversion arm above uses rather
            // than growing a second width-coercion rule.
            LLVMValueRef out = sval;
            if (type_is_numeric(target)) {
                LLVMTypeRef to_l = codegen_type_to_llvm(codegen, target);
                if (!to_l) { value_info_free(src); *result = NULL; return true; }
                out = codegen_numeric_convert(codegen, sval, src->goo_type, target, to_l);
            }
            value_info_free(src);
            *result = value_info_new(NULL, out, target);
            return true;
        }
    }
    return false;
}

static ValueInfo* lower_new(CodeGenerator* codegen, ASTNode* expr) {
    // new(T) -> heap-allocated *T. The type checker stored the result
    // type (*T) on the node; allocate sizeof(T) and return the raw
    // pointer typed as *T. Neither goo_alloc (malloc) nor an arena
    // block is cleared, so the zero value is stored here: without it
    // new(T) handed back whatever the freed block last held, and a
    // slice field came up with a garbage length and capacity (#533).
    Type* ptr_type = expr->node_type;
    if (!ptr_type || ptr_type->kind != TYPE_POINTER) {
        codegen_error(codegen, expr->pos, "new: missing resolved pointer type");
        return NULL;
    }
    LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, ptr_type->data.pointer.pointee_type);
    if (!elem_llvm) {
        codegen_error(codegen, expr->pos, "new: cannot lower the element type");
        return NULL;
    }
    // The size and the zero value below both need a complete type.
    GOO_ASSERT(LLVMTypeIsSized(elem_llvm));
    LLVMValueRef size = LLVMSizeOf(elem_llvm);
    LLVMValueRef p = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, expr);
    LLVMBuildStore(codegen->builder, LLVMConstNull(elem_llvm), p);
    return value_info_new(NULL, p, ptr_type);
}

// Branch to a cold block that calls a no-argument noreturn runtime panic when
// `bad` is true, and continue in a fresh block otherwise. Returns 0 on a
// codegen error (already reported), 1 on success.
static int make_emit_panic_branch(CodeGenerator* codegen, LLVMValueRef bad, const char* panic_name,
                                  const char* bad_label, const char* ok_label, Position pos) {
    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, panic_name);
    if (!panic_fn) {
        codegen_error(codegen, pos, "make: runtime panic function unavailable");
        return 0;
    }
    LLVMBasicBlockRef bad_bb = codegen_create_block(codegen, bad_label);
    LLVMBasicBlockRef ok_bb = codegen_create_block(codegen, ok_label);
    LLVMBuildCondBr(codegen->builder, bad, bad_bb, ok_bb);
    codegen_set_insert_point(codegen, bad_bb);
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn, NULL, 0, "");
    LLVMBuildUnreachable(codegen->builder);
    codegen_set_insert_point(codegen, ok_bb);
    return 1;
}

static ValueInfo* lower_make(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                             CallExprNode* call) {
    // make(map[K]V[, hint]) -> GooMapSV* (map-literal codegen's
    // path, minus the key/value inserts: src/codegen/
    // expression_codegen.c's AST_PAREN_EXPR/MapLitNode case).
    // make([]T, n[, cap]) -> {ptr,len,cap} slice header built in IR
    // over a goo_slice_alloc'd zeroed backing store (calloc = Go
    // zero values), same aggregate shape as the slice-literal path.
    Type* made_type = expr->node_type;
    if (made_type && made_type->kind == TYPE_SLICE) {
        LLVMTypeRef elem_llvm = codegen_type_to_llvm(
            codegen, made_type->data.slice.element_type);
        if (!elem_llvm) {
            codegen_error(codegen, expr->pos, "make: cannot lower slice element type");
            return NULL;
        }
        // Length (2nd arg; the type checker guarantees it exists
        // and is an integer). Load if lvalue, then widen to i64
        // with signedness-correct extension.
        ValueInfo* lv = codegen_generate_expression(codegen, checker, call->args->next);
        if (!lv) return NULL;
        if (lv->is_lvalue && lv->goo_type) {
            LLVMTypeRef lt = codegen_type_to_llvm(codegen, lv->goo_type);
            if (lt) {
                lv->llvm_value = LLVMBuildLoad2(codegen->builder, lt,
                                                lv->llvm_value, "make_len_load");
                lv->is_lvalue = 0;
            }
        }
        LLVMValueRef len64 = codegen_widen_index(codegen, lv);
        value_info_free(lv);
        // Capacity (optional 3rd arg) defaults to the length.
        LLVMValueRef cap64 = len64;
        if (call->args->next->next) {
            ValueInfo* cv = codegen_generate_expression(codegen, checker,
                                                        call->args->next->next);
            if (!cv) return NULL;
            if (cv->is_lvalue && cv->goo_type) {
                LLVMTypeRef ct = codegen_type_to_llvm(codegen, cv->goo_type);
                if (ct) {
                    cv->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                    cv->llvm_value, "make_cap_load");
                    cv->is_lvalue = 0;
                }
            }
            cap64 = codegen_widen_index(codegen, cv);
            value_info_free(cv);
        }
        LLVMValueRef alloc_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_alloc");
        if (!alloc_fn) {
            codegen_error(codegen, expr->pos, "make: goo_slice_alloc unavailable");
            return NULL;
        }
        // Go's makeslice range checks: a negative len, a negative cap,
        // or len > cap must panic. Unchecked, a negative len became a
        // slice whose len passed every later bounds check, and
        // len > cap wrote past the cap-sized backing store (C5).
        // Signed compares on the widened i64 values.
        LLVMValueRef zero64 = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 0, 1);
        LLVMValueRef len_neg = LLVMBuildICmp(codegen->builder, LLVMIntSLT,
                                             len64, zero64, "make_len_neg");
        if (!make_emit_panic_branch(codegen, len_neg, "goo_panic_makeslice_len",
                                    "make.len_bad", "make.len_ok", expr->pos)) {
            return NULL;
        }
        LLVMValueRef cap_neg = LLVMBuildICmp(codegen->builder, LLVMIntSLT,
                                             cap64, zero64, "make_cap_neg");
        LLVMValueRef len_gt_cap = LLVMBuildICmp(codegen->builder, LLVMIntSGT,
                                                len64, cap64, "make_len_gt_cap");
        LLVMValueRef cap_bad = LLVMBuildOr(codegen->builder, cap_neg, len_gt_cap,
                                           "make_cap_bad");
        if (!make_emit_panic_branch(codegen, cap_bad, "goo_panic_makeslice_cap",
                                    "make.cap_bad", "make.cap_ok", expr->pos)) {
            return NULL;
        }
        // Allocate CAP elements (not len) so writes within capacity
        // after a future reslice stay in bounds.
        LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
        LLVMValueRef alloc_args[2] = { cap64, elem_size };
        LLVMValueRef data = LLVMBuildCall2(codegen->builder,
                                           LLVMGlobalGetValueType(alloc_fn),
                                           alloc_fn, alloc_args, 2, "make_slice_data");
        LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, made_type);
        LLVMValueRef slice_val = LLVMGetUndef(slice_llvm);
        slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, data, 0, "slice_ptr");
        slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, len64, 1, "slice_len");
        slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, cap64, 2, "slice_cap");
        return value_info_new(NULL, slice_val, made_type);
    }
    if (made_type && made_type->kind == TYPE_CHANNEL) {
        // make(chan T[, capacity]) -> buffered/unbuffered channel.
        // codegen_generate_make_chan_call reads expr->node_type
        // (the resolved TYPE_CHANNEL, already stamped above) for
        // the element size/ABI layout and call->args->next for the
        // optional capacity expression — it never inspects
        // call->args[0] itself, so it is agnostic to whether that
        // node is a bare type-name identifier (make_chan(T, n)) or
        // a chan_type AST node (make(chan T, n)). Reused as-is
        // rather than duplicating the ABI-size/capacity plumbing.
        return codegen_generate_make_chan_call(codegen, checker, expr);
    }
    if (!made_type || made_type->kind != TYPE_MAP) {
        codegen_error(codegen, expr->pos, "make: missing resolved map or slice type");
        return NULL;
    }
    // The optional size hint is evaluated for side effects (Go
    // allows an arbitrary expression there) and discarded — the
    // map runtime has no pre-sizing to apply it to.
    if (call->args && call->args->next) {
        ValueInfo* hint = codegen_generate_expression(codegen, checker, call->args->next);
        if (!hint) return NULL;
        value_info_free(hint);
    }
    LLVMValueRef m = codegen_emit_map_new(codegen, checker, made_type->data.map.key_type, expr->pos);
    if (!m) {
        return NULL;
    }
    return value_info_new(NULL, m, made_type);
}

static ValueInfo* lower_panic(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                              CallExprNode* call) {
    // panic(v) -> goo_panic(message); the runtime prints "panic: <msg>"
    // and abort()s. A string arg goes to goo_panic_n as (pointer,
    // length), so a substring prints only its own bytes (#529). Any
    // other arg uses a generic message (structured panic values are
    // future work). goo_panic never returns, so terminate the block
    // with `unreachable`.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
    LLVMValueRef fn_n = LLVMGetNamedFunction(codegen->module, "goo_panic_n");
    if (!fn || !fn_n) {
        codegen_error(codegen, expr->pos, "goo_panic not found in module");
        return NULL;
    }
    LLVMValueRef msg = NULL;
    LLVMValueRef msg_len = NULL;
    if (call->args) {
        ValueInfo* v = codegen_generate_expression(codegen, checker, call->args);
        if (v && v->goo_type && v->goo_type->kind == TYPE_STRING) {
            LLVMValueRef sv = v->llvm_value;
            if (v->is_lvalue) {
                LLVMTypeRef st = codegen_type_to_llvm(codegen, v->goo_type);
                if (st) sv = LLVMBuildLoad2(codegen->builder, st, sv, "panic_load");
            }
            codegen_string_parts(codegen, sv, &msg, &msg_len);
        }
        if (v) value_info_free(v);
    }
    if (msg) {
        LLVMValueRef panic_args[] = { msg, msg_len };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn_n), fn_n, panic_args, 2, "");
    } else {
        msg = LLVMBuildGlobalStringPtr(codegen->builder, "panic", "panic_generic");
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, &msg, 1, "");
    }
    // goo_panic abort()s at runtime, so code after it is dead — but we do
    // NOT emit `unreachable` here: the surrounding statement (if-body,
    // function epilogue) adds the block terminator, and a second
    // terminator would be invalid IR. Post-panic code is emitted and
    // never executed, same as any void builtin call.
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

// error("msg") -> !T error union (error case).
// The resolved !T is in expr->node_type (set by the type checker).
// Fall back to the current function's return type if needed.
static ValueInfo* lower_error_builtin(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                      CallExprNode* call) {
    Type* result_type = expr->node_type;
    if (!result_type || !type_is_error_union(result_type)) {
        result_type = codegen->current_function_info
                      ? codegen->current_function_info->goo_type : NULL;
    }
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos,
                      "error(): no !T context available (not inside !T function)");
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    // Evaluate the message argument — produces a goo_string_t {i8*, i64}.
    ValueInfo* msg_vi = codegen_generate_expression(codegen, checker, call->args);
    if (!msg_vi) return NULL;
    LLVMValueRef msg_val = msg_vi->llvm_value;
    if (msg_vi->is_lvalue && msg_vi->goo_type) {
        LLVMTypeRef mt = codegen_type_to_llvm(codegen, msg_vi->goo_type);
        if (mt) msg_val = LLVMBuildLoad2(codegen->builder, mt, msg_val, "err_msg_load");
    }
    value_info_free(msg_vi);

    // Build the error case. codegen_create_error_union_error inserts
    // msg_val into field 1 of the data union, which is goo_string_t
    // (the default error type after the type_mapping.c change).
    LLVMValueRef error_val = codegen_create_error_union_error(codegen, union_llvm, msg_val);
    if (!error_val) return NULL;
    return value_info_new(NULL, error_val, result_type);
}

static ValueInfo* lower_len(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                            CallExprNode* call) {
    // len(arg) — extract field 1 (the length) from a slice or
    // string struct. Both share the `{ ptr, i64 }` layout, so
    // a single InsertValue path covers them. Array len could
    // be constant-folded; deferred until needed.
    ValueInfo* arg = codegen_generate_operand_in_place(codegen, checker, call->args);
    if (!arg) return NULL;
    // Array: len is the static element count (a compile-time constant).
    // An array is a raw [N x T] value, not a {ptr,len} aggregate, so
    // there is no header field to extract — and we return before the
    // load below so a large array is never materialized just to be
    // discarded.
    if (arg->goo_type && arg->goo_type->kind == TYPE_ARRAY) {
        LLVMValueRef n = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                      (unsigned long long)arg->goo_type->data.array.length, 0);
        value_info_free(arg);
        return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
    }
    LLVMValueRef raw = arg->llvm_value;
    if (arg->is_lvalue && arg->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, arg->goo_type);
        if (lt) raw = LLVMBuildLoad2(codegen->builder, lt, raw, "len_load");
    }
    // TYPE_MAP lowers to an opaque i8* (GooMapSV*), not the
    // {ptr,len,cap}/{ptr,len} aggregate slices/strings share —
    // ExtractValue below would segfault on it. Route through the
    // runtime entry-count helper instead.
    if (arg->goo_type && arg->goo_type->kind == TYPE_MAP) {
        LLVMValueRef len_fn = LLVMGetNamedFunction(codegen->module, "goo_map_len_sv");
        if (!len_fn) {
            codegen_error(codegen, expr->pos, "len: goo_map_len_sv unavailable");
            value_info_free(arg);
            return NULL;
        }
        LLVMValueRef map_len = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(len_fn),
                                              len_fn, &raw, 1, "map_len");
        value_info_free(arg);
        return value_info_new(NULL, map_len, type_checker_get_builtin(checker, TYPE_INT64));
    }
    // Go: len returns `int` (i64 here) — the slice header already
    // stores the length as i64, so no truncation.
    LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, raw, 1, "len");
    value_info_free(arg);
    return value_info_new(NULL, len64, type_checker_get_builtin(checker, TYPE_INT64));
}

static ValueInfo* lower_clear(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                              CallExprNode* call) {
    // clear(m) / clear(s) -> void (Go 1.21). Map: one
    // goo_map_clear_sv pass (its own dedicated runtime routine,
    // sibling to goo_map_delete_sv). Slice: memset the backing
    // store over exactly `len` elements — NOT `cap`; Go leaves any
    // extra capacity beyond len untouched — the header itself
    // (data/len/cap) is never rewritten, so this is a value clear,
    // not a truncation.
    ValueInfo* arg = codegen_generate_expression(codegen, checker, call->args);
    if (!arg) return NULL;
    LLVMValueRef raw = arg->llvm_value;
    if (arg->is_lvalue && arg->goo_type) {
        LLVMTypeRef at = codegen_type_to_llvm(codegen, arg->goo_type);
        if (at) raw = LLVMBuildLoad2(codegen->builder, at, raw, "clear_load");
    }
    if (arg->goo_type && arg->goo_type->kind == TYPE_MAP) {
        LLVMValueRef clear_fn = LLVMGetNamedFunction(codegen->module, "goo_map_clear_sv");
        if (!clear_fn) {
            codegen_error(codegen, expr->pos, "clear: goo_map_clear_sv unavailable");
            value_info_free(arg);
            return NULL;
        }
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(clear_fn), clear_fn, &raw, 1, "");
        value_info_free(arg);
        return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
    }
    // TYPE_SLICE — the only other kind the checker admits.
    GOO_ASSERT(arg->goo_type != NULL);
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, raw, 0, "clear_data");
    LLVMValueRef len  = LLVMBuildExtractValue(codegen->builder, raw, 1, "clear_len");
    LLVMTypeRef clear_elem_llvm = codegen_type_to_llvm(codegen, arg->goo_type->data.slice.element_type);
    LLVMValueRef elem_size = LLVMSizeOf(clear_elem_llvm);
    LLVMValueRef total_bytes = LLVMBuildMul(codegen->builder, len, elem_size, "clear_bytes");
    LLVMValueRef zero_byte = LLVMConstInt(LLVMInt8TypeInContext(codegen->context), 0, 0);
    LLVMBuildMemSet(codegen->builder, data, zero_byte, total_bytes, 1);
    value_info_free(arg);
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static ValueInfo* lower_cap(CodeGenerator* codegen, TypeChecker* checker, CallExprNode* call) {
    // cap(slice) — extract field 2 (capacity) from the 3-field slice
    // header. Mirrors len() but reads field 2 instead of field 1.
    ValueInfo* arg = codegen_generate_operand_in_place(codegen, checker, call->args);
    if (!arg) return NULL;
    // Array: cap == len == the static element count (a compile-time
    // constant); no {ptr,len,cap} header to extract. Return before the
    // load so a large array is never materialized.
    if (arg->goo_type && arg->goo_type->kind == TYPE_ARRAY) {
        LLVMValueRef n = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                      (unsigned long long)arg->goo_type->data.array.length, 0);
        value_info_free(arg);
        return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
    }
    LLVMValueRef raw = arg->llvm_value;
    if (arg->is_lvalue && arg->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, arg->goo_type);
        if (lt) raw = LLVMBuildLoad2(codegen->builder, lt, raw, "cap_load");
    }
    // Go: cap returns `int` (i64 here) — no truncation.
    LLVMValueRef cap64 = LLVMBuildExtractValue(codegen->builder, raw, 2, "cap");
    value_info_free(arg);
    return value_info_new(NULL, cap64, type_checker_get_builtin(checker, TYPE_INT64));
}

static ValueInfo* lower_copy(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                             CallExprNode* call) {
    // copy(dst, src) -> int (Go-exact: min(len(dst), len(src))
    // elements moved via memmove — overlap-safe). dst is always a
    // slice (typecheck-enforced); src is a slice OR, when dst's
    // element is byte, a string. copy() never resizes dst, so unlike
    // append() there is no slot/pointer indirection needed — just
    // extract each side's raw {data,len} and hand them straight to
    // goo_slice_copy_raw.
    LLVMValueRef copy_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_copy_raw");
    if (!copy_fn) {
        codegen_error(codegen, expr->pos, "goo_slice_copy_raw not found in module");
        return NULL;
    }

    ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
    if (!dv) return NULL;
    Type* dst_t = dv->goo_type;
    if (!dst_t || dst_t->kind != TYPE_SLICE) {
        codegen_error(codegen, expr->pos, "copy: missing resolved destination slice type");
        value_info_free(dv);
        return NULL;
    }
    LLVMTypeRef dst_llvm = codegen_type_to_llvm(codegen, dst_t);
    LLVMValueRef dst_raw = dv->llvm_value;
    if (dv->is_lvalue) dst_raw = LLVMBuildLoad2(codegen->builder, dst_llvm, dst_raw, "copy_dst_load");
    value_info_free(dv);
    LLVMValueRef dst_data = LLVMBuildExtractValue(codegen->builder, dst_raw, 0, "copy_dst_data");
    LLVMValueRef dst_len  = LLVMBuildExtractValue(codegen->builder, dst_raw, 1, "copy_dst_len");

    ValueInfo* sv2 = codegen_generate_expression(codegen, checker, call->args->next);
    if (!sv2) return NULL;
    Type* src_t = sv2->goo_type;
    LLVMValueRef src_raw = sv2->llvm_value;
    if (sv2->is_lvalue && src_t) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, src_t);
        if (st) src_raw = LLVMBuildLoad2(codegen->builder, st, src_raw, "copy_src_load");
    }
    LLVMValueRef src_data, src_len;
    if (src_t && src_t->kind == TYPE_STRING) {
        src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "copy_src_str_ptr");
        src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "copy_src_str_len");
    } else {
        src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "copy_src_slice_data");
        src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "copy_src_slice_len");
    }
    value_info_free(sv2);

    LLVMTypeRef copy_elem_llvm = codegen_type_to_llvm(codegen, dst_t->data.slice.element_type);
    LLVMValueRef elem_size = LLVMSizeOf(copy_elem_llvm);
    LLVMValueRef args[] = { dst_data, dst_len, src_data, src_len, elem_size };
    LLVMValueRef n = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(copy_fn),
                                    copy_fn, args, 5, "copy_n");
    return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
}

static ValueInfo* lower_close(CodeGenerator* codegen, TypeChecker* checker, CallExprNode* call) {
    // close(ch) -> goo_chan_close(ptr) (P3.1). An IDENTIFIER channel
    // operand's own expression codegen already yields the runtime
    // pointer value (codegen_generate_identifier auto-loads an
    // lvalue) — but a struct-field or index channel operand
    // (`close(b.ch)`) returns the field's storage ADDRESS instead
    // (is_lvalue=1), same as any other field. Task #9: load through
    // it here, mirroring the identical guard
    // codegen_generate_channel_recv/send apply to their own channel
    // argument (lowlevel_codegen.c) — this call site was the one
    // spot that still assumed "no extra load needed".
    ValueInfo* chan_arg = codegen_generate_expression(codegen, checker, call->args);
    if (!chan_arg) return NULL;
    if (chan_arg->is_lvalue && chan_arg->goo_type) {
        LLVMTypeRef ct = codegen_type_to_llvm(codegen, chan_arg->goo_type);
        if (ct) {
            chan_arg->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                  chan_arg->llvm_value, "chan_close_load");
            chan_arg->is_lvalue = 0;
        }
    }
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef close_param_types[] = { void_ptr_type };
    LLVMTypeRef close_func_type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                                    close_param_types, 1, 0);
    LLVMValueRef close_fn = LLVMGetNamedFunction(codegen->module, "goo_chan_close");
    if (!close_fn) {
        close_fn = LLVMAddFunction(codegen->module, "goo_chan_close", close_func_type);
    }
    LLVMValueRef close_arg = chan_arg->llvm_value;
    LLVMBuildCall2(codegen->builder, close_func_type, close_fn, &close_arg, 1, "");
    value_info_free(chan_arg);
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static ValueInfo* lower_delete(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                               CallExprNode* call) {
    // delete(m, k) — unlink the entry for k from m via
    // goo_map_delete_sv. Map handling mirrors the len() arm above
    // (load the map pointer if it's an lvalue); the key is packed
    // into its i64 slot via codegen_map_key_to_slot, same as every
    // other map op site (m[k] = v, src/codegen/expression_codegen.c).
    ValueInfo* map_arg = codegen_generate_expression(codegen, checker, call->args);
    if (!map_arg) return NULL;
    LLVMValueRef map_raw = map_arg->llvm_value;
    if (map_arg->is_lvalue && map_arg->goo_type) {
        LLVMTypeRef mt = codegen_type_to_llvm(codegen, map_arg->goo_type);
        if (mt) map_raw = LLVMBuildLoad2(codegen->builder, mt, map_raw, "delete_map_load");
    }
    ValueInfo* key_arg = codegen_generate_expression(codegen, checker, call->args->next);
    if (!key_arg) { value_info_free(map_arg); return NULL; }
    Type* del_key_type = (map_arg->goo_type && map_arg->goo_type->kind == TYPE_MAP)
        ? map_arg->goo_type->data.map.key_type : key_arg->goo_type;
    // Box a concrete key into an interface-typed map key BEFORE
    // slot-packing (Task 2) — no-op for every non-interface-keyed map.
    if (!codegen_box_map_key_if_needed(codegen, checker, key_arg, del_key_type, expr->pos)) {
        value_info_free(map_arg);
        value_info_free(key_arg);
        return NULL;
    }
    LLVMValueRef key_ptr = codegen_map_key_to_slot(codegen, checker, key_arg, del_key_type);
    LLVMValueRef del_fn = LLVMGetNamedFunction(codegen->module, "goo_map_delete_sv");
    if (!del_fn) {
        codegen_error(codegen, expr->pos, "delete: goo_map_delete_sv unavailable");
        value_info_free(map_arg);
        value_info_free(key_arg);
        return NULL;
    }
    LLVMValueRef args[2] = { map_raw, key_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(del_fn), del_fn, args, 2, "");
    value_info_free(map_arg);
    value_info_free(key_arg);
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static ValueInfo* lower_min_max(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                CallExprNode* call, const IdentifierNode* func_name) {
    // min(a, b, ...) / max(a, b, ...) -> a chain of compare+select
    // folded left-to-right over the arguments, at the common type
    // the checker already resolved (type_check_minmax_call in
    // expression_checker.c stamped EVERY argument node to
    // expr->node_type, adapting untyped-constant-rooted literals as
    // needed — so every arg here already generates a value of the
    // exact same LLVM type; no further coercion is needed).
    int is_min = strcmp(func_name->name, "min") == 0;
    Type* result_t = expr->node_type;
    if (!result_t) {
        codegen_error(codegen, expr->pos, "%s: missing resolved type", func_name->name);
        return NULL;
    }
    LLVMTypeRef result_llvm = codegen_type_to_llvm(codegen, result_t);

    ValueInfo* acc_v = codegen_generate_expression(codegen, checker, call->args);
    if (!acc_v) return NULL;
    LLVMValueRef acc = acc_v->llvm_value;
    if (acc_v->is_lvalue) acc = LLVMBuildLoad2(codegen->builder, result_llvm, acc, "minmax_acc");
    value_info_free(acc_v);

    for (ASTNode* a = call->args->next; a; a = a->next) {
        ValueInfo* v = codegen_generate_expression(codegen, checker, a);
        if (!v) return NULL;
        LLVMValueRef cur = v->llvm_value;
        if (v->is_lvalue) cur = LLVMBuildLoad2(codegen->builder, result_llvm, cur, "minmax_arg");
        value_info_free(v);

        LLVMValueRef take_cur;
        if (result_t->kind == TYPE_STRING) {
            // Lexicographic order via the same runtime comparator
            // `<`/`>` on strings already lowers through
            // (binary_ops.c's binary_op_string_cmp) —
            // reimplemented inline here since that helper is
            // file-static in a different translation unit.
            LLVMValueRef cmp_fn = LLVMGetNamedFunction(codegen->module, "goo_string_cmp");
            if (!cmp_fn) {
                codegen_error(codegen, expr->pos, "%s: goo_string_cmp unavailable", func_name->name);
                return NULL;
            }
            LLVMValueRef cmp_args[2] = { cur, acc };
            LLVMValueRef cmp = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(cmp_fn),
                                              cmp_fn, cmp_args, 2, "minmax_strcmp");
            LLVMValueRef zero32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
            take_cur = LLVMBuildICmp(codegen->builder, is_min ? LLVMIntSLT : LLVMIntSGT,
                                     cmp, zero32, "minmax_take");
        } else if (type_is_float(result_t)) {
            // Go: "if any argument is NaN, min/max returns NaN"
            // (pkg.go.dev/builtin#min) — propagated across the
            // WHOLE fold, not just the current pair: take_cur is
            // true when cur is NaN (adopt it, propagating), OR the
            // ordered comparison favors cur AND acc is NOT already
            // a propagated NaN (once acc is NaN it must stay NaN,
            // never overwritten by a later non-NaN cur — a plain
            // "ordered OR either-is-NaN" formula would wrongly let
            // a later finite cur clear an already-NaN acc).
            // Ordered fcmp (olt/ogt) is false for either operand
            // NaN, which is exactly the "not naturally comparable"
            // half this needs.
            //
            // Documented deviation (not exercised by the golden
            // probes): Go additionally treats negative zero as
            // smaller than positive zero for min (and the mirror
            // for max); IEEE ordered comparison treats -0.0 == 0.0,
            // so `min(-0.0, 0.0)` here may return either zero
            // rather than Go's guaranteed -0.0. A signbit-aware
            // tie-break would close this; out of scope alongside
            // the float/string constant-folding gap (see the task
            // report).
            LLVMRealPredicate pred = is_min ? LLVMRealOLT : LLVMRealOGT;
            LLVMValueRef ordered_take = LLVMBuildFCmp(codegen->builder, pred, cur, acc, "minmax_flt_cmp");
            LLVMValueRef cur_nan = LLVMBuildFCmp(codegen->builder, LLVMRealUNO, cur, cur, "minmax_cur_nan");
            LLVMValueRef acc_nan = LLVMBuildFCmp(codegen->builder, LLVMRealUNO, acc, acc, "minmax_acc_nan");
            LLVMValueRef acc_ok = LLVMBuildNot(codegen->builder, acc_nan, "minmax_acc_ok");
            LLVMValueRef ordered_and_acc_ok = LLVMBuildAnd(codegen->builder, ordered_take, acc_ok,
                                                           "minmax_ord_ok");
            take_cur = LLVMBuildOr(codegen->builder, cur_nan, ordered_and_acc_ok, "minmax_take");
        } else {
            // Integer — signed vs. unsigned changes which icmp
            // predicate is correct (e.g. uint64 0xFFFF...FFFF is the
            // MAXIMUM, not -1).
            int is_signed = type_is_signed(result_t);
            LLVMIntPredicate pred = is_min
                ? (is_signed ? LLVMIntSLT : LLVMIntULT)
                : (is_signed ? LLVMIntSGT : LLVMIntUGT);
            take_cur = LLVMBuildICmp(codegen->builder, pred, cur, acc, "minmax_cmp");
        }
        acc = LLVMBuildSelect(codegen->builder, take_cur, cur, acc, "minmax_sel");
    }
    return value_info_new(NULL, acc, result_t);
}

bool codegen_lower_identifier_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   CallExprNode* call, ValueInfo** result) {
    IdentifierNode* func_name = (IdentifierNode*)call->function;
    if (strcmp(func_name->name, "make_chan") == 0) {
        *result = codegen_generate_make_chan_call(codegen, checker, expr);
        return true;
    }
    // As in the checker, a user `func string(...)` makes `string(x)` an ordinary call and
    // not a conversion.
    if (strcmp(func_name->name, "string") == 0 && call->args && !call->args->next
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_string_conversion(codegen, checker, call);
        return true;
    }
    if (codegen_is_numeric_type_name(func_name->name) && call->args && !call->args->next
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_numeric_conversion(codegen, checker, expr, call);
        return true;
    }
    if (lower_named_conversion(codegen, checker, expr, call, func_name, result)) {
        return true;
    }
    if (strcmp(func_name->name, "new") == 0) {
        *result = lower_new(codegen, expr);
        return true;
    }
    if (strcmp(func_name->name, "make") == 0) {
        *result = lower_make(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "println") == 0) {
        *result = codegen_generate_println_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(func_name->name, "panic") == 0) {
        *result = lower_panic(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "len") == 0 && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_len(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "close") == 0 && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_close(codegen, checker, call);
        return true;
    }
    if (strcmp(func_name->name, "delete") == 0 && call->args && call->args->next
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_delete(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "clear") == 0 && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_clear(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "cap") == 0 && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_cap(codegen, checker, call);
        return true;
    }
    if (strcmp(func_name->name, "append") == 0 && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_append(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(func_name->name, "copy") == 0 && call->args && call->args->next
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_copy(codegen, checker, expr, call);
        return true;
    }
    if ((strcmp(func_name->name, "min") == 0 || strcmp(func_name->name, "max") == 0) && call->args
        && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
        *result = lower_min_max(codegen, checker, expr, call, func_name);
        return true;
    }
    if (strcmp(func_name->name, "print") == 0) {
        *result = codegen_generate_print_call(codegen, checker, expr);
        return true;
    }
    if (strcmp(func_name->name, "error") == 0 && call->args && !call->args->next) {
        *result = lower_error_builtin(codegen, checker, expr, call);
        return true;
    }
    return false;
}
#endif

ValueInfo* codegen_generate_make_chan_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if LLVM_AVAILABLE
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    
    CallExprNode* call = (CallExprNode*)expr;
    
    // Count arguments: make_chan(type, buffer_size)
    size_t arg_count = 0;
    ASTNode* arg = call->args;
    while (arg) {
        arg_count++;
        arg = arg->next;
    }
    
    if (arg_count < 1 || arg_count > 2) {
        codegen_error(codegen, expr->pos, "make_chan requires 1 or 2 arguments: make_chan(type) or make_chan(type, buffer_size)");
        return NULL;
    }
    
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);

    // The ring slot holds the element with its padding, so the size comes from the data
    // layout. Type.size is a plain sum of the field sizes: for {int8, int64} it gives 9,
    // and goo_chan_send would copy 9 of the 16 bytes. An element with no size (struct{})
    // keeps the slot of an int.
    size_t elem_bytes = sizeof(int);
    if (expr->node_type && expr->node_type->kind == TYPE_CHANNEL &&
        expr->node_type->data.channel.element_type) {
        LLVMTypeRef llvm_elem = codegen_type_to_llvm(codegen, expr->node_type->data.channel.element_type);
        if (!llvm_elem) {
            return NULL;
        }
        const size_t size = (size_t)LLVMABISizeOfType(LLVMGetModuleDataLayout(codegen->module), llvm_elem);
        if (size > 0) {
            elem_bytes = size;
        }
    }
    LLVMValueRef elem_size = LLVMConstInt(i64, elem_bytes, 0);

    // Get buffer size (default to 0 for unbuffered channel)
    LLVMValueRef buffer_size = LLVMConstInt(i64, 0, 0);
    if (arg_count == 2) {
        // Generate the buffer size argument
        ASTNode* size_arg = call->args->next;  // Second argument
        ValueInfo* size_val = codegen_generate_expression(codegen, checker, size_arg);
        if (!size_val) return NULL;

        // Load through the address first when the capacity is an lvalue
        // (e.g. a struct-field selector `p.count`) — otherwise the pointer
        // itself reaches the ZExt below and fails verification. Mirrors the
        // load-if-lvalue idiom the make(slice) length/capacity path uses.
        if (size_val->is_lvalue && size_val->goo_type) {
            LLVMTypeRef st = codegen_type_to_llvm(codegen, size_val->goo_type);
            if (st) {
                size_val->llvm_value = LLVMBuildLoad2(codegen->builder, st,
                                                      size_val->llvm_value,
                                                      "make_chan_cap_load");
                size_val->is_lvalue = 0;
            }
        }

        // Convert to size_t if needed
        buffer_size = size_val->llvm_value;
        if (LLVMTypeOf(buffer_size) != i64) {
            buffer_size = LLVMBuildZExt(codegen->builder, buffer_size, i64, "buffer_size_ext");
        }
        value_info_free(size_val);
    }

    // Get the goo_make_chan function — build all types in codegen->context
    LLVMTypeRef param_types[] = { i64, i64 };
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef make_chan_func_type = LLVMFunctionType(void_ptr_type, param_types, 2, 0);

    LLVMValueRef make_chan_func = LLVMGetNamedFunction(codegen->module, "goo_make_chan");
    if (!make_chan_func) {
        // Declare goo_make_chan if not already declared
        make_chan_func = LLVMAddFunction(codegen->module, "goo_make_chan", make_chan_func_type);
    }

    // Call goo_make_chan(elem_size, buffer_size)
    LLVMValueRef args[] = { elem_size, buffer_size };
    LLVMValueRef channel = LLVMBuildCall2(codegen->builder, make_chan_func_type, make_chan_func, args, 2, "new_channel");

    // Create result value info
    ValueInfo* result_info = xmalloc(sizeof(ValueInfo));
    result_info->name = NULL;
    result_info->llvm_value = channel;
    result_info->goo_type = expr->node_type;  // resolved TYPE_CHANNEL from type checker (Task 2 uses this)
    result_info->is_lvalue = 0;
    result_info->is_moved = 0;
    result_info->is_initialized = 1;

    return result_info;
#else
    codegen_error(codegen, expr->pos, "Channel creation requires LLVM");
    return NULL;
#endif
}
