// Lowers a composite literal: a struct, a variant of an enum, a slice or an array.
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

// codegen_build_struct_value builds an aggregate LLVMValueRef for a struct
// literal, inserting each field into the zero struct value via InsertValue.
// Extracted from codegen_generate_struct_lit so both the plain struct path
// and the enum-variant payload path can reuse it (DRY).
// Returns the aggregate on success, NULL on error.
static LLVMValueRef codegen_build_struct_value(CodeGenerator* codegen, TypeChecker* checker,
                                               StructLiteralNode* lit, Type* struct_type) {
    LLVMTypeRef llvm_struct = codegen_type_to_llvm(codegen, struct_type);
    if (!llvm_struct) return NULL;

    StructField* fields = struct_type->data.struct_type.fields;
    size_t decl_count = struct_type->data.struct_type.field_count;

    LLVMValueRef agg = LLVMConstNull(llvm_struct);
    size_t i = 0;
    for (ASTNode* v = lit->field_values; v; v = v->next, i++) {
        // Declared index: positional inits map 1:1; keyed inits resolve
        // by name (type check already guaranteed the name exists).
        size_t field_index = i;
        if (lit->is_keyed) {
            for (field_index = 0; field_index < decl_count; field_index++) {
                if (fields[field_index].name &&
                    strcmp(fields[field_index].name, lit->field_names[i]) == 0) break;
            }
            if (field_index == decl_count) {
                codegen_error(codegen, v->pos, "Field '%s' not found in struct '%s'",
                              lit->field_names[i], lit->type_name);
                return NULL;
            }
        }

        Type* field_type = fields[field_index].type;

        // P2-4: a `?T` field initialized with the nil literal builds the field's
        // null-nullable directly, mirroring the call-arg nullable path. Without
        // this the raw nil would be InsertValue'd into the {i1,T} slot.
        // P2.2 option A widened this to also cover a BARE (non-?T) pointer/
        // slice/map/channel/function field (e.g. `Node{next: nil}` with
        // `next *Node`): without the widened gate, the fallthrough
        // codegen_generate_expression call below would evaluate nil with no
        // expected-type context and, for a slice/function field, build a
        // scalar null pointer where an InsertValue expects an aggregate —
        // an LLVM verifier failure, not just a wrong value.
        if (field_type &&
            (field_type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(field_type)) &&
            v->type == AST_LITERAL &&
            ((LiteralNode*)v)->literal_type == TOKEN_NIL) {
            ValueInfo* nil_val = codegen_generate_null_literal(codegen, checker, field_type);
            if (!nil_val) {
                codegen_error(codegen, v->pos, "Failed to generate nil struct literal field");
                return NULL;
            }
            agg = LLVMBuildInsertValue(codegen->builder, agg, nil_val->llvm_value,
                                       (unsigned)field_index,
                                       fields[field_index].name ? fields[field_index].name : "field");
            value_info_free(nil_val);
            continue;
        }

        ValueInfo* val = codegen_generate_expression(codegen, checker, v);
        if (!val) {
            codegen_error(codegen, v->pos, "Failed to generate struct literal field");
            return NULL;
        }
        // Selector/index lvalues carry the field address — load the value.
        // A NULL lowering here must fail loudly: skipping the load would
        // InsertValue the address instead of the field value.
        if (val->is_lvalue && val->goo_type) {
            LLVMTypeRef vt = codegen_type_to_llvm(codegen, val->goo_type);
            if (!vt) {
                codegen_error(codegen, v->pos,
                              "Failed to lower type of struct literal field value");
                value_info_free(val);
                return NULL;
            }
            val->llvm_value = LLVMBuildLoad2(codegen->builder, vt, val->llvm_value, "fieldval");
            val->is_lvalue = 0;
        }

        // P2-4: auto-wrap a bare `T` value into a `?T` field's {i1,T} struct.
        // A value that is already nullable (e.g. another `?int`) is left as-is.
        // After wrapping, the integer-width block below is a no-op (the value is
        // now an aggregate, not an integer).
        if (field_type && field_type->kind == TYPE_NULLABLE &&
            val->goo_type && val->goo_type->kind != TYPE_NULLABLE) {
            val->llvm_value = codegen_create_nullable_with_value(
                codegen, field_type, val->llvm_value, val->goo_type);
            if (!val->llvm_value) {
                value_info_free(val);
                return NULL;
            }
            val->goo_type = field_type;
        }

        // Box a concrete implementer into an interface-typed field's
        // {vtable, data} value (mirrors the nullable wrap above and the
        // assignment/call-arg boxing), or convert another interface type.
        if (codegen_needs_interface_box(codegen, field_type, val->goo_type)) {
            LLVMValueRef boxed = codegen_interface_box(codegen, checker, field_type,
                                                       val->goo_type, val->llvm_value, v->pos);
            if (!boxed) {
                codegen_error(codegen, v->pos,
                              "failed to box value into interface field");
                value_info_free(val);
                return NULL;
            }
            val->llvm_value = boxed;
            val->goo_type = field_type;
        }
        // Widen or narrow the field value to match the declared LLVM field
        // type before InsertValue.  Without this, an i32 integer literal (the
        // compiler's default width) stored into an int64 struct field produces
        // an "insertvalue operand type mismatch" that fails `opt --passes=verify`.
        // Mirrors M4's fix in codegen_create_nullable_with_value.  Gate to
        // integer-kind mismatches only; structs and matching widths are
        // untouched.  Goo integers are signed, so widening uses SExt.
        {
            LLVMTypeRef expected_ty = LLVMStructGetTypeAtIndex(llvm_struct, (unsigned)field_index);
            LLVMTypeRef actual_ty   = LLVMTypeOf(val->llvm_value);
            if (LLVMGetTypeKind(actual_ty)   == LLVMIntegerTypeKind &&
                LLVMGetTypeKind(expected_ty) == LLVMIntegerTypeKind) {
                unsigned from_bits = LLVMGetIntTypeWidth(actual_ty);
                unsigned to_bits   = LLVMGetIntTypeWidth(expected_ty);
                if (from_bits < to_bits)
                    val->llvm_value = LLVMBuildSExt(codegen->builder, val->llvm_value,
                                                    expected_ty, "field_sext");
                else if (from_bits > to_bits)
                    val->llvm_value = LLVMBuildTrunc(codegen->builder, val->llvm_value,
                                                     expected_ty, "field_trunc");
            }
        }
        agg = LLVMBuildInsertValue(codegen->builder, agg, val->llvm_value,
                                   (unsigned)field_index,
                                   fields[field_index].name ? fields[field_index].name : "field");
        value_info_free(val);
    }

    return agg;
}
#if LLVM_AVAILABLE

