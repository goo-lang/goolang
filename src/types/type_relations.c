// Decides how two types relate: equal, assignable, or lacking a method.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// A struct, an interface and an enum can be a declared type, which is equal to
// itself only. The checker can make more than one object for one declaration.
static bool same_identity(const Type* a, const Type* b) {
    if (a == b) {
        return true;
    }
    char* a_id = type_identity(a, NULL, 0U);
    char* b_id = type_identity(b, NULL, 0U);
    const bool same = strcmp(a_id, b_id) == 0;
    free(a_id);
    free(b_id);
    return same;
}

int type_equals(const Type* a, const Type* b) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind) return 0;
    
    switch (a->kind) {
        case TYPE_ARRAY:
            return a->data.array.length == b->data.array.length &&
                   type_equals(a->data.array.element_type, b->data.array.element_type);
        
        case TYPE_SLICE:
            return type_equals(a->data.slice.element_type, b->data.slice.element_type);
        
        case TYPE_MAP:
            return type_equals(a->data.map.key_type, b->data.map.key_type) &&
                   type_equals(a->data.map.value_type, b->data.map.value_type);
        
        case TYPE_CHANNEL:
            return a->data.channel.pattern == b->data.channel.pattern &&
                   a->data.channel.direction == b->data.channel.direction &&
                   type_equals(a->data.channel.element_type, b->data.channel.element_type);
        
        case TYPE_POINTER:
            return type_equals(a->data.pointer.pointee_type, b->data.pointer.pointee_type);
        
        case TYPE_REFERENCE:
            return a->data.reference.is_mutable == b->data.reference.is_mutable &&
                   type_equals(a->data.reference.referenced_type, b->data.reference.referenced_type);
        
        case TYPE_ERROR_UNION:
            return type_equals(a->data.error_union.value_type, b->data.error_union.value_type) &&
                   type_equals(a->data.error_union.error_type, b->data.error_union.error_type);
        
        case TYPE_NULLABLE:
            return type_equals(a->data.nullable.base_type, b->data.nullable.base_type);
        
        case TYPE_QUALIFIED:
            return a->data.qualified.ownership == b->data.qualified.ownership &&
                   a->data.qualified.mutability == b->data.qualified.mutability &&
                   type_equals(a->data.qualified.base_type, b->data.qualified.base_type);
        
        case TYPE_PARAM:
            return strcmp(a->data.type_param.name, b->data.type_param.name) == 0 &&
                   a->data.type_param.index == b->data.type_param.index;
        
        case TYPE_PARAM_HKT:
            return strcmp(a->data.hkt_param.name, b->data.hkt_param.name) == 0 &&
                   a->data.hkt_param.index == b->data.hkt_param.index &&
                   a->data.hkt_param.arity == b->data.hkt_param.arity;
        
        case TYPE_CONSTRUCTOR:
            return strcmp(a->data.constructor.name, b->data.constructor.name) == 0 &&
                   a->data.constructor.arity == b->data.constructor.arity;
        
        case TYPE_APPLICATION:
            if (!type_equals(a->data.application.constructor, b->data.application.constructor))
                return 0;
            if (a->data.application.arg_count != b->data.application.arg_count)
                return 0;
            for (size_t i = 0; i < a->data.application.arg_count; i++) {
                if (!type_equals(a->data.application.arguments[i], b->data.application.arguments[i]))
                    return 0;
            }
            return 1;

        case TYPE_FUNCTION:
            // Signature equality: same arity, each param type, return type,
            // and variadic flag. Without this arm the switch's default (any
            // two same-kind types are equal) made every func value type
            // compatible with every other, e.g. `func(int) int` accepted
            // where `func(string) bool` was expected.
            if (a->data.function.is_variadic != b->data.function.is_variadic)
                return 0;
            if (a->data.function.param_count != b->data.function.param_count)
                return 0;
            for (size_t i = 0; i < a->data.function.param_count; i++) {
                if (!type_equals(a->data.function.param_types[i], b->data.function.param_types[i]))
                    return 0;
            }
            return type_equals(a->data.function.return_type, b->data.function.return_type);

        case TYPE_STRUCT:
        case TYPE_INTERFACE:
        case TYPE_ENUM:
            return same_identity(a, b);

        default:
            return 1;  // Basic types are equal if kinds match
    }
}

// True if two interface-method function types have identical signatures.
// Both carry NO receiver (unlike a registered concrete method, whose params[0]
// is the receiver — see type_interface_satisfied), so params line up directly.
// A missing return type and TYPE_VOID are treated as equivalent.
static bool interface_method_sig_equals(const Type* have, const Type* want) {
    if (!have || (have->kind != TYPE_FUNCTION) || !want || (want->kind != TYPE_FUNCTION) ||
        (have->data.function.param_count != want->data.function.param_count) ||
        (have->data.function.is_variadic != want->data.function.is_variadic)) {
        return false;
    }
    for (size_t i = 0; i < want->data.function.param_count; i++) {
        if (!type_equals(have->data.function.param_types[i], want->data.function.param_types[i])) {
            return false;
        }
    }
    const Type* have_result = have->data.function.return_type;
    const Type* want_result = want->data.function.return_type;
    const bool have_void = !have_result || (have_result->kind == TYPE_VOID);
    const bool want_void = !want_result || (want_result->kind == TYPE_VOID);
    if (have_void || want_void) {
        return have_void && want_void;
    }
    return type_equals(have_result, want_result) != 0;
}

