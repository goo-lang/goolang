// Lowers the assignment of one value, and the address of its target.
#include "codegen.h"
#include "goo_assert.h"
#include "object_layout.h"   // GOO_MAPKEY_*
#include "release_decision.h"   // release_plan_key_is_owned, for map key ownership
#include "src/codegen/arc_locals.h"
#include "src/codegen/coerce.h"
#include "src/codegen/element_access.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_key.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/release_calls.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "src/codegen/expression_codegen_internal.h"

#if LLVM_AVAILABLE

// Which map setter does this write use — the borrowing one or the owning one?
// It depends on what the key slot points at (codegen_map_key_to_slot):
//
//   STRING  the string of the program. The entry copies the bytes, and the owning
//           setter then frees the original. That is right only when
//           release_decision proves that the KEY EXPRESSION is a fresh temporary,
//           which no name holds. A name keeps its string: the program can read it
//           after the store (issue #602).
//   STRUCT  a box that codegen made for this one store. Nothing else ever sees
//           it, so the map owns it, whatever the key expression is.
//   INLINE  the bits of the key and no pointer, so there is nothing to own.
//   IFACE   a box too. Whether releasing it is right is a separate question that
//           nobody has costed, so it stays with the borrowing setter: a leak.
static const char* codegen_map_setter_name(CodeGenerator* codegen, ASTNode* key_expr,
                                           Type* key_type) {
    if (!codegen || !codegen->release_plan || !key_expr) return "goo_map_set_sv";
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi || !fi->name) return "goo_map_set_sv";

    int kind = codegen_map_key_kind(key_type);
    bool owned = kind == GOO_MAPKEY_STRUCT
        || (kind == GOO_MAPKEY_STRING
            && release_plan_key_is_owned(codegen_function_plan(codegen), key_expr));
    if (!owned) {
        return "goo_map_set_sv";
    }
    // The owning setter releases the key, so an excluded release is the borrowing one.
    const ReleaseNote note = { .kind = RELEASE_MAP_KEY, .pos = &key_expr->pos };
    if (!codegen_number_release(codegen, note)) {
        return "goo_map_set_sv";
    }
    if (getenv("GOO_ARC_DEBUG")) {
        fprintf(stderr, "[arc] %s: map takes ownership of a key (kind=%d)\n",
                fi->name, kind);
    }
    return "goo_map_set_sv_owning";
}

// GEP field `selector` out of an already-resolved struct address
// `struct_addr` (struct type `st`). Shared by the plain selector arm below
// and the map[K]*P auto-deref special-case (legal Go: m[k].F = v when the
// map's VALUE type is a POINTER -- no map-value ADDRESS is needed, unlike a
// struct-VALUE map, which stays rejected).
static ValueInfo* codegen_emit_struct_field_lvalue(CodeGenerator* codegen, Type* st,
                                                   LLVMValueRef struct_addr,
                                                   const char* selector) {
    int field_index = -1;
    StructField* field = NULL;
    for (size_t i = 0; i < st->data.struct_type.field_count; i++) {
        if (strcmp(st->data.struct_type.fields[i].name, selector) == 0) {
            field_index = (int)i;
            field = &st->data.struct_type.fields[i];
            break;
        }
    }
    if (field_index == -1) return NULL;

    LLVMValueRef indices[] = {
        LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0),
        LLVMConstInt(LLVMInt32TypeInContext(codegen->context), field_index, 0)
    };
    LLVMValueRef field_ptr = LLVMBuildGEP2(codegen->builder,
                                           codegen_type_to_llvm(codegen, st),
                                           struct_addr, indices, 2, selector);
    ValueInfo* out = value_info_new(selector, field_ptr, field->type);
    out->is_lvalue = 1;
    return out;
}

// GEP element `idx64` out of an already-resolved slice HEADER VALUE (not an
// address) -- the data pointer is field 0, bounds-checked against the
// header's own length (field 1). Shared by the plain slice arm below (header
// loaded from an addressable slice variable) and the map[K][]V special-case
// (header read as an RVALUE via the map-get fast path -- there is no
// map-value address, but the header's data pointer aliases the shared
// backing array, so writing through it is legal Go without one).
static ValueInfo* codegen_emit_slice_elem_lvalue(CodeGenerator* codegen, Type* slice_type,
                                                 LLVMValueRef slice_header_val,
                                                 LLVMValueRef idx64, ASTNode* expr) {
    Type* elem_type = slice_type->data.slice.element_type;
    LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, slice_header_val, 0, "slice_ptr");
    LLVMValueRef slice_len = LLVMBuildExtractValue(codegen->builder, slice_header_val, 1, "slice_len");
    codegen_emit_bounds_check(codegen, idx64, slice_len, expr);
    LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder,
                                          codegen_type_to_llvm(codegen, elem_type),
                                          data_ptr, &idx64, 1, "slice_elem");
    ValueInfo* out = value_info_new(NULL, elem_ptr, elem_type);
    out->is_lvalue = 1;
    return out;
}