// `Point{x: 3, y: 4}` / `Point{3, 4}` — build the struct value as an
// rvalue aggregate: start from the zero value (so omitted keyed fields
// get Go zero-value semantics for free, matching the zero-initializing
// alloca `var p Point` already gets) and InsertValue each provided
// field at its declared index. Selector codegen already handles rvalue
// struct bases by spilling to a temporary alloca.
//
// Also handles enum variant construction: `Circle{radius: 5}` when the
// Forward declaration: defined after codegen_generate_slice_lit, used here
// for named-slice composite literal lowering (TYPE_SLICE via struct literal),
// and (Task 2) from call_codegen.c for variadic call-site arg packing — see
// its non-static prototype in codegen.h.
ValueInfo* codegen_build_slice_from_elems(CodeGenerator* codegen,
                                           TypeChecker* checker,
                                           ASTNode* first_elem,
                                           Type* slice_type,
                                           Position pos);
#endif

// declared type is a TYPE_ENUM. Builds the payload aggregate against the
// variant's payload TYPE_STRUCT, then stores {tag, payload} through a
// stack alloca and loads the whole enum value.
ValueInfo* codegen_generate_struct_lit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_STRUCT_LITERAL) return NULL;

    StructLiteralNode* lit = (StructLiteralNode*)expr;
    Type* struct_type = expr->node_type;
    if (!struct_type) {
        codegen_error(codegen, expr->pos,
                      "Struct literal '%s' missing type info from type check",
                      lit->type_name);
        return NULL;
    }

    // Enum variant construction: `Circle{radius: 5}` where the declared type
    // is a TYPE_ENUM. Find the matching variant, build its payload, then
    // write {tag, payload} into an alloca and load the resulting enum value.
    if (struct_type->kind == TYPE_ENUM) {
        EnumVariant* variant = NULL;
        for (size_t i = 0; i < struct_type->data.enum_type.variant_count; i++) {
            if (strcmp(struct_type->data.enum_type.variants[i].name, lit->type_name) == 0) {
                variant = &struct_type->data.enum_type.variants[i];
                break;
            }
        }
        if (!variant) {
            codegen_error(codegen, expr->pos, "No variant '%s' in enum", lit->type_name);
            return NULL;
        }

        LLVMTypeRef enum_ty = codegen_type_to_llvm(codegen, struct_type);
        LLVMTypeRef payload_ty = codegen_type_to_llvm(codegen, variant->payload);
        if (!enum_ty || !payload_ty) {
            codegen_error(codegen, expr->pos,
                          "Failed to lower enum or payload type for variant '%s'",
                          lit->type_name);
            return NULL;
        }

        // Build the payload aggregate via the shared helper.
        LLVMValueRef payload_val =
            codegen_build_struct_value(codegen, checker, lit, variant->payload);
        if (!payload_val) return NULL;

        // alloca the whole enum; store tag into field 0; bitcast field-1
        // slot to payload-struct-pointer; store payload; load the enum.
        LLVMValueRef tmp = codegen_create_entry_alloca(codegen, enum_ty, "enum_tmp");
        LLVMValueRef tag_ptr =
            LLVMBuildStructGEP2(codegen->builder, enum_ty, tmp, 0, "tag_ptr");
        LLVMBuildStore(codegen->builder,
            LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                         (unsigned long long)variant->tag, 0),
            tag_ptr);
        LLVMValueRef pslot =
            LLVMBuildStructGEP2(codegen->builder, enum_ty, tmp, 1, "payload_slot");
        LLVMValueRef pcast =
            LLVMBuildBitCast(codegen->builder, pslot,
                             LLVMPointerType(payload_ty, 0), "payload_cast");
        LLVMBuildStore(codegen->builder, payload_val, pcast);
        LLVMValueRef loaded =
            LLVMBuildLoad2(codegen->builder, enum_ty, tmp, "enum_val");
        return value_info_new(NULL, loaded, struct_type);
    }

    // Named slice composite literal: `type IntSlice []int; IntSlice{3, 1, 2}`
    // field_values holds the elements (parallel to StructLiteralNode->field_names
    // but without names for positional form). Lower via the shared slice helper.
    if (struct_type->kind == TYPE_SLICE) {
        return codegen_build_slice_from_elems(codegen, checker,
                                              lit->field_values, struct_type, expr->pos);
    }

    if (struct_type->kind != TYPE_STRUCT) {
        codegen_error(codegen, expr->pos,
                      "Struct literal '%s' missing type info from type check",
                      lit->type_name);
        return NULL;
    }

    LLVMTypeRef llvm_struct = codegen_type_to_llvm(codegen, struct_type);
    if (!llvm_struct) {
        codegen_error(codegen, expr->pos,
                      "Failed to lower struct type '%s'", lit->type_name);
        return NULL;
    }

    LLVMValueRef agg = codegen_build_struct_value(codegen, checker, lit, struct_type);
    if (!agg) return NULL;

    return value_info_new(NULL, agg, struct_type);
