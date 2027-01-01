// Answers a question about the kind or the shape of one type.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// Comptime value params Task 3 (fix round 2): see the header doc comment.
// Recurses through the wrapper kinds whose inner type a local declaration
// can nest an array under; every other kind is a no-array leaf. (Function
// types are deliberately not recursed: a comptime param cannot appear in a
// function TYPE's array lengths — declare_function_signature resolves
// signatures before any param binding exists, so such a length was already
// rejected at declaration.)
int goo_type_contains_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                return 1;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Comptime value params (fix round 6, C-r5): see the header doc comment.
// Unlike goo_type_contains_array above, this walk must descend into array
// ELEMENTS — `[2][n]int` carries the flag only on the INNER array type.
int goo_type_contains_comptime_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                if (t->data.array.comptime_length) { return 1; }
                t = t->data.array.element_type;
                break;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Type checking utilities

int type_is_integer(const Type* type) {
    if (!type) return 0;
    return type->kind >= TYPE_INT8 && type->kind <= TYPE_UINT64;
}

int type_is_float(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_FLOAT32 || type->kind == TYPE_FLOAT64;
}

int type_is_numeric(const Type* type) {
    return type_is_integer(type) || type_is_float(type);
}

int type_is_signed(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_INT8 || type->kind == TYPE_INT16 ||
           type->kind == TYPE_INT32 || type->kind == TYPE_INT64 ||
           type->kind == TYPE_FLOAT32 || type->kind == TYPE_FLOAT64;
}

int type_is_pointer_like(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_POINTER || type->kind == TYPE_SLICE ||
           type->kind == TYPE_MAP || type->kind == TYPE_CHANNEL ||
           type->kind == TYPE_STRING;
}

// Go-compatible bare-nil kinds (P2.2 option A): pointer, slice, map,
// channel, function — the five kinds with a natural zero/nil LLVM
// representation (see codegen_generate_null_literal) that nil is now
// assignment- and EQ/NE-comparable to. Distinct from type_is_pointer_like
// just above: that one also counts TYPE_STRING (not nilable — a string is
// always a valid, non-nil {ptr,len} even when empty) and omits
// TYPE_FUNCTION (which is nilable). Single source of truth for every
// codegen intercept site that must widen its existing ?T-only nil-literal
// handling to also cover bare-kind nil, so the kind list can't drift
// between call sites.
int type_is_nilable_ref_kind(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_POINTER || type->kind == TYPE_SLICE ||
           type->kind == TYPE_MAP || type->kind == TYPE_CHANNEL ||
           type->kind == TYPE_FUNCTION;
}

int type_is_nullable(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_NULLABLE;
}

int type_is_error_union(const Type* type) {
    if (!type) return 0;
    return type->kind == TYPE_ERROR_UNION;
}

// A Goo v1 `error` value is the nullable pointer tagged name=="error" by
// type_checker_error_type(). Central predicate so .Error() dispatch and fmt
// error-printing recognize errors identically.
int type_is_error(const Type* t) {
    return t && t->name && strcmp(t->name, "error") == 0;
}

// P2.8 T4.2: true for the cascade-suppression marker bound to a name whose
// initializer already failed. See TYPE_POISON's doc comment in types.h.
int type_is_poison(const Type* type) {
    return type && type->kind == TYPE_POISON;
}

// P2.6 (T2): a user-declared `(T, error)` result tuple — the structural shape
// `func f(...) (T, error)` produces (type_from_ast's AST_STRUCT_TYPE case;
// a >=2-field is_result_tuple struct keeps its struct ABI — see ast.h's
// is_result_tuple doc comment). Identified STRUCTURALLY (2 fields, 2nd is
// the `error` interface) rather than via a flag on Type itself: Type carries
// no is_result_tuple bit (only the parser's AST StructTypeNode does), and the
// existing n,err destructure path (type_checker.c's per_name_types build) is
// already purely structural for the identical reason — a plain 2-field user
// struct whose 2nd field happens to be `error`-typed is indistinguishable
// from a function's declared multi-return, and both mechanisms accept it
// uniformly. Central predicate so try/catch (expression_checker.c) and their
// codegen (error_union_codegen.c) recognize the tuple identically.
int type_is_error_result_tuple(const Type* type) {
    return type && type->kind == TYPE_STRUCT &&
           type->data.struct_type.field_count == 2 &&
           type_is_error(type->data.struct_type.fields[1].type);
}