const InterfaceMethod* type_interface_missing(const Type* have, const Type* want) {
    GOO_ASSERT((want != NULL) && (want->kind == TYPE_INTERFACE));
    const bool has_methods = have && (have->kind == TYPE_INTERFACE);
    for (const InterfaceMethod* w = want->data.interface.methods; w; w = w->next) {
        const InterfaceMethod* h = has_methods ? have->data.interface.methods : NULL;
        // A name match is not enough: the signatures must be identical, or a
        // same-named method with a different arity/type would miscompile at the
        // call.
        while (h && ((strcmp(h->name, w->name) != 0) || (h->package != w->package) ||
                     !interface_method_sig_equals(h->type, w->type))) {
            h = h->next;
        }
        if (!h) {
            return w;
        }
    }
    return NULL;
}

bool type_struct_fields_equal(const Type* a, const Type* b) {
    GOO_ASSERT((a->kind == TYPE_STRUCT) && (b->kind == TYPE_STRUCT));
    if (type_is_result_list(a) || type_is_result_list(b) ||
        (a->data.struct_type.field_count != b->data.struct_type.field_count)) {
        return false;
    }
    for (size_t i = 0; i < a->data.struct_type.field_count; i++) {
        const StructField* x = &a->data.struct_type.fields[i];
        const StructField* y = &b->data.struct_type.fields[i];
        if ((x->is_embedded != y->is_embedded) || (strcmp(x->name, y->name) != 0) ||
            (x->package != y->package) || !type_equals(x->type, y->type)) {
            return false;
        }
    }
    return true;
}

// Go assigns a struct type literal to a declared struct with the same fields,
// and the reverse. Two declared structs are never assignable.
static bool struct_literal_matches(const Type* a, const Type* b) {
    const bool declared = a->data.struct_type.name && b->data.struct_type.name;
    return !declared && type_struct_fields_equal(a, b);
}

int type_compatible(const Type* from, const Type* to) {
    if (type_equals(from, to)) return 1;
    if (!from || !to) {
        return 0;
    }

    if ((from->kind == TYPE_INTERFACE) && (to->kind == TYPE_INTERFACE)) {
        return type_interface_missing(from, to) == NULL;
    }
    if ((from->kind == TYPE_STRUCT) && (to->kind == TYPE_STRUCT)) {
        return struct_literal_matches(from, to);
    }
    if ((from->kind == TYPE_CHANNEL) && (to->kind == TYPE_CHANNEL)) {
        // A channel with both directions converts to one with fewer, never the reverse.
        return (from->data.channel.direction == CHANNEL_BOTH) &&
               (from->data.channel.pattern == to->data.channel.pattern) &&
               type_equals(from->data.channel.element_type, to->data.channel.element_type);
    }
    
    // Handle implicit conversions
    if (type_is_numeric(from) && type_is_numeric(to)) {
        // Reject implicit FLOAT -> INT: codegen has no narrowing/truncation
        // path for this direction, so an accepted float->int assignment
        // silently bit-stores the float's raw bit pattern into the int slot
        // (`var i int64 = float32(2.5)` produced 1075838976, not 2) instead
        // of converting the value. int->float and float->float stay
        // permitted (PR #99 probes depend on int->float: `var y float64 =
        // x`, `[]float64{1, 2.5}`); an explicit conversion (`int64(g)`) is
        // still the way to get a float->int narrowing.
        if (type_is_float(from) && type_is_integer(to)) {
            return 0;
        }
        // Allow numeric conversions (with potential warnings)
        return 1;
    }
    
    // Handle nullable types
    if (to->kind == TYPE_NULLABLE) {
        // nil literal (TYPE_UNKNOWN) is assignable to any nullable type.
        if (from->kind == TYPE_UNKNOWN) return 1;
        return type_compatible(from, to->data.nullable.base_type);
    }

    // Go-compatible bare nil (P2.2 option A): nil literal (TYPE_UNKNOWN) is
    // assignable to any of the five kinds that have a natural zero/nil LLVM
    // representation (codegen materializes it per-kind; see
    // codegen_generate_null_literal). This is a SEPARATE path from the ?T
    // tag-nil arm above: that one sets an is_null flag on a {i1,T} wrapper,
    // this one is a bare zero value with no tag at all — never conflate the
    // two (a `?*T = nil` must keep hitting the TYPE_NULLABLE arm above, not
    // this one).
    if (from->kind == TYPE_UNKNOWN && type_is_nilable_ref_kind(to)) {
        return 1;
    }

    // Handle ownership qualifiers
    if (from->kind == TYPE_QUALIFIED && to->kind == TYPE_QUALIFIED) {
        return type_compatible(from->data.qualified.base_type, to->data.qualified.base_type);
    }
    
    return 0;
}