#endif
}

// Coerce a slice-literal element value to the declared element LLVM type
// before it is stored into the backing array. Mirrors the struct-literal field
// coercion: int->int widens with SExt or ZExt / narrows with Trunc, int->float
// uses SIToFP or UIToFP, float->float uses FPExt/FPTrunc. Matching widths and
// other kinds (bool, string) pass through unchanged. This is what lets the
// general []T{} case lower (int64/uint/float32/float64), not just the
// natural-width i32/string forms.
//
// Widening MUST follow the SOURCE type's signedness, not an assumed-signed
// default: a non-constant unsigned element (`x := uint8(200); []int64{x}`)
// zero-extends, not sign-extends — SExt on 200 (0xC8) would sign-bit-smear
// it into -56. Same rule as the var-decl initializer rebuild
// (function_codegen.c) and the constant-rebuild fixes in this file (the
// array fast-path and the slice collection-loop constant normalization
// above) — this completes the signedness family for the builder element
// path, where the caller passes src_signed from the still-live source
// ValueInfo/flag (see codegen_build_slice_from_elems's elem_signed[] and
// codegen_generate_array_lit's ev->goo_type).
//
// This is a thin wrapper (keeps the static signature callers already use)
// around the shared codegen_coerce_to_type helper in codegen.c, which is the
// single home for this rule now that six call sites needed the identical
// int/float arms.
static LLVMValueRef slice_coerce_elem(CodeGenerator* codegen, LLVMValueRef v, LLVMTypeRef to, int src_signed) {
    return codegen_coerce_to_type(codegen, v, src_signed, to);
}

// Emit a private global holding an ARC-HEADERED copy of `arr_const`, for a
// slice literal at package scope, and return a constant pointer to its PAYLOAD,
// so the header sits at `payload - GOO_OBJ_HEADER_SIZE` exactly as goo_alloc
// gives every heap object.
//
// THE HEADER IS WHY THIS IS NOT JUST LLVMAddGlobal(arr_type). goo_retain and
// goo_release_with read the 16 bytes at `ptr - 16`. A bare constant array in
// .rodata has no such bytes, so those reads land on whatever symbol the linker
// happened to place before it, and a count that is not GOO_RC_IMMORTAL makes
// the runtime write to read-only memory.
//
// codegen_const_string_value already solves this identical problem this
// identical way for a string literal. Doing the same here keeps the runtime's
// rule single: EVERY pointer it is handed is either headerless-by-sentinel
// (NULL, goo_zerobase), arena-excluded by static proof, or carries a real
// header. The alternative — widening the runtime guard — would trade that one
// rule for a per-pointer-kind special case, and would still be reading
// unrelated memory to make the decision.
//
// THE GLOBAL IS WRITABLE. The elements of `var a = []int{1, 2, 3}` are
// variables: `a[0] = 9`, a sort of `a` and an append within the capacity all
// store through this pointer. Marked constant, it landed in .rodata and each
// of those stores was a SIGSEGV (#592). For the same reason this must never
// back a literal INSIDE a function, where each evaluation is a new slice.
static LLVMValueRef slice_lit_global_backing(CodeGenerator* codegen,
                                             LLVMTypeRef arr_type,
                                             LLVMValueRef arr_const) {
    LLVMTypeRef i64_type = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef hdr_type = LLVMArrayType(i64_type, 2);   // matches GooObjHeader
    LLVMValueRef hdr_words[2] = {
        LLVMConstInt(i64_type, GOO_RC_IMMORTAL, 0),      // rc
        LLVMConstInt(i64_type, 0, 0),                    // reserved
    };
    LLVMValueRef hdr = LLVMConstArray(i64_type, hdr_words, 2);

    LLVMTypeRef obj_fields[2] = { hdr_type, arr_type };
    LLVMTypeRef obj_type = LLVMStructTypeInContext(codegen->context, obj_fields, 2,
                                                   /*packed=*/0);
    LLVMValueRef obj_init_fields[2] = { hdr, arr_const };
    LLVMValueRef obj_init = LLVMConstStructInContext(codegen->context, obj_init_fields,
                                                     2, /*packed=*/0);

    LLVMValueRef obj = LLVMAddGlobal(codegen->module, obj_type, "slice_lit");
    LLVMSetInitializer(obj, obj_init);
    LLVMSetLinkage(obj, LLVMPrivateLinkage);
    // The payload must keep the alignment goo_alloc's does, and `payload - 16`
    // must be an aligned 8-byte read for the atomic load of rc.
    LLVMSetAlignment(obj, (unsigned)GOO_OBJ_HEADER_SIZE);

    LLVMTypeRef i32ty = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef idx[2] = { LLVMConstInt(i32ty, 0, 0), LLVMConstInt(i32ty, 1, 0) };
    return LLVMConstInBoundsGEP2(obj_type, obj, idx, 2);
}
#if LLVM_AVAILABLE