// Compute the ADDRESS of an assignable lvalue without loading its value.
// codegen_generate_expression auto-loads identifiers (and a selector spills a
// loaded struct base to a throwaway temp), which is correct for reads but loses
// stores. This helper keeps everything as addresses so `x = v`, `s.field = v`,
// and `a[i] = v` write to the real storage. Returns a ValueInfo whose
// llvm_value is a pointer to the storage (is_lvalue == 1), or NULL if the
// expression is not an addressable lvalue.
// Resolve the storage address of an addressable expression (identifier,
// selector, index, deref) without loading it. Shared with call_codegen.c so a
// pointer-receiver method call can auto-take the receiver's address (P2-3).
ValueInfo* codegen_package_variable(TypeChecker* checker, ASTNode* expr) {
    const Variable* exported = goo_lookup_pkg_const(checker, expr);
    if (!exported || !exported->is_package_var || !exported->emitted_value) {
        return NULL;
    }
    ValueInfo* storage = value_info_new(NULL, exported->emitted_value, exported->type);
    storage->is_lvalue = 1;
    return storage;
}

ValueInfo* codegen_emit_lvalue_address(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    if (!expr) return NULL;

    if (expr->type == AST_IDENTIFIER) {
        IdentifierNode* ident = (IdentifierNode*)expr;
        ValueInfo* v = codegen_lookup_value(codegen, ident->name);
        if (!v || !v->is_lvalue) return NULL;
        return v; // the variable's alloca
    }

    if (expr->type == AST_SELECTOR_EXPR) {
        SelectorExprNode* sel = (SelectorExprNode*)expr;
        if (sel->package_path) {
            return codegen_package_variable(checker, expr);
        }

        // Legal Go: m[k].F = v when the map's VALUE type is a POINTER (to a
        // struct) -- Go auto-derefs through the pointer, so no map-value
        // ADDRESS is needed (maps don't have one; that's exactly what makes
        // a struct-VALUE map illegal below). Detected by: sel->expr (`m[k]`)
        // is itself a map-index expression (its base's type is TYPE_MAP) and
        // its OWN type (the map's value type, stamped on the node by
        // type_check_index_expr) is TYPE_POINTER->TYPE_STRUCT. Read `m[k]`
        // as an RVALUE (the map-get fast path returns the pointer directly --
        // pointer map values ride the inline i64 slot, see
        // codegen_map_value_is_inline), then GEP the field through the
        // pointee struct.
        if (sel->expr && sel->expr->type == AST_INDEX_EXPR) {
            IndexExprNode* inner = (IndexExprNode*)sel->expr;
            if (inner->expr && inner->expr->node_type &&
                inner->expr->node_type->kind == TYPE_MAP) {
                Type* map_val_type = sel->expr->node_type;
                if (map_val_type && map_val_type->kind == TYPE_POINTER &&
                    map_val_type->data.pointer.pointee_type &&
                    map_val_type->data.pointer.pointee_type->kind == TYPE_STRUCT) {
                    ValueInfo* ptr_val = codegen_generate_expression(codegen, checker, sel->expr);
                    if (!ptr_val) return NULL;
                    // ADR 0001: the map-get fast path above returns the
                    // pointer directly as an RVALUE (is_lvalue==0,
                    // llvm_value already the pointer's value) — no load-
                    // first discipline needed here, unlike Site B/D.
                    codegen_emit_nil_check(codegen, ptr_val->llvm_value, expr);
                    return codegen_emit_struct_field_lvalue(
                        codegen, map_val_type->data.pointer.pointee_type,
                        ptr_val->llvm_value, sel->selector);
                }
                // Struct-VALUE map (map[K]P, non-pointer): falls through to
                // the general path below, which recurses into
                // codegen_emit_lvalue_address(sel->expr) -> the AST_INDEX_EXPR
                // arm's map-base guard -> rejected. Go: map values are not
                // addressable, so a plain struct value can't be field-written
                // through a map index.
            }
        }

        ValueInfo* base = codegen_emit_lvalue_address(codegen, checker, sel->expr);
        if (!base) return NULL;

        // Resolve the struct's address. For a pointer-to-struct variable the
        // base alloca holds the pointer, so load it to reach the struct.
        Type* st = base->goo_type;
        LLVMValueRef struct_addr = base->llvm_value;
        if (st && st->kind == TYPE_POINTER && st->data.pointer.pointee_type &&
            st->data.pointer.pointee_type->kind == TYPE_STRUCT) {
            struct_addr = LLVMBuildLoad2(codegen->builder,
                                         LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                                         base->llvm_value, "struct_ptr");
            codegen_emit_nil_check(codegen, struct_addr, expr);
            st = st->data.pointer.pointee_type;
        }
        if (!st || st->kind != TYPE_STRUCT) return NULL;

        return codegen_emit_struct_field_lvalue(codegen, st, struct_addr, sel->selector);
    }

    if (expr->type == AST_INDEX_EXPR) {
        IndexExprNode* ix = (IndexExprNode*)expr;

        // Legal Go: m[k][i] = v when the map's VALUE type is a SLICE. The
        // slice header aliases its backing array, so writing through the
        // header's data pointer mutates the shared storage -- no map-value
        // ADDRESS is needed (maps don't have one; a two-step `s := m[k];
        // s[i] = v` already relies on exactly this aliasing and works today).
        // Detected by: ix->expr (`m[k]`) is itself a map-index expression
        // (its base's type is TYPE_MAP) and its OWN type (the map's value
        // type, stamped on the node by type_check_index_expr) is TYPE_SLICE.
        // Read `m[k]` as an RVALUE (the map-get fast path in
        // composite_codegen.c), which yields the header {ptr,len,cap} by
        // value, and GEP+bounds-check off of THAT instead of an address.
        if (ix->expr && ix->expr->type == AST_INDEX_EXPR) {
            IndexExprNode* inner = (IndexExprNode*)ix->expr;
            if (inner->expr && inner->expr->node_type &&
                inner->expr->node_type->kind == TYPE_MAP) {
                Type* map_val_type = ix->expr->node_type;
                if (map_val_type && map_val_type->kind == TYPE_SLICE) {
                    // The map value first, then the index: Go runs the calls of
                    // `m[key()][index()] = v` from left to right.
                    ValueInfo* slice_val = codegen_generate_expression(codegen, checker, ix->expr);
                    if (!slice_val) return NULL;
                    ValueInfo* index_val = codegen_generate_expression(codegen, checker, ix->index);
                    if (!index_val) return NULL;
                    if (index_val->is_lvalue && index_val->goo_type) {
                        LLVMTypeRef it = codegen_type_to_llvm(codegen, index_val->goo_type);
                        if (it) {
                            index_val->llvm_value = LLVMBuildLoad2(codegen->builder, it, index_val->llvm_value, "idx");
                            index_val->is_lvalue = 0;
                        }
                    }
                    LLVMValueRef idx64 = codegen_widen_index(codegen, index_val);
                    return codegen_emit_slice_elem_lvalue(codegen, map_val_type,
                                                          slice_val->llvm_value, idx64, expr);
                }
                // Array-VALUE map (map[K][N]T, non-slice): falls through to
                // the general path below, which recurses into
                // codegen_emit_lvalue_address(ix->expr) -> the map-base guard
                // right below -> rejected. Go: an array map value has no
                // aliasing like a slice header, so it is not addressable
                // through the map.
            }
        }

        // Go semantics: a map index is never an lvalue address. Direct
        // `m[k] = v` is intercepted earlier (assignment fast path, above);
        // any request that reaches HERE is a partial write through a map
        // value (m[k].F = v, m[k][i] = v) or an address-of that slipped past
        // typecheck — all illegal. Fire ONLY on a map base — node_type is
        // stamped on ix->expr by typecheck (which always runs before
        // codegen), so this doesn't disturb the array/slice GEP paths below.
        if (ix->expr && ix->expr->node_type && ix->expr->node_type->kind == TYPE_MAP) {
            codegen_error(codegen, expr->pos,
                          "cannot assign through a map value (map values are "
                          "not addressable; assign the whole value: m[k] = v)");
            return NULL;
        }

        ValueInfo* base = codegen_emit_lvalue_address(codegen, checker, ix->expr);
        if (!base) return NULL;
        Type* base_type = base->goo_type;
        if (!base_type) return NULL;

        ValueInfo* index_val = codegen_generate_expression(codegen, checker, ix->index);
        if (!index_val) return NULL;
        if (index_val->is_lvalue && index_val->goo_type) {
            LLVMTypeRef it = codegen_type_to_llvm(codegen, index_val->goo_type);
            if (it) {
                index_val->llvm_value = LLVMBuildLoad2(codegen->builder, it, index_val->llvm_value, "idx");
                index_val->is_lvalue = 0;
            }
        }
        // Signed-correct 64-bit offset so a uint8 index (255) does not
        // sign-extend to -1 on the write path (matches the read path).
        LLVMValueRef idx64 = codegen_widen_index(codegen, index_val);

        if (base_type->kind == TYPE_ARRAY) {
            // Fix round 4: instance-time const-index enforcement for a
            // comptime-length array's WRITE path (`buf[3] = s`), mirroring
            // codegen_generate_index_expr's read-path check exactly — see
            // the comment there for the deferral contract
            // (type_check_index_expr skips the upper bound for
            // comptime_length arrays; this re-derived type carries the
            // instance's real length).
            if (base_type->data.array.comptime_length) {
                uint64_t ci;
                if (goo_fold_const_int_ctx(checker, ix->index, &ci) &&
                    ci >= (uint64_t)base_type->data.array.length) {
                    codegen_error(codegen, ix->index->pos,
                        "array index %llu out of bounds [0:%zu] in comptime instance '%s'",
                        (unsigned long long)ci, base_type->data.array.length,
                        codegen->symbol_override ? codegen->symbol_override : "?");
                    value_info_free(base);
                    value_info_free(index_val);
                    return NULL;
                }
            }

            // base->llvm_value is a pointer to the array; GEP the element.
            // Bounds-check against the fixed length (static N) first — mirrors
            // the slice-write arm; arr[i]=x aborts on out-of-range.
            LLVMValueRef arr_len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                                (unsigned long long)base_type->data.array.length, 0);
            codegen_emit_bounds_check(codegen, idx64, arr_len, expr);
            LLVMValueRef indices[] = {
                LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0),
                idx64
            };
            LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder,
                                                  codegen_type_to_llvm(codegen, base_type),
                                                  base->llvm_value, indices, 2, "array_elem");
            ValueInfo* out = value_info_new(NULL, elem_ptr, base_type->data.array.element_type);
            out->is_lvalue = 1;
            return out;
        }

        if (base_type->kind == TYPE_SLICE) {
            // base->llvm_value points to the slice struct { ptr, len, cap };
            // load it and let the shared helper extract the data pointer,
            // bounds-check against the length, and GEP the element — mirrors
            // the slice-READ arm in composite_codegen.c so s[i]=x aborts on
            // out-of-range instead of writing past the buffer.
            LLVMValueRef slice_val = LLVMBuildLoad2(codegen->builder,
                                                    codegen_type_to_llvm(codegen, base_type),
                                                    base->llvm_value, "slice_load");
            return codegen_emit_slice_elem_lvalue(codegen, base_type, slice_val, idx64, expr);
        }

        return NULL; // maps / pointers: not an addressable element lvalue here
    }

    if (expr->type == AST_UNARY_EXPR) {
        // Deref lvalue: `*p = v`. The store address is the pointer value
        // itself, so generate the operand (loading p to its pointer value) and
        // return that as the address. Element type is the pointee.
        UnaryExprNode* un = (UnaryExprNode*)expr;
        if (un->operator == TOKEN_MULTIPLY) {
            ValueInfo* ptr = codegen_generate_expression(codegen, checker, un->operand);
            if (!ptr || !ptr->goo_type || ptr->goo_type->kind != TYPE_POINTER) return NULL;
            // ADR 0001 + load-semantics reconciliation: an identifier operand
            // (codegen_generate_identifier) already auto-loads, so ptr->llvm_value
            // is the pointer VALUE (is_lvalue==0) and the old code below was
            // correct as-is. But a non-identifier operand (e.g. a struct-field
            // selector `b.p`) comes back is_lvalue==1 with llvm_value the
            // ADDRESS of the pointer-typed slot, not the pointer's value —
            // passing that address straight through (the pre-existing code)
            // made both the nil check and the eventual store target the WRONG
            // address: `*b.p = 99` silently stored into the field's own slot
            // (verified via a throwaway-copy IR trace) instead of through the
            // pointer, so the write was lost. Load the VALUE first in that
            // case and use the loaded value for both the check and the
            // returned store address — this also fixes that pre-existing
            // silent-no-op bug as a side effect, with no change for the
            // identifier case (probed by star_write / non_nil_paths).
            LLVMValueRef pval = ptr->llvm_value;
            if (ptr->is_lvalue) {
                pval = LLVMBuildLoad2(codegen->builder,
                    LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                    ptr->llvm_value, "deref_ptr_load");
            }
            codegen_emit_nil_check(codegen, pval, expr);
            ValueInfo* out = value_info_new(NULL, pval,
                                            ptr->goo_type->data.pointer.pointee_type);
            out->is_lvalue = 1;
            return out;
        }
        return NULL;
    }

    return NULL;
}