// Why can a value of type `t` not be compared with `==`? Returns NULL when
// `t` is comparable by the value comparator (codegen_get_or_emit_struct_key_eq).
// Otherwise returns the offending leaf type, and sets `*unsupported` to 1 when
// Go accepts that type but the v1 comparator cannot lower it (an interface:
// its dynamic comparison needs the runtime descriptor hop, and a panic on an
// uncomparable dynamic type). A slice, map or func is never comparable in Go,
// so `*unsupported` stays 0 for those.
//
// Comparable kinds: string, bool, char, integers, floats, pointers, channels,
// an array of a comparable element, and a struct whose fields are all
// comparable. A BLANK `_` field still has to be comparable (Go checks the
// field type), although the comparator then skips it.
static const Type* type_uncomparable_part(const Type* t, int* unsupported) {
    if (!t) {
        return t;
    }
    switch (t->kind) {
        case TYPE_STRING: case TYPE_BOOL: case TYPE_CHAR:
        case TYPE_FLOAT32: case TYPE_FLOAT64:
        case TYPE_POINTER: case TYPE_CHANNEL:
            return NULL;
        case TYPE_ARRAY:
            return type_uncomparable_part(t->data.array.element_type, unsupported);
        case TYPE_STRUCT:
            for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
                const Type* bad = type_uncomparable_part(t->data.struct_type.fields[i].type, unsupported);
                if (bad) {
                    return bad;
                }
            }
            return NULL;
        case TYPE_INTERFACE:
            *unsupported = 1;
            return t;
        default:
            return type_is_integer(t) ? NULL : t;
    }
}

const Type* type_struct_uncomparable_field(const Type* type, int* unsupported) {
    int dummy = 0;
    if (!unsupported) {
        unsupported = &dummy;
    }
    *unsupported = 0;
    if (!type || type->kind != TYPE_STRUCT) {
        return type;
    }
    return type_uncomparable_part(type, unsupported);
}

bool type_struct_has_field(const Type* type, const char* name) {
    if (!type || type->kind != TYPE_STRUCT || !name) { return false; }
    GOO_ASSERT(type->data.struct_type.field_count == 0U || type->data.struct_type.fields != NULL);
    for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
        const char* field = type->data.struct_type.fields[i].name;
        if (field && strcmp(field, name) == 0) { return true; }
    }
    return false;
}

// Can a value comparator (`==`) be synthesized for this STRUCT? True iff
// type_struct_uncomparable_field finds nothing: every field (nested struct and
// array element included) is comparator-safe. A slice/map/func/interface
// field is false. Returns 0 for a non-struct.
//
// Callers: (1) codegen's per-type equality synthesis
// (codegen_get_or_emit_type_eq) routes a NON-comparable boxed struct to the
// runtime uncomparable-panic stub rather than emitting an illegal icmp over
// an aggregate field; (2) the switch-tag wall (type_checker.c). The static
// `==` gate (type_check_comparison_op) calls type_struct_uncomparable_field
// directly, because it needs the offending type for its message. The map-key
// path has its own predicate (struct_is_comparable_key, type_checker.c) that
// still defers an array field.
int type_struct_fields_comparable(const Type* type) {
    if (!type || type->kind != TYPE_STRUCT) {
        return 0;
    }
    int unsupported = 0;
    return type_struct_uncomparable_field(type, &unsupported) == NULL;
}
