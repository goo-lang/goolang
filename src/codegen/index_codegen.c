// Lowers the access to an element: an index expression or a slice expression.
#include "codegen.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_RC_IMMORTAL / GOO_OBJ_HEADER_SIZE, for the headered slice backing
#include "shim_signatures.h"
#include "src/codegen/alloc.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/element_access.h"
#include "src/codegen/function_values.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/fixed_values.h"

#if LLVM_AVAILABLE

// Composite-data lowering: index expressions (array/slice/map),
// struct field selectors, struct literals, and slice literals.
// Split from expression_codegen.c (refactor, no behavior change).



static bool is_array_or_struct(const Type* type) {
    return type && ((type->kind == TYPE_ARRAY) || (type->kind == TYPE_STRUCT));
}

// A field selector and an index expression give an address already when their
// base does. So only a name and a dereference need an arm here.
ValueInfo* codegen_generate_operand_in_place(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* expr) {
    GOO_ASSERT(codegen && expr);  // each caller has the node that it reads
    // The general path refuses a variable in the value of a package constant (#514).
    if (codegen->in_package_constant) {
        return codegen_generate_expression(codegen, checker, expr);
    }
    if (expr->type == AST_IDENTIFIER) {
        const ValueInfo* var = codegen_lookup_value(codegen, ((IdentifierNode*)expr)->name);
        if (var && var->is_lvalue && is_array_or_struct(var->goo_type)) {
            // A copy: the caller frees its result, and the value table owns `var`.
            ValueInfo* out = value_info_new(var->name, var->llvm_value, var->goo_type);
            out->is_lvalue = 1;
            return out;
        }
    } else if (expr->type == AST_UNARY_EXPR &&
               ((UnaryExprNode*)expr)->operator == TOKEN_MULTIPLY &&
               is_array_or_struct(codegen_resolve_type(codegen, expr->node_type))) {
        return codegen_emit_lvalue_address(codegen, checker, expr);
    }
    return codegen_generate_expression(codegen, checker, expr);
}
#endif