// Compound assignment `x op= e`: load x, apply the operator, store the result
// back. x is evaluated ONCE, for its address, because a call in it (`a[f()] += 1`)
// must run once (#595). Returns the new value.
ValueInfo* codegen_generate_compound_assign(CodeGenerator* codegen, TypeChecker* checker,
                                            ASTNode* expr) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;

    // A map value has no address, so it goes to the read-modify-write helper.
    if (binary->left->type == AST_INDEX_EXPR) {
        IndexExprNode* index = (IndexExprNode*)binary->left;
        const Type* base_type = type_check_expression(checker, index->expr);
        if (base_type && base_type->kind == TYPE_MAP) {
            // Go evaluates the value before the key, but only for a map.
            return codegen_hold_value(codegen, checker, binary->right)
                ? codegen_map_index_rmw(codegen, checker, binary->left, expr)
                : NULL;
        }
    }

    ValueInfo* target = codegen_emit_lvalue_address(codegen, checker, binary->left);
    LLVMTypeRef target_llvm = (target && target->is_lvalue && target->goo_type)
        ? codegen_type_to_llvm(codegen, target->goo_type) : NULL;
    if (!target_llvm) {
        codegen_error(codegen, expr->pos,
                      "Compound-assignment target must be an addressable lvalue");
        return NULL;
    }
    LLVMValueRef old = LLVMBuildLoad2(codegen->builder, target_llvm, target->llvm_value, "casn.old");
    ValueInfo* newval = codegen_binary_op_on(codegen, checker, expr,
                                             token_compound_base(binary->operator),
                                             value_info_new(NULL, old, target->goo_type));
    if (!newval) return NULL;
    // A mixed-width operation can give a wider value than the target holds.
    LLVMBuildStore(codegen->builder,
                   codegen_coerce_to_type(codegen, newval->llvm_value,
                                          type_is_signed(newval->goo_type), target_llvm),
                   target->llvm_value);
    return newval;
}