// Shared core: build a slice struct { ptr, i64 len, i64 cap } from a
// next-chained ASTNode* element list and a resolved TYPE_SLICE type.
// Called by both codegen_generate_slice_lit (with SliceLitNode->elements)
// and codegen_generate_struct_lit (with StructLiteralNode->field_values)
// so the two surface forms share a single lowering path (DRY).
static ValueInfo* codegen_build_slice_from_elems_site(CodeGenerator* codegen,
                                                      TypeChecker* checker,
                                                      ASTNode* first_elem,
                                                      Type* slice_type,
                                                      Position pos,
                                                      const ASTNode* alloc_site) {
    Type* elem_type = slice_type->data.slice.element_type;
    LLVMTypeRef llvm_elem = codegen_type_to_llvm(codegen, elem_type);
    if (!llvm_elem) {
        codegen_error(codegen, pos, "Cannot lower slice element type");
        return NULL;
    }

    size_t count = 0;
    for (ASTNode* e = first_elem; e; e = e->next) count++;

    int elem_is_nullable = (elem_type && elem_type->kind == TYPE_NULLABLE);
    // P2.2 option A: a bare (non-?T) pointer/slice/map/channel/function
    // element also needs the expected-type-aware nil intercept below (e.g.
    // `[]*Node{a, nil, b}`) — kept as a SEPARATE flag from elem_is_nullable
    // (used below for the ?T-specific auto-wrap of a non-nil element, which
    // must NOT fire for these bare kinds).
    int elem_is_nilable_bare = type_is_nilable_ref_kind(elem_type);

    LLVMValueRef* elem_vals = count ? calloc(count, sizeof(LLVMValueRef)) : NULL;
    // Per-element source signedness, captured at collection time (this loop is
    // the only place the source type — v->goo_type — is still in scope; it is
    // freed via value_info_free(v) before the builder coercion loop below
    // runs). Consumed by slice_coerce_elem via the :1065-ish call so a
    // non-constant unsigned element (uint8 200) zero-extends instead of
    // sign-extending into a negative value. See slice_coerce_elem's comment.
    int* elem_signed = count ? calloc(count, sizeof(int)) : NULL;
    if (count && (!elem_vals || !elem_signed)) {
        free(elem_vals);
        free(elem_signed);
        return NULL;
    }
    size_t idx = 0;
    for (ASTNode* e = first_elem; e; e = e->next, idx++) {
        if ((elem_is_nullable || elem_is_nilable_bare) && e->type == AST_LITERAL &&
            ((LiteralNode*)e)->literal_type == TOKEN_NIL) {
            ValueInfo* nil_val = codegen_generate_null_literal(codegen, checker, elem_type);
            if (!nil_val) { free(elem_vals); free(elem_signed); return NULL; }
            elem_vals[idx] = nil_val->llvm_value;
            value_info_free(nil_val);
            continue;
        }

        ValueInfo* v = codegen_generate_expression(codegen, checker, e);
        if (!v) { free(elem_vals); free(elem_signed); return NULL; }

        if (elem_is_nullable && v->goo_type && v->goo_type->kind != TYPE_NULLABLE) {
            if (v->is_lvalue) {
                LLVMTypeRef vt = codegen_type_to_llvm(codegen, v->goo_type);
                if (vt) {
                    v->llvm_value = LLVMBuildLoad2(codegen->builder, vt, v->llvm_value, "elemld");
                    v->is_lvalue = 0;
                }
            }
            v->llvm_value = codegen_create_nullable_with_value(
                codegen, elem_type, v->llvm_value, v->goo_type);
        }

        if (codegen_needs_interface_box(codegen, elem_type, v->goo_type)) {
            if (v->is_lvalue) {
                LLVMTypeRef vt = codegen_type_to_llvm(codegen, v->goo_type);
                if (vt) {
                    v->llvm_value = LLVMBuildLoad2(codegen->builder, vt, v->llvm_value, "elemld");
                    v->is_lvalue = 0;
                }
            }
            LLVMValueRef boxed = codegen_interface_box(codegen, checker, elem_type,
                                                       v->goo_type, v->llvm_value, e->pos);
            if (!boxed) {
                codegen_error(codegen, e->pos,
                              "failed to box value into interface slice element");
                value_info_free(v);
                free(elem_vals);
                free(elem_signed);
                return NULL;
            }
            v->llvm_value = boxed;
        }

        // Load a scalar lvalue element (e.g. `xs[0]`, a slice/array index)
        // before use. The nullable/interface branches above already load
        // internally when THEY fire; this is the general fallthrough for a
        // plain element that used to fall straight through to the
        // elem_vals[idx] assignment below with its address still in
        // llvm_value — `[]int{xs[0], xs[1]}` silently packed each element's
        // storage ADDRESS instead of its value (a pointer bit pattern
        // reinterpreted as an int). Task 2 (variadic call-site packing)
        // reuses this helper for `sum(nums[0], nums[1])`-style trailing
        // args, which is what surfaced this — but the bug already existed
        // for ordinary slice literals. Mirrors the identical general-
        // fallback load in call_codegen.c's user-call argument loop.
        if (v->is_lvalue && v->goo_type) {
            LLVMTypeRef vt = codegen_type_to_llvm(codegen, v->goo_type);
            if (vt) {
                v->llvm_value = LLVMBuildLoad2(codegen->builder, vt, v->llvm_value, "elemld");
                v->is_lvalue = 0;
            }
        }

        if (v->llvm_value && LLVMIsConstant(v->llvm_value) && !v->is_lvalue &&
            LLVMGetTypeKind(LLVMTypeOf(v->llvm_value)) == LLVMIntegerTypeKind &&
            LLVMGetTypeKind(llvm_elem) == LLVMIntegerTypeKind &&
            LLVMTypeOf(v->llvm_value) != llvm_elem) {
            // Normalize constant-int elements to the slice's element width
            // here, at collection time — this is the only place the source
            // type (v->goo_type) is still in scope. The global path's late
            // rebuild below runs after this loop on bare LLVMValueRefs with
            // no source type available. Extraction must follow the SOURCE
            // type's signedness (see the array fast-path rebuild / the
            // var-decl rebuild in function_codegen.c): zero-extracting a
            // signed-negative narrow constant loses the sign (int32 -5 became
            // 4294967291 — the signed flag on LLVMConstInt does not re-extend
            // an already-widened raw value).
            int src_signed = v->goo_type ? type_is_signed(v->goo_type)
                                          : type_is_signed(elem_type);
            unsigned long long raw = src_signed
                ? (unsigned long long)LLVMConstIntGetSExtValue(v->llvm_value)
                : LLVMConstIntGetZExtValue(v->llvm_value);
            v->llvm_value = LLVMConstInt(llvm_elem, raw, src_signed);
        } else if (v->llvm_value && LLVMIsConstant(v->llvm_value) && !v->is_lvalue) {
            // Float counterpart of the int-constant normalization above:
            // `[]float32{1.5}` — the untyped literal folds to a double
            // constant, which must be rebuilt at the element's width before
            // reaching the global fast path or the builder store below.
            // Without this, `var gs = []float32{1.5}` puts an 8-byte double
            // constant into the private backing global's 4-byte float slots
            // (a constant-initializer type mismatch caught by the LLVM 22
            // module verifier: "Global variable initializer type does not
            // match global variable type!").
            LLVMTypeKind vk = LLVMGetTypeKind(LLVMTypeOf(v->llvm_value));
            LLVMTypeKind ek = LLVMGetTypeKind(llvm_elem);
            int v_is_fp = (vk == LLVMFloatTypeKind || vk == LLVMDoubleTypeKind);
            int e_is_fp = (ek == LLVMFloatTypeKind || ek == LLVMDoubleTypeKind);
            if (v_is_fp && e_is_fp && LLVMTypeOf(v->llvm_value) != llvm_elem) {
                LLVMBool loses_info;
                double d = LLVMConstRealGetDouble(v->llvm_value, &loses_info);
                v->llvm_value = LLVMConstReal(llvm_elem, d);
            } else if (vk == LLVMIntegerTypeKind && e_is_fp) {
                // Int-constant element into a float slice: `[]float64{1, 2.5}`
                // — the untyped `1` folds to an i64 constant, which neither
                // the int->int arm above (element isn't integer kind) nor the
                // FP->FP case catches, so it silently landed as an integer
                // bit pattern in the float slot (gm[0] == 1.0 was false).
                // Same rule as the var-decl global int->FP rebuild in
                // function_codegen.c: extract by SOURCE signedness, route
                // unsigned through unsigned long long so a large value's top
                // bit isn't reinterpreted as a sign, rebuild via ConstReal.
                int src_signed = v->goo_type ? type_is_signed(v->goo_type) : 1;
                double d = src_signed
                    ? (double)LLVMConstIntGetSExtValue(v->llvm_value)
                    : (double)(unsigned long long)LLVMConstIntGetZExtValue(v->llvm_value);
                v->llvm_value = LLVMConstReal(llvm_elem, d);
            }
        }

        elem_vals[idx] = v->llvm_value;
        elem_signed[idx] = v->goo_type ? type_is_signed(v->goo_type) : 1;
        value_info_free(v);
    }

    LLVMTypeRef arr_type = LLVMArrayType(llvm_elem, count);

    // Global scope (package-level `var s = []T{...}`): there is no active
    // builder insertion point (codegen->current_function is NULL), so every
    // builder call below would dereference an unpositioned builder and crash
    // (this was a segfault on `var n = []int{...}`). Instead produce a fully
    // CONSTANT slice value — a { ptr, len, cap } struct whose ptr field points
    // at a private constant global backing array. Mirrors the array-literal
    // const fast path. Elements must be LLVM constants at global scope.
    if (codegen->current_function == NULL) {
        for (size_t i = 0; i < count; i++) {
            if (!elem_vals[i] || !LLVMIsConstant(elem_vals[i])) {
                free(elem_vals);
                free(elem_signed);
                codegen_error(codegen, pos,
                    "global slice literal requires constant elements");
                return NULL;
            }
            // Integer- and float-constant elements are already normalized to
            // llvm_elem's width (integers with correct SOURCE-signedness
            // extraction) by the collection loop above, where v->goo_type was
            // still in scope. No rebuild needed here — redoing the integer
            // case from a bare LLVMValueRef with no source type would have to
            // guess signedness from the (possibly wider) DESTINATION type and
            // could re-mangle an already-corrected value.
        }
        LLVMValueRef backing;
        if (count > 0) {
            LLVMValueRef arr_const = LLVMConstArray(llvm_elem, elem_vals, (unsigned)count);
            backing = slice_lit_global_backing(codegen, arr_type, arr_const);
        } else {
            // Empty slice literal: Go's `[]T{}` is empty-but-non-nil (len 0,
            // but the backing pointer must NOT compare == nil — see the
            // slice==nil lowering in expression_codegen.c). This global/
            // const-scope path builds an LLVM constant directly and never
            // calls goo_alloc, so it can't pick up goo_alloc(0)'s zero-size
            // sentinel the way the local-scope path below does. Instead
            // reference that SAME sentinel directly as an external symbol
            // (defined once, in runtime.c) so every zero-size allocation —
            // literal or runtime — shares one non-nil, never-written,
            // never-freed byte. Under LLVM's opaque pointers the declared
            // pointee type (i8) is irrelevant — every pointer value has the
            // single generic `ptr` type, so this needs no cast to line up
            // with the slice struct's ptr field.
            LLVMTypeRef i8ty = LLVMInt8TypeInContext(codegen->context);
            LLVMValueRef zerobase = LLVMGetNamedGlobal(codegen->module, "goo_zerobase");
            if (!zerobase) {
                zerobase = LLVMAddGlobal(codegen->module, i8ty, "goo_zerobase");
                LLVMSetLinkage(zerobase, LLVMExternalLinkage);
            }
            backing = zerobase;
        }
        free(elem_vals);
        free(elem_signed);
        LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, slice_type);
        LLVMValueRef len_c = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), count, 0);
        LLVMValueRef fields[3] = { backing, len_c, len_c };
        LLVMValueRef slice_const = LLVMConstNamedStruct(slice_llvm, fields, 3);
        return value_info_new(NULL, slice_const, slice_type);
    }

    LLVMValueRef size = LLVMSizeOf(arr_type);
    LLVMValueRef data_ptr = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, alloc_site);
    LLVMTypeRef i32ty = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef zero = LLVMConstInt(i32ty, 0, 0);
    for (size_t i = 0; i < count; i++) {
        LLVMValueRef indices[2] = { zero, LLVMConstInt(i32ty, i, 0) };
        LLVMValueRef ep = LLVMBuildGEP2(codegen->builder, arr_type, data_ptr,
                                        indices, 2, "slice_elem");
        elem_vals[i] = slice_coerce_elem(codegen, elem_vals[i], llvm_elem, elem_signed[i]);
        LLVMBuildStore(codegen->builder, elem_vals[i], ep);
    }
    free(elem_vals);
    free(elem_signed);

    LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, slice_type);
    LLVMValueRef slice_val = LLVMGetUndef(slice_llvm);
    slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, data_ptr, 0, "slice_ptr");
    LLVMValueRef len_val = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), count, 0);
    slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, len_val, 1, "slice_len");
    slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, len_val, 2, "slice_cap");

    return value_info_new(NULL, slice_val, slice_type);
}