ValueInfo* codegen_generate_index_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_INDEX_EXPR) return NULL;
    
    IndexExprNode* index_expr = (IndexExprNode*)expr;
    
    // Generate code for the base expression (array/slice/map). An array stays
    // in place: a copy of it is slow, and a large one crashes the backend.
    ValueInfo* base_val = codegen_generate_operand_in_place(codegen, checker, index_expr->expr);
    if (!base_val) {
        codegen_error(codegen, expr->pos, "Failed to generate base expression for index");
        return NULL;
    }
    
    // Generate code for the index expression
    ValueInfo* index_val = codegen_generate_expression(codegen, checker, index_expr->index);
    if (!index_val) {
        codegen_error(codegen, expr->pos, "Failed to generate index expression");
        value_info_free(base_val);
        return NULL;
    }

    // Arc 16: load an lvalue index (e.g. a bare struct-field selector
    // `arr[s.id]`) before it is ever widened or used as a map key — mirrors
    // the write path's identical load in codegen_emit_lvalue_address's
    // AST_INDEX_EXPR arm (expression_codegen.c). Without this,
    // codegen_widen_index fed the field's ADDRESS into LLVMBuildSExt
    // ("SExt only operates on integer" module-verifier crash) on every
    // read whose index was itself an lvalue.
    if (index_val->is_lvalue && index_val->goo_type) {
        LLVMTypeRef it = codegen_type_to_llvm(codegen, index_val->goo_type);
        if (it) {
            index_val->llvm_value = LLVMBuildLoad2(codegen->builder, it, index_val->llvm_value, "idx");
            index_val->is_lvalue = 0;
        }
    }

    Type* base_type = base_val->goo_type;
    Type* element_type = NULL;
    LLVMValueRef result = NULL;

    // Map indexing fast-path: lower `m[k]` to goo_map_get_sv, then cast the
    // 8-byte i64 slot back to the declared value type V. On a missing key the
    // runtime returns 0 (V's zero value); comma-ok presence is future work.
    if (base_type && base_type->kind == TYPE_MAP) {
        LLVMValueRef get_fn = LLVMGetNamedFunction(codegen->module, "goo_map_get_sv");
        if (!get_fn) {
            codegen_error(codegen, expr->pos, "goo_map_get_sv missing");
            value_info_free(base_val); value_info_free(index_val);
            return NULL;
        }
        Type* key_type = base_type->data.map.key_type;
        // Box a concrete key into an interface-typed map key BEFORE
        // slot-packing (Task 2) — no-op for every non-interface-keyed map.
        if (!codegen_box_map_key_if_needed(codegen, checker, index_val, key_type, expr->pos)) {
            value_info_free(base_val); value_info_free(index_val);
            return NULL;
        }
        LLVMValueRef kp = codegen_map_key_to_slot(codegen, checker, index_val, key_type);
        LLVMValueRef args[2] = { codegen_map_handle(codegen, base_val), kp };
        LLVMValueRef slot = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(get_fn),
                                           get_fn, args, 2, "map_get");
        Type* val_type = base_type->data.map.value_type;
        result = codegen_map_slot_to_value(codegen, slot, val_type);
        value_info_free(base_val);
        value_info_free(index_val);
        return value_info_new(NULL, result, val_type);
    }

    // Normalize the index to a signed-correct 64-bit offset before any element
    // GEP or bounds check (see codegen_widen_index). Done after the map
    // fast-path, which returned above — map keys are strings, not integers.
    LLVMValueRef idx64 = codegen_widen_index(codegen, index_val);

    // Handle different indexed types
    switch (base_type->kind) {
        case TYPE_ARRAY: {
            element_type = base_type->data.array.element_type;

            // Fix round 4: instance-time enforcement of the const-index
            // upper bound the checker DEFERRED for a comptime-length array
            // (comptime_length flag — see type_check_index_expr's skip).
            // base_type here is the instance's RE-DERIVED type (real
            // length), so a genuinely out-of-range const index at THIS
            // instance is a clean compile failure — named with the
            // instance symbol (symbol_override is installed for the
            // duration of instance stamping) — instead of a runtime
            // bounds panic. Ordinary arrays never carry the flag; their
            // const OOB indices were already rejected at type-check.
            if (base_type->data.array.comptime_length) {
                uint64_t ci;
                if (goo_fold_const_int_ctx(checker, index_expr->index, &ci) &&
                    ci >= (uint64_t)base_type->data.array.length) {
                    codegen_error(codegen, index_expr->index->pos,
                        "array index %llu out of bounds [0:%zu] in comptime instance '%s'",
                        (unsigned long long)ci, base_type->data.array.length,
                        codegen->symbol_override ? codegen->symbol_override : "?");
                    value_info_free(base_val);
                    value_info_free(index_val);
                    return NULL;
                }
            }

            // Bounds-check the read against the fixed length (static N) before
            // the element GEP — arrays previously skipped this (only slices
            // checked), so arr[i] could read past the array.
            LLVMValueRef arr_len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                                (unsigned long long)base_type->data.array.length, 0);
            codegen_emit_bounds_check(codegen, idx64, arr_len, expr);

            // For arrays, generate GEP
            LLVMValueRef indices[] = {
                LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0),  // Array base
                idx64  // Array index
            };
            
            if (base_val->is_lvalue) {
                // Base is a pointer to array
                result = LLVMBuildGEP2(codegen->builder,
                                      codegen_type_to_llvm(codegen, base_type),
                                      base_val->llvm_value, indices, 2, "array_elem");
            } else {
                // Base is array value, need to create alloca
                LLVMValueRef array_alloca = codegen_create_entry_alloca(codegen,
                                                                 codegen_type_to_llvm(codegen, base_type),
                                                                 "array_tmp");
                LLVMBuildStore(codegen->builder, base_val->llvm_value, array_alloca);
                result = LLVMBuildGEP2(codegen->builder,
                                      codegen_type_to_llvm(codegen, base_type),
                                      array_alloca, indices, 2, "array_elem");
            }
            break;
        }
        
        case TYPE_SLICE: {
            element_type = base_type->data.slice.element_type;

            // Slices are structs with { ptr, len, cap }. Extract the data
            // pointer (field 0) and the length (field 1).
            LLVMValueRef slice_ptr;
            LLVMValueRef slice_len;
            if (base_val->is_lvalue) {
                // Load the slice struct
                LLVMValueRef slice_val = LLVMBuildLoad2(codegen->builder,
                                                       codegen_type_to_llvm(codegen, base_type),
                                                       base_val->llvm_value, "slice_load");
                slice_ptr = LLVMBuildExtractValue(codegen->builder, slice_val, 0, "slice_ptr");
                slice_len = LLVMBuildExtractValue(codegen->builder, slice_val, 1, "slice_len");
            } else {
                slice_ptr = LLVMBuildExtractValue(codegen->builder, base_val->llvm_value, 0, "slice_ptr");
                slice_len = LLVMBuildExtractValue(codegen->builder, base_val->llvm_value, 1, "slice_len");
            }

            // P1-6: runtime bounds check before the element GEP. goo_bounds_check
            // panics ("bounds check failed") if index >= length, so out-of-range
            // access aborts instead of reading/writing past the buffer. The
            // comparison lives in the runtime fn, so no IR branching here.
            codegen_emit_bounds_check(codegen, idx64, slice_len, expr);

            // Index into the slice data
            result = LLVMBuildGEP2(codegen->builder,
                                  codegen_type_to_llvm(codegen, element_type),
                                  slice_ptr, &idx64, 1, "slice_elem");
            break;
        }
        
        case TYPE_STRING: {
            // Strings are like slices with byte elements
            element_type = type_checker_get_builtin(checker, TYPE_UINT8);

            // Extract the data pointer AND length from string struct — field
            // 0 is data, field 1 is length (goo_string_t { char* data;
            // size_t length; }), mirroring the TYPE_SLICE arm above.
            LLVMValueRef string_ptr;
            LLVMValueRef string_len;
            if (base_val->is_lvalue) {
                LLVMValueRef string_val = LLVMBuildLoad2(codegen->builder,
                                                        codegen_type_to_llvm(codegen, base_type),
                                                        base_val->llvm_value, "string_load");
                string_ptr = LLVMBuildExtractValue(codegen->builder, string_val, 0, "string_ptr");
                string_len = LLVMBuildExtractValue(codegen->builder, string_val, 1, "string_len");
            } else {
                string_ptr = LLVMBuildExtractValue(codegen->builder, base_val->llvm_value, 0, "string_ptr");
                string_len = LLVMBuildExtractValue(codegen->builder, base_val->llvm_value, 1, "string_len");
            }

            // arc-17 soundness fix: this arm previously had NO bounds check
            // at all (unlike its TYPE_ARRAY/TYPE_SLICE siblings above), so an
            // out-of-range `s[i]` silently read past the string's backing
            // buffer instead of aborting. Same inline check, same place in
            // the pipeline (before the element GEP) as the slice arm.
            codegen_emit_bounds_check(codegen, idx64, string_len, expr);

            // Index into the string data
            result = LLVMBuildGEP2(codegen->builder,
                                  LLVMInt8TypeInContext(codegen->context),
                                  string_ptr, &idx64, 1, "string_char");
            break;
        }
        
        case TYPE_MAP: {
            // Unreachable: the map fast-path at the top of this function
            // handles all TYPE_MAP indexing and returns before the switch.
            codegen_error(codegen, expr->pos, "internal: map index reached switch fallthrough");
            value_info_free(base_val);
            value_info_free(index_val);
            return NULL;
        }
        
        case TYPE_POINTER: {
            // Pointer indexing (pointer arithmetic)
            element_type = base_type->data.pointer.pointee_type;
            
            LLVMValueRef ptr_val = base_val->llvm_value;
            if (base_val->is_lvalue) {
                ptr_val = LLVMBuildLoad2(codegen->builder,
                                       codegen_type_to_llvm(codegen, base_type),
                                       base_val->llvm_value, "ptr_load");
            }
            
            result = LLVMBuildGEP2(codegen->builder,
                                  codegen_type_to_llvm(codegen, element_type),
                                  ptr_val, &idx64, 1, "ptr_elem");
            break;
        }
        
        default:
            codegen_error(codegen, expr->pos, "Type cannot be indexed");
            value_info_free(base_val);
            value_info_free(index_val);
            return NULL;
    }
    
    // Create value info for the result
    ValueInfo* result_val = value_info_new(NULL, result, element_type);
    result_val->is_lvalue = 1;  // Indexing returns an lvalue
    
    value_info_free(base_val);
    value_info_free(index_val);
    
    return result_val;
