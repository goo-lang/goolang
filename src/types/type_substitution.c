// Matches and replaces the type parameters in a type.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// Function generics Task 5: type_substitute and unify_types — the two
// standalone helpers generic-call inference (Task 6) builds on. Neither has a
// caller yet; both are exercised directly once Task 6 wires them into call
// checking. Deliberately Tier-A scoped: only TYPE_PARAM/SLICE/POINTER/FUNCTION
// recurse structurally (TYPE_ARRAY/TYPE_MAP are not — the Tier-A goldens only
// exercise slice/pointer/function/scalar generics), everything else is a
// concrete type handled via type_equals/identity.

// A function with more than one result has an ANONYMOUS struct as its return
// type, with fields _0, _1, ... (declare_function_signature). Its T must be
// replaced like a single result's, or `a, ok := Two(int64(5))` binds a to
// the type parameter itself and codegen has no LLVM type to load it as
// (issue #538). A NAMED struct is a declared type: Goo has no generic type
// declarations, so it holds no TYPE_PARAM and is shared unchanged. A tuple
// with no field to replace is shared unchanged too, so type identity holds
// for every non-generic call.
// Fix round 7 (I-r6): does `t` contain a TYPE_PARAM anywhere in its
// structure? Checker-side sibling of the monomorphizer's static
// args_contain_typeparam (monomorphize.c), which calls it, so that both agree
// with type_substitute on the shapes that can hold a parameter. Used by
// type_check_generic_call to detect a parameter position that would BIND a
// type parameter from an argument (as opposed to a fully concrete position).
// Non-static (declared in types.h): sub-project 2 reuses it from
// type_checker.c's declare_function_signature for the `comptime n T`
// declaration wall — see that call site's comment for why. It lives here,
// next to type_substitute, which also calls it: a target that links types.c
// without expression_checker.c (shim_signatures_test) must still link.
int type_contains_type_param(const Type* t) {
    if (!t) {
        return 0;
    }
    switch (t->kind) {
        case TYPE_PARAM:
            return 1;
        case TYPE_SLICE:
            return type_contains_type_param(t->data.slice.element_type);
        case TYPE_POINTER:
            return type_contains_type_param(t->data.pointer.pointee_type);
        case TYPE_ARRAY:
            return type_contains_type_param(t->data.array.element_type);
        case TYPE_MAP:
            return type_contains_type_param(t->data.map.key_type) ||
                   type_contains_type_param(t->data.map.value_type);
        case TYPE_CHANNEL:
            return type_contains_type_param(t->data.channel.element_type);
        case TYPE_ERROR_UNION:
            return type_contains_type_param(t->data.error_union.value_type);
        case TYPE_NULLABLE:
            return type_contains_type_param(t->data.nullable.base_type);
        case TYPE_STRUCT: {
            // Only a literal: a declaration cannot name a type parameter, and
            // a declared struct can contain itself.
            const size_t count = t->data.struct_type.name ? 0U : t->data.struct_type.field_count;
            for (size_t i = 0U; i < count; i++) {
                if (type_contains_type_param(t->data.struct_type.fields[i].type)) {
                    return 1;
                }
            }
            return 0;
        }
        case TYPE_FUNCTION: {
            for (size_t i = 0U; i < t->data.function.param_count; i++) {
                if (type_contains_type_param(t->data.function.param_types[i])) {
                    return 1;
                }
            }
            return type_contains_type_param(t->data.function.return_type);
        }
        default:
            return 0;
    }
}

static Type* substitute_result_tuple(Type* t, Type** bindings, size_t n) {
    GOO_ASSERT(t != NULL && t->kind == TYPE_STRUCT);
    const size_t fc = t->data.struct_type.field_count;
    // Read the fields through t: a pointer-to-const alias of them made
    // cppcheck 2.13 (CI) report MISRA 11.8 where t->data.struct_type.fields[i].type was passed on.
    if (fc == 0U || t->data.struct_type.fields == NULL) {
        return t;
    }

    Type** subs = calloc(fc, sizeof(Type*));
    if (!subs) {
        return t;
    }
    for (size_t i = 0U; i < fc; i++) {
        subs[i] = type_substitute(t->data.struct_type.fields[i].type, bindings, n);
    }

    Type* r = type_new(TYPE_STRUCT);
    StructField* fields = r ? calloc(fc, sizeof(StructField)) : NULL;
    if (!fields) {
        free(r);
        free(subs);
        return t;
    }
    for (size_t i = 0U; i < fc; i++) {
        fields[i] = t->data.struct_type.fields[i];
        fields[i].name = t->data.struct_type.fields[i].name ? types_str_dup(t->data.struct_type.fields[i].name) : NULL;
        fields[i].type = subs[i];
    }
    free(subs);
    r->data.struct_type.fields = fields;
    r->data.struct_type.field_count = fc;
    r->data.struct_type.name = NULL;
    r->data.struct_type.is_result_list = t->data.struct_type.is_result_list;
    r->size = t->size;
    r->align = t->align;
    return r;
}