ValueInfo* codegen_build_slice_from_elems(CodeGenerator* codegen,
                                           TypeChecker* checker,
                                           ASTNode* first_elem,
                                           Type* slice_type,
                                           Position pos) {
    return codegen_build_slice_from_elems_site(codegen, checker, first_elem, slice_type, pos, NULL);
}
#endif

// codegen_generate_slice_lit lowers a slice literal to a slice struct
// { ptr, i64 len, i64 cap } backed by a heap-allocated array. Element
// type is taken from the type-check pass (node_type is already
// TYPE_SLICE).
//
// This single path serves BOTH surface forms (P3-2): the Goo-native
// `[1, 2, 3]` literal and the Go-standard typed composite literal
// `[]int{1, 2, 3}`. The P3-1 parser routes both to AST_SLICE_EXPR /
// SliceLitNode, so index, range, len, and append over a `[]T{}` literal
// reuse this lowering unchanged — no separate codegen is needed.
//
// Elements may be constants OR runtime values: `[]int{a, b, 30}` (the
// common Go form) lowers by allocating the backing buffer and storing each
// element individually, so a non-constant element no longer crashes the
// LLVM verifier. (The element WIDTH is still bounded by the type-checker's
// P3-1 guard to int32/string, which match their natural codegen repr; wider
// declared widths are rejected at type-check, not here.)
ValueInfo* codegen_generate_slice_lit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_SLICE_EXPR) return NULL;

    SliceLitNode* lit = (SliceLitNode*)expr;
    Type* slice_type = expr->node_type;  // set by type checker
    if (!slice_type || slice_type->kind != TYPE_SLICE) {
        codegen_error(codegen, expr->pos, "Slice literal missing TYPE_SLICE node_type");
        return NULL;
    }
    // Delegate to the shared helper that also serves named-slice composite
    // literals (StructLiteralNode->field_values routed here from
    // codegen_generate_struct_lit when the resolved type is TYPE_SLICE).
    return codegen_build_slice_from_elems_site(codegen, checker,
                                               lit->elements, slice_type, expr->pos, expr);