bool codegen_map_element(CodeGenerator* codegen, TypeChecker* checker, IndexExprNode* target,
                         const Type* map_type, MapElement* out) {
    GOO_ASSERT(map_type != NULL && map_type->kind == TYPE_MAP);
    Type* key_type = map_type->data.map.key_type;
    // Compound assignment and the map literal keep the borrowing setter until
    // each has rows of its own.
    LLVMValueRef setter = LLVMGetNamedFunction(
        codegen->module, codegen_map_setter_name(codegen, target->index, key_type));
    if (!setter) {
        codegen_error(codegen, target->base.pos, "goo_map_set_sv missing");
        return false;
    }
    ValueInfo* map = codegen_generate_expression(codegen, checker, target->expr);
    ValueInfo* key = map ? codegen_generate_expression(codegen, checker, target->index) : NULL;
    // A concrete key of an interface-typed map is boxed before it is packed
    // into its slot. This does nothing for the other key types.
    if (!key || !codegen_box_map_key_if_needed(codegen, checker, key, key_type, target->base.pos)) {
        value_info_free(map);
        value_info_free(key);
        return false;
    }
    out->handle = codegen_map_handle(codegen, map);
    out->key = codegen_map_key_to_slot(codegen, checker, key, key_type);
    out->value_type = codegen_instance_type(codegen, map_type->data.map.value_type);
    out->setter = setter;
    value_info_free(map);
    value_info_free(key);
    return true;
}

