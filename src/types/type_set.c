#include "src/types/type_set.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "xalloc.h"

static_assert((int)TYPE_COUNT <= 64, "a TypeSet has one bit for each kind");

static uint64_t kind_bit(TypeKind kind) {
    return UINT64_C(1) << (unsigned)kind;
}

static bool is_ordered_kind(const Type* type) {
    return type_is_integer(type) || type_is_float(type) || (type->kind == TYPE_STRING);
}

bool type_set_add(TypeSet* set, const Type* basic, bool tilde) {
    if (!is_ordered_kind(basic) && (basic->kind != TYPE_BOOL)) {
        return false;
    }
    set->predeclared |= kind_bit(basic->kind);
    if (tilde) {
        set->defined |= kind_bit(basic->kind);
    }
    if (!is_ordered_kind(basic)) {
        set->has_unordered = true;
    }
    return true;
}

Type* type_set_comparable(void) {
    static const TypeKind kinds[] = {
        TYPE_BOOL,   TYPE_INT8,   TYPE_INT16,  TYPE_INT32,   TYPE_INT64,   TYPE_UINT8,
        TYPE_UINT16, TYPE_UINT32, TYPE_UINT64, TYPE_FLOAT32, TYPE_FLOAT64, TYPE_STRING,
        TYPE_CHAR,   TYPE_POINTER, TYPE_CHANNEL, TYPE_STRUCT,
    };
    uint64_t permitted = 0U;
    for (size_t i = 0U; i < (sizeof(kinds) / sizeof(kinds[0])); i++) {
        permitted |= kind_bit(kinds[i]);
    }
    Type* type = type_new(TYPE_INTERFACE);
    type->data.interface.name = xstrdup("comparable");
    type->data.interface.type_set = (TypeSet){.is_restricted = true,
                                              .has_unordered = true,
                                              .predeclared = permitted,
                                              .defined = permitted};
    return type;
}

static const TypeSet* set_of(const Type* type) {
    const bool has_set = type && (type->kind == TYPE_INTERFACE) &&
                         type->data.interface.type_set.is_restricted;
    return has_set ? &type->data.interface.type_set : NULL;
}

bool type_is_type_set(const Type* type) {
    return set_of(type) != NULL;
}

// type_equals takes `type ID int` for int, so this compares the identities.
static bool is_predeclared(const TypeChecker* checker, const Type* type) {
    char* own = type_identity(type, NULL, 0U);
    char* builtin = type_identity(type_checker_get_builtin(checker, type->kind), NULL, 0U);
    const bool same = strcmp(own, builtin) == 0;
    free(own);
    free(builtin);
    return same;
}

bool type_set_contains(const TypeChecker* checker, const Type* constraint, const Type* arg) {
    const TypeSet* want = set_of(constraint);
    if (!want) {
        return true;
    }
    if (arg->kind == TYPE_PARAM) {
        const TypeSet* have = set_of(arg->data.type_param.constraint);
        return have && ((have->predeclared & ~want->predeclared) == 0U) &&
               ((have->defined & ~want->defined) == 0U);
    }
    // Only comparable has the structs, and not those with a field that == cannot compare.
    if ((arg->kind == TYPE_STRUCT) && !type_struct_fields_comparable(arg)) {
        return false;
    }
    const uint64_t permitted = is_predeclared(checker, arg) ? want->predeclared : want->defined;
    return (permitted & kind_bit(arg->kind)) != 0U;
}

bool type_set_awaits(const Type* constraint, const Type* arg) {
    const TypeSet* set = set_of(constraint);
    const bool is_comparable = set && ((set->predeclared & kind_bit(TYPE_STRUCT)) != 0U);
    return is_comparable && ((arg->kind == TYPE_INTERFACE) || (arg->kind == TYPE_ARRAY) ||
                             type_is_error(arg));
}

bool type_set_is_ordered(const Type* constraint) {
    const TypeSet* set = set_of(constraint);
    return set && !set->has_unordered;
}

bool type_set_is_comparable(const Type* constraint) {
    return set_of(constraint) != NULL;
}