static Type* substitute_array(Type* t, Type** bindings, size_t n) {
    Type* element = type_substitute(t->data.array.element_type, bindings, n);
    Type* array = type_array(element, t->data.array.length);
    if (array) {
        array->data.array.comptime_length = t->data.array.comptime_length;
    }
    return array;
}

// Returns a new Type* with every TYPE_PARAM of index i < n replaced by
// bindings[i], recursing through the type literals of
// type_contains_type_param. A TYPE_PARAM with no
// binding (index out of range, or bindings[i] NULL) is returned as-is —
// callers see an un-substituted param rather than a silent NULL.
//
// A type with no TYPE_PARAM in it comes back as the same object. A copy loses
// what only the original has: the name of a declared `type L []int`, or that
// an anonymous struct is `error`.
Type* type_substitute(Type* t, Type** bindings, size_t n) {
    if (!t || !type_contains_type_param(t)) {
        return t;
    }
    switch (t->kind) {
        case TYPE_PARAM: {
            int i = t->data.type_param.index;
            if (i >= 0 && (size_t)i < n && bindings[i]) return bindings[i];
            return t;
        }
        case TYPE_SLICE:
            return type_slice(type_substitute(t->data.slice.element_type, bindings, n));
        case TYPE_POINTER:
            return type_pointer(type_substitute(t->data.pointer.pointee_type, bindings, n));
        case TYPE_FUNCTION: {
            size_t pc = t->data.function.param_count;
            Type** ps = pc ? calloc(pc, sizeof(Type*)) : NULL;
            for (size_t i = 0; i < pc; i++)
                ps[i] = type_substitute(t->data.function.param_types[i], bindings, n);
            Type* r = type_substitute(t->data.function.return_type, bindings, n);
            Type* ft = type_function(ps, pc, r);
            if (ft) ft->data.function.is_variadic = t->data.function.is_variadic;
            return ft;
        }
        case TYPE_ARRAY:
            return substitute_array(t, bindings, n);
        case TYPE_MAP:
            return type_map(type_substitute(t->data.map.key_type, bindings, n),
                            type_substitute(t->data.map.value_type, bindings, n));
        case TYPE_CHANNEL: {
            Type* element = type_substitute(t->data.channel.element_type, bindings, n);
            return (t->data.channel.direction == CHANNEL_BOTH)
                       ? type_channel(element, t->data.channel.pattern)
                       : type_directed_channel(element, t->data.channel.direction);
        }
        case TYPE_ERROR_UNION:
            return type_error_union(type_substitute(t->data.error_union.value_type, bindings, n),
                                    t->data.error_union.error_type);
        case TYPE_NULLABLE:
            return type_nullable(type_substitute(t->data.nullable.base_type, bindings, n));
        case TYPE_STRUCT:
            return substitute_result_tuple(t, bindings, n);
        default:
            return t; // concrete types are shared unchanged
    }
}

// Structurally matches param (may contain TYPE_PARAM) against concrete arg,
// writing inferred concrete types into bindings[index]. Returns 1 on success;
// 0 on a structural mismatch (differing kind/shape) or a conflicting binding
// (bindings[i] already set to a type that isn't type_equals to arg).
int unify_types(Type* param, Type* arg, Type** bindings, size_t n) {
    if (!param || !arg) return 0;
    if (param->kind == TYPE_PARAM) {
        int i = param->data.type_param.index;
        if (i < 0 || (size_t)i >= n) return 0;
        if (bindings[i]) return type_equals(bindings[i], arg);
        bindings[i] = arg;
        return 1;
    }
    if (param->kind != arg->kind) return 0;
    switch (param->kind) {
        case TYPE_SLICE:
            return unify_types(param->data.slice.element_type,
                               arg->data.slice.element_type, bindings, n);
        case TYPE_POINTER:
            return unify_types(param->data.pointer.pointee_type,
                               arg->data.pointer.pointee_type, bindings, n);
        case TYPE_FUNCTION: {
            if (param->data.function.param_count != arg->data.function.param_count)
                return 0;
            for (size_t i = 0; i < param->data.function.param_count; i++)
                if (!unify_types(param->data.function.param_types[i],
                                 arg->data.function.param_types[i], bindings, n))
                    return 0;
            return unify_types(param->data.function.return_type,
                               arg->data.function.return_type, bindings, n);
        }
        default:
            return type_equals(param, arg);
    }
}