#endif
}
#if LLVM_AVAILABLE

// One bound of `base[low:high]` as an i64, or NULL on an error. A bound follows
// the same rule as a plain index: an unsigned type is zero-extended. Extending
// every bound with its sign made `b[:x]` panic for a uint8 of 128 or more.
static LLVMValueRef slice_bound_i64(CodeGenerator* codegen, TypeChecker* checker,
                                    ASTNode* bound) {
    ValueInfo* val = codegen_generate_expression(codegen, checker, bound);
    if (!val) return NULL;
    // A struct field (`b[s.lo:]`) is an address here: load it before widening.
    if (val->is_lvalue && val->goo_type) {
        LLVMTypeRef ty = codegen_type_to_llvm(codegen, val->goo_type);
        if (ty) {
            val->llvm_value = LLVMBuildLoad2(codegen->builder, ty, val->llvm_value, "bound");
            val->is_lvalue = 0;
        }
    }
    LLVMValueRef wide = codegen_widen_index(codegen, val);
    value_info_free(val);
    return wide;
}

// The storage that a slice expression divides, in the terms of its result.
typedef struct {
    LLVMValueRef data;
    LLVMValueRef len;
    LLVMValueRef cap;  // NULL for a string, which has no capacity
    Type* result;      // the type of the slice expression
} SliceSource;