#endif
}
#if LLVM_AVAILABLE

static void free_values(ValueInfo** values, size_t count) {
    for (size_t i = 0; i < count; i++) {
        value_info_free(values[i]);
    }
    free(values);
}

// Generates one element, with the type that the array needs. The two steps before and after
// the expression keep a constant element constant, and they need no positioned builder: a
// `nil` gets the type of the element, and a plain value becomes a nullable value (#718).
static ValueInfo* generate_array_element(CodeGenerator* codegen, TypeChecker* checker,
                                         ASTNode* value, Type* elem_type) {
    if ((type_is_nullable(elem_type) || type_is_nilable_ref_kind(elem_type)) &&
        value->type == AST_LITERAL && ((LiteralNode*)value)->literal_type == TOKEN_NIL) {
        return codegen_generate_null_literal(codegen, checker, elem_type);
    }
    ValueInfo* ev = codegen_generate_expression(codegen, checker, value);
    if (ev && !codegen_coerce_arg_to_param(codegen, checker, elem_type, ev, value->pos)) {
        value_info_free(ev);
        return NULL;
    }
    return ev;
}

// Stores each element of `lit` in `arr_alloca`. `values` has one entry for each element,
// in source order. An entry that is not NULL is the value that the caller generated, and
// this function uses it: a second generation would run the calls of the element again,
// also for a constant such as `len(f())` (#717). It fills the other entries. The caller
// frees all of them. Returns 0 after an error.
static int store_array_elements(CodeGenerator* codegen, TypeChecker* checker, ArrayLitNode* lit,
                                Type* arr_type, LLVMValueRef arr_alloca, ValueInfo** values) {
    size_t n = arr_type->data.array.length;
    Type* elem_type = arr_type->data.array.element_type;
    LLVMTypeRef llvm_elem = codegen_type_to_llvm(codegen, elem_type);
    LLVMTypeRef arr_llvm = LLVMArrayType(llvm_elem, (unsigned)n);
    LLVMValueRef zero = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);

    int64_t cur = -1;  // effective index: keyed sets it, unkeyed is prev+1
    size_t position = 0;  // place in the source, which is not the index of a keyed element
    for (ASTNode* e = lit->elements; e; e = e->next) {
        ASTNode* value = e;
        if (e->type == AST_KEYED_ELEMENT) {
            KeyedElementNode* ke = (KeyedElementNode*)e;
            uint64_t k = 0;
            if (!goo_fold_const_int(ke->key, &k)) {
                codegen_error(codegen, e->pos, "array literal: non-constant element index");
                return 0;
            }
            cur = (int64_t)k;
            value = ke->value;
        } else {
            cur += 1;
        }
        if (cur < 0 || (uint64_t)cur >= n) {
            codegen_error(codegen, e->pos, "array literal: element index out of bounds");
            return 0;
        }
        if (!values[position]) {
            values[position] = generate_array_element(codegen, checker, value, elem_type);
        }
        ValueInfo* ev = values[position];
        position++;
        if (!ev) return 0;
        LLVMValueRef v = ev->llvm_value;
        if (ev->is_lvalue && ev->goo_type) {
            LLVMTypeRef et = codegen_type_to_llvm(codegen, ev->goo_type);
            if (et) v = LLVMBuildLoad2(codegen->builder, et, v, "elem_load");
        }
        v = slice_coerce_elem(codegen, v, llvm_elem,
                              ev->goo_type ? type_is_signed(ev->goo_type) : 1);
        LLVMValueRef idx[2] = { zero, LLVMConstInt(LLVMInt32TypeInContext(codegen->context), (unsigned long long)cur, 0) };
        LLVMValueRef gep = LLVMBuildGEP2(codegen->builder, arr_llvm, arr_alloca, idx, 2, "arr_elem");
        if (LLVMTypeOf(v) != llvm_elem) {
            // `nil` is one pointer, but a slice or a function has more words.
            LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_elem), gep);
        }
        LLVMBuildStore(codegen->builder, v, gep);
    }
    return 1;
}
#endif