bool codegen_map_element_store(CodeGenerator* codegen, TypeChecker* checker,
                               const MapElement* element, LLVMValueRef value, Type* value_type,
                               Position pos) {
    GOO_ASSERT(element->handle != NULL);
    Type* type = codegen_instance_type(codegen, value_type);
    Type* to = element->value_type;
    LLVMValueRef stored = value;
    // A concrete value of an interface-typed map is boxed first: the coercion
    // below knows only widths, and the raw struct bits would go in as a vtable.
    if (codegen_needs_interface_box(codegen, to, type)) {
        stored = codegen_interface_box(codegen, checker, to, type, value, pos);
        if (!stored) {
            codegen_error(codegen, pos, "failed to box value into interface map value");
            return false;
        }
    }
    if (to->kind == TYPE_NULLABLE) {
        stored = codegen_interface_payload(codegen, to->data.nullable.base_type, type, stored);
        if (!stored) {
            return false;
        }
    }
    LLVMTypeRef want = codegen_type_to_llvm(codegen, to);
    if (want && !codegen_map_value_is_inline(to)) {
        const int is_signed = type && (type->kind >= TYPE_INT8) && (type->kind <= TYPE_INT64);
        stored = codegen_coerce_to_type(codegen, stored, is_signed, want);
    }
    LLVMValueRef args[3] = {element->handle, element->key,
                            codegen_map_value_to_slot(codegen, stored, to)};
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(element->setter), element->setter,
                   args, 3, "");
    return true;
}