// Reads the header of a string or a slice. A pointer to an array has no header: its
// length and its capacity are the length of the array.
static SliceSource slice_source(CodeGenerator* codegen, const ValueInfo* base) {
    LLVMTypeRef base_llvm = codegen_type_to_llvm(codegen, base->goo_type);
    LLVMValueRef value = base->llvm_value;
    if (base->is_lvalue) {
        value = LLVMBuildLoad2(codegen->builder, base_llvm, value, "slice_base_load");
    }
    if (base->goo_type->kind == TYPE_POINTER) {
        const Type* array = base->goo_type->data.pointer.pointee_type;
        GOO_ASSERT(array->kind == TYPE_ARRAY);
        LLVMValueRef length = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                           (unsigned long long)array->data.array.length, 0);
        return (SliceSource){value, length, length, type_slice(array->data.array.element_type)};
    }
    SliceSource source = {.result = base->goo_type};
    source.data = LLVMBuildExtractValue(codegen->builder, value, 0, "base_data");
    source.len = LLVMBuildExtractValue(codegen->builder, value, 1, "base_len");
    if (base->goo_type->kind != TYPE_STRING) {
        source.cap = LLVMBuildExtractValue(codegen->builder, value, 2, "old_cap");
    }
    return source;
}
#endif

// F5: `base[low:high]` slice/substring. Produces a fresh header value that
// shares the base's backing storage — no copy:
//   string    -> goo_string { data+low,       high-low }
//   slice     -> goo_slice  { data+low*esize, high-low, cap-low }
//   *[N]T     -> goo_slice  { data+low*esize, high-low, N-low }
// The checker gives a slice of an array `a` the base `&a`.
// The element GEP scales `low` by the element size for slices (i8 for
// strings). Bounds are widened to i64 to match the size_t header fields.
// Bounds-checked via goo_slice_bounds_check before the new header is built:
// 0 <= low <= high <= max, where max is cap(base) for a slice (high may
// exceed len but not cap) and len(base) for a string (no cap field).
ValueInfo* codegen_generate_slice_index_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_SLICE_INDEX_EXPR) return NULL;

    SliceIndexExprNode* sl = (SliceIndexExprNode*)expr;

    ValueInfo* base_val = codegen_generate_expression(codegen, checker, sl->expr);
    if (!base_val) {
        codegen_error(codegen, expr->pos, "Failed to generate slice base");
        return NULL;
    }
    const bool base_is_pointer = (base_val->goo_type->kind == TYPE_POINTER);
    const SliceSource source = slice_source(codegen, base_val);
    Type* base_type = source.result;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef struct_ty = codegen_type_to_llvm(codegen, base_type);

    // Bounds, widened to i64. An omitted low defaults to 0; an omitted high to
    // the length (open-ended slices `s[low:]`, `s[:high]`, `s[:]`).
    LLVMValueRef low64 = LLVMConstInt(i64, 0, 0);
    LLVMValueRef high64 = source.len;
    if (sl->low) {
        low64 = slice_bound_i64(codegen, checker, sl->low);
    }
    if (low64 && sl->high) {
        high64 = slice_bound_i64(codegen, checker, sl->high);
    }
    if (!low64 || !high64) {
        value_info_free(base_val);
        return NULL;
    }

    // Go evaluates the bounds before it reads through a nil pointer.
    if (base_is_pointer) { codegen_emit_nil_check(codegen, source.data, expr); }

    LLVMValueRef data_ptr = source.data;
    LLVMValueRef new_len = LLVMBuildSub(codegen->builder, high64, low64, "new_len");
    LLVMValueRef result = LLVMGetUndef(struct_ty);

    // MAX for the bounds check: cap(base) for a slice (high may run up to
    // cap, past len — that's what lets a reslice recover previously-truncated
    // capacity), len(base) for a string (strings have no cap field at all).
    LLVMValueRef max64 = source.cap ? source.cap : source.len;
    // arc-17: same inline-compare-and-branch treatment as
    // codegen_emit_bounds_check (element_access.c), specialized to the three-way OR'd
    // slice-bounds test (low < 0 || high < low || high > max) instead of a
    // single unsigned compare — see that function's comment for the
    // rationale (opaque call into a prebuilt archive blocks optimization
    // regardless of attributes; inlining the compare does not).
    {
        LLVMValueRef sbc_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_bounds_fail");
        if (sbc_fn) {
            LLVMValueRef zero64 = LLVMConstInt(i64, 0, 0);
            LLVMValueRef low_neg = LLVMBuildICmp(codegen->builder, LLVMIntSLT, low64, zero64, "sbc_low_neg");
            LLVMValueRef high_lt_low = LLVMBuildICmp(codegen->builder, LLVMIntSLT, high64, low64, "sbc_high_lt_low");
            LLVMValueRef high_gt_max = LLVMBuildICmp(codegen->builder, LLVMIntSGT, high64, max64, "sbc_high_gt_max");
            LLVMValueRef or1 = LLVMBuildOr(codegen->builder, low_neg, high_lt_low, "sbc_or1");
            LLVMValueRef cond = LLVMBuildOr(codegen->builder, or1, high_gt_max, "sbc_cond");

            LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
            LLVMBasicBlockRef fail_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "slice_bounds_fail");
            LLVMBasicBlockRef cont_bb = LLVMAppendBasicBlockInContext(codegen->context, cur_fn, "slice_bounds_ok");
            LLVMBuildCondBr(codegen->builder, cond, fail_bb, cont_bb);

            LLVMPositionBuilderAtEnd(codegen->builder, fail_bb);
            LLVMValueRef file = LLVMBuildGlobalStringPtr(codegen->builder,
                expr->pos.filename ? expr->pos.filename : "<input>", "sbc_file");
            LLVMValueRef line = LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                                             (unsigned long long)expr->pos.line, 0);
            LLVMValueRef bc_args[5] = { low64, high64, max64, file, line };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(sbc_fn), sbc_fn, bc_args, 5, "");
            LLVMBuildUnreachable(codegen->builder);

            LLVMPositionBuilderAtEnd(codegen->builder, cont_bb);
        }
        // no symbol: bounds unguarded (best-effort), matching codegen_emit_bounds_check
    }

    if (base_type->kind == TYPE_STRING) {
        // Byte-addressed: new_data = data_ptr + low.
        LLVMValueRef new_data = LLVMBuildGEP2(codegen->builder,
                                              LLVMInt8TypeInContext(codegen->context),
                                              data_ptr, &low64, 1, "sub_data");
        result = LLVMBuildInsertValue(codegen->builder, result, new_data, 0, "str_data");
        result = LLVMBuildInsertValue(codegen->builder, result, new_len, 1, "str_len");
    } else {
        // TYPE_SLICE: element-scaled GEP; cap shrinks by low.
        Type* elem = base_type->data.slice.element_type;
        LLVMTypeRef elem_ty = codegen_type_to_llvm(codegen, elem);
        LLVMValueRef new_data = LLVMBuildGEP2(codegen->builder, elem_ty,
                                              data_ptr, &low64, 1, "resl_data");
        LLVMValueRef new_cap = LLVMBuildSub(codegen->builder, source.cap, low64, "new_cap");
        result = LLVMBuildInsertValue(codegen->builder, result, new_data, 0, "sl_data");
        result = LLVMBuildInsertValue(codegen->builder, result, new_len, 1, "sl_len");
        result = LLVMBuildInsertValue(codegen->builder, result, new_cap, 2, "sl_cap");
    }

    ValueInfo* out = value_info_new(NULL, result, base_type);
    out->is_lvalue = 0;  // a fresh header value (rvalue)
    value_info_free(base_val);
    return out;
#endif
}