// Array composite literal `[N]T{e...}`. Lowers to an alloca of [N x T], stores
// each element (coerced to T's width) at its index, and zero-fills the omitted
// trailing elements (Go semantics). Returns the array BY VALUE (a load of the
// alloca); the index/len paths handle a by-value array. Package-level array
// globals (constant initializers) are a follow-up — this covers local literals.
ValueInfo* codegen_generate_array_lit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_ARRAY_LITERAL) return NULL;

    ArrayLitNode* lit = (ArrayLitNode*)expr;
    Type* arr_type = expr->node_type;  // TYPE_ARRAY, stamped by the type checker
    if (!arr_type || arr_type->kind != TYPE_ARRAY) {
        codegen_error(codegen, expr->pos, "array literal missing TYPE_ARRAY node_type");
        return NULL;
    }

    // Comptime value params Task 3 (fix round 2): inside a monomorphized
    // comptime instance, the checker-stamped node_type was resolved ONCE at
    // template body-check time with the comptime param bound to a
    // placeholder — `buf := [n]int{}`'s literal carried the placeholder
    // length permanently, compiling clean and bounds-panicking at runtime.
    // Re-derive the literal's type fresh from its own AST type node under
    // the instance binding (the mirror Variable for `n` carries this
    // instance's value), exactly like codegen_generate_var_decl's
    // re-derivation (function_codegen.c — see the long comment there).
    // Local replacement only; expr->node_type stays untouched (the template
    // node is shared across instances). Gated (fix round 6, C-r5) on the
    // cached type carrying a comptime_length-flagged array — an unflagged
    // literal's template type was never placeholder-tainted (e.g. its
    // length names a block-local const SHADOWING the param), and
    // re-deriving it against the mirror scope would resolve the PARAM
    // instead of the shadow. See codegen_generate_var_decl's identical
    // gate rationale (function_codegen.c).
    if (codegen->active_comptime_value_n > 0 && lit->array_type &&
        goo_type_contains_comptime_array(arr_type)) {
        Type* fresh = type_from_ast(checker, lit->array_type);
        // Fix round 3 (minor 3): a failed re-derivation is a HARD codegen
        // failure — see codegen_generate_var_decl's identical branch
        // (function_codegen.c) for why falling back to the placeholder
        // type let an error-bearing compile still emit a binary.
        if (!fresh || fresh->kind != TYPE_ARRAY) {
            codegen_error(codegen, expr->pos,
                "cannot instantiate array literal type for this comptime instance");
            return NULL;
        }
        arr_type = fresh;
    }
    Type* elem_type = arr_type->data.array.element_type;
    size_t n = arr_type->data.array.length;
    LLVMTypeRef llvm_elem = codegen_type_to_llvm(codegen, elem_type);
    if (!llvm_elem) { codegen_error(codegen, expr->pos, "array literal: bad element type"); return NULL; }
    LLVMTypeRef arr_llvm = LLVMArrayType(llvm_elem, (unsigned)n);

    // All-constant fast path: build a constant [N x T] with LLVMConst* casts,
    // which is BUILDER-FREE and therefore valid at global scope (a package-level
    // `var tab = [256]byte{...}`, the table shape). Falls back to the alloca
    // path below if any element is not an LLVM constant (local literals only).
    // That path uses the values which this attempt generated.
    size_t element_count = 0;
    for (const ASTNode* e = lit->elements; e; e = e->next) {
        element_count++;
    }
    ValueInfo** values = calloc(element_count + 1, sizeof(ValueInfo*));
    if (!values) {
        codegen_error(codegen, expr->pos, "out of memory in array literal");
        return NULL;
    }
    {
        LLVMValueRef* consts = (LLVMValueRef*)malloc(sizeof(LLVMValueRef) * (n ? n : 1));
        if (consts) {
            // Pre-fill every slot with the zero value; keyed elements leave
            // gaps that are NOT just trailing (Go zero-fills them).
            for (size_t z = 0; z < n; z++) consts[z] = LLVMConstNull(llvm_elem);
            int all_const = 1;
            unsigned ew = (LLVMGetTypeKind(llvm_elem) == LLVMIntegerTypeKind)
                        ? LLVMGetIntTypeWidth(llvm_elem) : 0;
            int64_t cur = -1;  // effective index: keyed sets it, unkeyed is prev+1
            size_t position = 0;
            for (ASTNode* e = lit->elements; e; e = e->next) {
                ASTNode* value = e;
                if (e->type == AST_KEYED_ELEMENT) {
                    KeyedElementNode* ke = (KeyedElementNode*)e;
                    uint64_t k = 0;
                    if (!goo_fold_const_int(ke->key, &k)) { all_const = 0; break; }
                    cur = (int64_t)k;
                    value = ke->value;
                } else {
                    cur += 1;
                }
                if (cur < 0 || (uint64_t)cur >= n) { all_const = 0; break; }
                ValueInfo* ev = generate_array_element(codegen, checker, value, elem_type);
                if (!ev) { all_const = 0; break; }
                values[position] = ev;
                position++;
                LLVMValueRef v = ev->llvm_value;
                int is_c = v && LLVMIsConstant(v) && !ev->is_lvalue;
                if (is_c && ew && LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMIntegerTypeKind
                          && LLVMTypeOf(v) != llvm_elem) {
                    // Rebuild the constant at the element width (LLVM 22 dropped
                    // the LLVMConst{ZExt,IntCast} const-expr casts). Extraction
                    // must follow the SOURCE type's signedness: zero-extracting
                    // a signed-negative narrow constant loses the sign (int32 -5
                    // became 4294967291 — the signed flag on LLVMConstInt does
                    // not re-extend an already-widened raw value). Same rule as
                    // the var-decl initializer rebuild in function_codegen.c.
                    int src_signed = ev->goo_type ? type_is_signed(ev->goo_type)
                                                  : type_is_signed(elem_type);
                    unsigned long long raw = src_signed
                        ? (unsigned long long)LLVMConstIntGetSExtValue(v)
                        : LLVMConstIntGetZExtValue(v);
                    v = LLVMConstInt(llvm_elem, raw, src_signed);
                } else if (is_c && LLVMTypeOf(v) != llvm_elem) {
                    // Float counterpart of the int-constant rebuild above:
                    // `[2]float32{1.5, 0.25}` — the untyped literals fold to
                    // double constants, which must be rebuilt at the
                    // element's width before landing in the [N x float]
                    // initializer below. Without this the const array holds
                    // 8-byte double bit patterns in 4-byte float slots, so
                    // every float32 element compares false at runtime.
                    // Mirrors the slice-collection-loop rebuild (Task 2).
                    LLVMTypeKind vk = LLVMGetTypeKind(LLVMTypeOf(v));
                    LLVMTypeKind ek = LLVMGetTypeKind(llvm_elem);
                    int v_is_fp = (vk == LLVMFloatTypeKind || vk == LLVMDoubleTypeKind);
                    int e_is_fp = (ek == LLVMFloatTypeKind || ek == LLVMDoubleTypeKind);
                    if (v_is_fp && e_is_fp) {
                        LLVMBool loses_info;
                        double d = LLVMConstRealGetDouble(v, &loses_info);
                        v = LLVMConstReal(llvm_elem, d);
                    } else if (vk == LLVMIntegerTypeKind && e_is_fp) {
                        // Int-constant element into a float array:
                        // `[2]float64{1, 2.5}` — the untyped `1` folds to an
                        // i64 constant; the int->int arm above requires an
                        // integer element (ew != 0) and the FP->FP case above
                        // requires an FP source, so it silently landed as an
                        // integer bit pattern in the float slot (b[0] == 1.0
                        // was false). Same rule as the var-decl global
                        // int->FP rebuild in function_codegen.c: extract by
                        // SOURCE signedness, route unsigned through unsigned
                        // long long so a large value's top bit isn't
                        // reinterpreted as a sign, rebuild via ConstReal.
                        int src_signed = ev->goo_type ? type_is_signed(ev->goo_type) : 1;
                        double d = src_signed
                            ? (double)LLVMConstIntGetSExtValue(v)
                            : (double)(unsigned long long)LLVMConstIntGetZExtValue(v);
                        v = LLVMConstReal(llvm_elem, d);
                    }
                }
                // LLVMConstArray does not check the types, and a wrong type gives wrong values.
                if (!is_c || LLVMTypeOf(v) != llvm_elem) { all_const = 0; break; }
                consts[cur] = v;
            }
            if (all_const) {
                LLVMValueRef arr = LLVMConstArray(llvm_elem, consts, (unsigned)n);
                free(consts);
                free_values(values, element_count);
                ValueInfo* out = value_info_new(NULL, arr, arr_type);
                if (out) out->is_lvalue = 0;
                return out;
            }
            free(consts);
        }
    }

    LLVMValueRef arr_alloca = codegen_create_entry_alloca(codegen, arr_llvm, "arraylit");
    LLVMValueRef zero = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);

    // Zero the whole array first: with keyed elements the assigned indices are sparse, so
    // unset slots (not just trailing ones) must be zero-valued. Without keys, a literal with
    // n elements sets each slot. It has no zeros, because LLVM needs a time that grows with
    // the square of the length to remove them.
    size_t in_order = 0;
    for (const ASTNode* e = lit->elements; e && (e->type != AST_KEYED_ELEMENT); e = e->next) {
        in_order++;
    }
    for (size_t z = (in_order == n) ? n : 0; z < n; z++) {
        LLVMValueRef idx[2] = { zero, LLVMConstInt(LLVMInt32TypeInContext(codegen->context), z, 0) };
        LLVMValueRef gep = LLVMBuildGEP2(codegen->builder, arr_llvm, arr_alloca, idx, 2, "arr_zero");
        LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_elem), gep);
    }

    int stored = store_array_elements(codegen, checker, lit, arr_type, arr_alloca, values);
    free_values(values, element_count);
    if (!stored) {
        return NULL;
    }

    LLVMValueRef arr_val = LLVMBuildLoad2(codegen->builder, arr_llvm, arr_alloca, "arrval");
    ValueInfo* out = value_info_new(NULL, arr_val, arr_type);
    if (out) out->is_lvalue = 0;
    return out;
#endif
}