// Blank identifier `_` as a plain-assignment target (F1): `_ = rhs`
// evaluates the RHS for its side effects but stores nowhere. Intercept
// before lvalue resolution (which has no storage for `_`).
static bool check_blank_assign(CodeGenerator* codegen, TypeChecker* checker,
                               BinaryExprNode* binary, ValueInfo** result) {
    if (!binary->left || binary->left->type != AST_IDENTIFIER ||
        strcmp(((const IdentifierNode*)binary->left)->name, "_") != 0) {
        return false;
    }
    *result = NULL;
    ValueInfo* value = codegen_generate_expression(codegen, checker, binary->right);
    if (!value) { return true; }
    if (value->is_lvalue && value->goo_type) {
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, value->goo_type);
        if (vt) {
            value->llvm_value = LLVMBuildLoad2(codegen->builder, vt, value->llvm_value, "rval");
            value->is_lvalue = 0;
        }
    }
    *result = value;  // discarded — nothing is stored
    return true;
}

// Map element assignment `m[k] = v` has no addressable lvalue — it
// lowers to a goo_map_set_sv call. Intercept before lvalue resolution
// (which rejects map index targets). Only the map case is handled
// here; array/slice index assignment falls through to the GEP path.
static bool check_map_assign(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                             ValueInfo** result) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    if (binary->left->type != AST_INDEX_EXPR) { return false; }
    IndexExprNode* idx = (IndexExprNode*)binary->left;
    Type* base_t = type_check_expression(checker, idx->expr);
    if (!base_t || base_t->kind != TYPE_MAP) { return false; }
    *result = NULL;
    MapElement element;
    if (!codegen_map_element(codegen, checker, idx, base_t, &element)) {
        return true;
    }
    ValueInfo* vv = codegen_generate_expression(codegen, checker, binary->right);
    if (vv && vv->is_lvalue && vv->goo_type) {
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, vv->goo_type);
        if (vt) {
            vv->llvm_value = LLVMBuildLoad2(codegen->builder, vt, vv->llvm_value, "rval");
            vv->is_lvalue = 0;
        }
    }
    if (vv && !codegen_map_element_store(codegen, checker, &element, vv->llvm_value,
                                         vv->goo_type, expr->pos)) {
        value_info_free(vv);
        vv = NULL;
    }
    *result = vv;  // assignment evaluates to the stored value
    return true;
}

// Reassignment to a `?T` lvalue (e.g. `b = nil`, `c = 7`). The raw
// store path below would write an i8* null (for nil) or a bare scalar
// (for a value) into the {i1,T} nullable slot, corrupting the tag.
// Route both cases through the shared nullable helpers instead.
static ValueInfo* codegen_assign_nullable(CodeGenerator* codegen, TypeChecker* checker,
                                          ASTNode* expr, const ValueInfo* target) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    // nil literal: intercept BEFORE evaluating the RHS, since the
    // generic nil path emits an i8* null of the wrong LLVM type.
    // NOTE: for an identifier target, `target` is the live value-table
    // entry (codegen_emit_lvalue_address returns it directly), so it
    // must NOT be freed here — mirroring the non-nullable store path
    // below, which also never frees `target`.
    if (binary->right->type == AST_LITERAL &&
        ((LiteralNode*)binary->right)->literal_type == TOKEN_NIL) {
        ValueInfo* nil_val = codegen_generate_null_literal(codegen, checker, target->goo_type);
        if (!nil_val) { return NULL; }
        LLVMBuildStore(codegen->builder, nil_val->llvm_value, target->llvm_value);
        ValueInfo* ret = value_info_new(NULL, nil_val->llvm_value, target->goo_type);
        value_info_free(nil_val);
        return ret;
    }
    // Non-nil RHS: evaluate, load if lvalue, then auto-wrap to the
    // target's nullable type via the shared assignment helper.
    ValueInfo* value = codegen_generate_expression(codegen, checker, binary->right);
    if (!value) { return NULL; }
    if (value->is_lvalue && value->goo_type) {
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, value->goo_type);
        if (vt) {
            value->llvm_value = LLVMBuildLoad2(codegen->builder, vt, value->llvm_value, "rval");
            value->is_lvalue = 0;
        }
    }
    codegen_generate_nullable_assignment(codegen, checker, target->llvm_value,
                                         value->llvm_value, target->goo_type,
                                         value->goo_type, expr->pos);
    return value;
}

// Reassignment of a bare nil literal to a pointer/slice/map/channel/
// function lvalue (P2.2 option A: e.g. `p = nil`, `s = nil`,
// `f = nil`). Not just a var-decl init — Go code commonly clears an
// existing pointer/slice/func this way. Intercept BEFORE the generic
// RHS path below: the untyped nil fallback (codegen_generate_expression
// with no expected-type context) produces a bare scalar null, which
// matches a pointer/map/chan store by LLVM-opaque-pointer coincidence
// but is the WRONG shape for slice ({ptr,len,cap}) and func
// ({fn,env}) — an aggregate store target fed a scalar fails LLVM
// verification. Mirrors the ?T intercept in codegen_assign_nullable.
static ValueInfo* codegen_assign_nil_reference(CodeGenerator* codegen,
                                               const TypeChecker* checker,
                                               const ValueInfo* target) {
    ValueInfo* nil_val = codegen_generate_null_literal(codegen, checker, target->goo_type);
    if (!nil_val) { return NULL; }
    LLVMBuildStore(codegen->builder, nil_val->llvm_value, target->llvm_value);
    ValueInfo* ret = value_info_new(NULL, nil_val->llvm_value, target->goo_type);
    value_info_free(nil_val);
    return ret;
}

// Fix round 5 (M-r4): instance-time enforcement of the array-length
// compatibility the checker DEFERRED for a comptime-length array
// assignment (type_check_assignment_op's comptime_len_deferred —
// see there). Both goo_types here are the instance's re-derived
// REAL types, so a genuine length mismatch at THIS instance is a
// clean, instance-named compile failure instead of an invalid-IR
// store of a differently-sized aggregate. Matching lengths store
// like any ordinary whole-array assignment. Gated on the
// comptime_length flag (either side) — an ordinary mismatched
// array assignment never reaches codegen (the checker rejected it).
static bool codegen_check_comptime_array_length(CodeGenerator* codegen, const ASTNode* expr,
                                                const ValueInfo* target,
                                                const ValueInfo* value) {
    bool mismatch = target->goo_type && value->goo_type &&
        target->goo_type->kind == TYPE_ARRAY &&
        value->goo_type->kind == TYPE_ARRAY &&
        (target->goo_type->data.array.comptime_length ||
         value->goo_type->data.array.comptime_length) &&
        target->goo_type->data.array.length != value->goo_type->data.array.length;
    if (!mismatch) { return true; }
    codegen_error(codegen, expr->pos,
        "cannot assign [%zu]-length array to [%zu]-length array in comptime instance '%s'",
        value->goo_type->data.array.length,
        target->goo_type->data.array.length,
        codegen->symbol_override ? codegen->symbol_override : "?");
    return false;
}

// T4: free what the slot holds before this store drops it. A no-op
// unless the plan approved this exact slot, and the caller has already
// evaluated the RHS, so `s = s + "x"` has its fresh concat in hand before the
// old buffer goes. See codegen_arc_release_before_store.
//
// EXCEPT A SELF-APPEND, which is not a rebind: the result keeps every
// element the slot holds. A release-before-store would walk and free
// elements the new array still holds -- measured on
// bench/daemon/daemon.goo before this guard (when append still
// realloc'd): 7 invalid reads and a program that printed nothing.
// Only the replaced ARRAY can go, and only when the append moved it
// and the plan approved the slot. That approval includes condition 7
// for a self-appended local, which is what makes this free sound --
// see codegen_arc_release_replaced_buffer.
static void codegen_release_before_assign(CodeGenerator* codegen, BinaryExprNode* binary,
                                          LLVMValueRef slot, LLVMValueRef sval) {
    if (binary->left && binary->left->type == AST_IDENTIFIER &&
        release_decision_is_self_append(((IdentifierNode*)binary->left)->name,
                                        binary->right)) {
        codegen_arc_release_replaced_buffer(codegen, slot, sval,
                                            ((IdentifierNode*)binary->left)->name);
    } else {
        codegen_arc_release_before_store(codegen, slot);
    }
}

// The store of a value that is not a nil special case. Returns the stored value.
static ValueInfo* codegen_assign_value(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* expr, const ValueInfo* target) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    // Generate the right side value. If it is itself an lvalue (e.g.
    // `a[i] = b[j]` or `x = s.y`), dereference it to the scalar value
    // before storing — mirroring the auto-load consumers do elsewhere.
    ValueInfo* value = codegen_generate_expression(codegen, checker, binary->right);
    if (!value) { return NULL; }
    if (value->is_lvalue && value->goo_type) {
        LLVMTypeRef vt = codegen_type_to_llvm(codegen, value->goo_type);
        if (vt) {
            value->llvm_value = LLVMBuildLoad2(codegen->builder, vt, value->llvm_value, "rval");
            value->is_lvalue = 0;
        }
    }

    if (!codegen_check_comptime_array_length(codegen, expr, target, value)) {
        value_info_free(value);
        return NULL;
    }

    // Box a concrete implementer into an interface-typed lvalue's
    // {vtable, data} value (mirrors var-decl init / call-arg boxing).
    // Another interface type needs a conversion, the same one does not.
    LLVMValueRef sval = value->llvm_value;
    if (codegen_needs_interface_box(codegen, target->goo_type, value->goo_type)) {
        LLVMValueRef boxed = codegen_interface_box(codegen, checker,
                                                   target->goo_type,
                                                   value->goo_type,
                                                   value->llvm_value, expr->pos);
        if (!boxed) {
            codegen_error(codegen, expr->pos,
                          "failed to box value into interface on assignment");
            return NULL;
        }
        sval = boxed;
    }

    // Coerce a mismatched-width RHS (int or float) to the target
    // variable's width before storing. A mixed-width binary op widens to
    // its larger operand, so `x = x & int64Const` (x uint32) yields an
    // i64 — storing that into the i32 slot would write 8 bytes over a
    // 4-byte alloca and corrupt the stack. The float counterpart: `g :=
    // float32(2.5); var y float64; y = g * 2.0` — the constant-adapts
    // binop rule (Task 3) keeps the product at float32, so storing it
    // into the float64 slot needs an FPExt. Before this fix the block
    // was int-only, so the float case silently wrote a 4-byte float
    // pattern into an 8-byte double slot (a failure-mode downgrade from
    // the binop fix: it used to be a loud verifier type mismatch).
    // Delegate to the shared width-coercion helper (int<->int,
    // int->float, float<->float); it no-ops on kinds it doesn't handle
    // (aggregates, pointers, already-matching types), so it's safe to
    // call unconditionally here. Assignments are always statements, so
    // the builder is guaranteed positioned.
    if (target->goo_type && value->goo_type) {
        LLVMTypeRef tt = codegen_type_to_llvm(codegen, target->goo_type);
        if (tt) {
            sval = codegen_coerce_to_type(codegen, sval,
                                          type_is_signed(value->goo_type), tt);
        }
    }

    codegen_release_before_assign(codegen, binary, target->llvm_value, sval);

    // Store the value into the target's address.
    LLVMBuildStore(codegen->builder, sval, target->llvm_value);

    // Return the stored value
    return value;
}

// `target = value`. Each form of target that needs no address goes first.
ValueInfo* codegen_generate_assign(CodeGenerator* codegen, TypeChecker* checker,
                                   ASTNode* expr) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    ValueInfo* result = NULL;
    if (check_blank_assign(codegen, checker, binary, &result)) { return result; }

    // Go evaluates the value before it finds the address of the target, so a bad
    // index in the value stops the program first.
    if ((binary->left->type != AST_IDENTIFIER) && (binary->right->type != AST_LITERAL) &&
        !codegen_hold_value(codegen, checker, binary->right)) {
        return NULL;
    }

    if (check_map_assign(codegen, checker, expr, &result)) { return result; }

    // Resolve the assignment target's address. Three lvalue forms are
    // supported; each yields a ValueInfo whose llvm_value is a pointer to
    // the storage location (is_lvalue == 1):
    //   - identifier  -> the variable's alloca (codegen_lookup_value)
    //   - field s.x   -> a struct GEP (codegen_generate_selector_expr)
    //   - index a[i]  -> an element GEP (codegen_generate_index_expr)
    // The selector/index read paths already compute and return these GEPs
    // unloaded, so assignment reuses them directly.
    const ValueInfo* target = codegen_emit_lvalue_address(codegen, checker, binary->left);
    if (!target || !target->is_lvalue) {
        codegen_error(codegen, expr->pos,
                      "Assignment target must be an addressable lvalue "
                      "(identifier, field, or index)");
        return NULL;
    }
    if (target->goo_type && target->goo_type->kind == TYPE_NULLABLE) {
        return codegen_assign_nullable(codegen, checker, expr, target);
    }
    if (target->goo_type && type_is_nilable_ref_kind(target->goo_type) &&
        binary->right->type == AST_LITERAL &&
        ((const LiteralNode*)binary->right)->literal_type == TOKEN_NIL) {
        return codegen_assign_nil_reference(codegen, checker, target);
    }
    return codegen_assign_value(codegen, checker, expr, target);
}
#endif
