// The identity of a type, as one string.
//
// `Type.name` is a display name. It is cut at a fixed length, it does not name
// the package, and `[2]T` did not even name a struct T. Code that compared or
// cached by it gave two different types one vtable, one formatter and one
// generic instance. Each of those reads memory with the layout of the wrong
// type, so they must all use type_identity, and none of them the display name.
//
// The rules are Go's (https://go.dev/ref/spec#Type_identity): a declared type
// is identical to itself only, and two type literals are identical when they
// have the same structure.

#include "goo_assert.h"
#include "types.h"
#include "xalloc.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char* text;
    size_t length;
    size_t capacity;
    Type* const* bindings;
    size_t binding_count;
} IdentityText;

static void put_type(IdentityText* out, const Type* t);

static void put(IdentityText* out, const char* s) {
    GOO_ASSERT(s != NULL);
    const size_t n = strlen(s);
    if ((out->length + n + 1U) > out->capacity) {
        out->capacity = (out->length + n + 1U) * 2U;
        out->text = xrealloc(out->text, out->capacity);
    }
    memcpy(&out->text[out->length], s, n + 1U);
    out->length += n;
}

static void put_number(IdentityText* out, size_t n) {
    char digits[24];
    (void)snprintf(digits, sizeof(digits), "%zu", n);
    put(out, digits);
}

static bool is_identifier(const char* s) {
    const char* c = s;
    while (isalnum((unsigned char)*c) || (*c == '_')) {
        c++;
    }
    return (c != s) && (*c == '\0');
}

// The name from the declaration of `t`, or NULL when `t` is a type literal.
// `type L []int` overwrites the display name `[]int` with `L`, and no literal
// of these kinds has a display name that is an identifier.
static const char* declared_name(const Type* t) {
    const char* name = t->name;
    switch (t->kind) {
        case TYPE_STRUCT:
            name = t->data.struct_type.name;
            break;
        case TYPE_ENUM:
            name = t->data.enum_type.name;
            break;
        case TYPE_INTERFACE:
            name = t->data.interface.name;
            break;
        case TYPE_ARRAY:
        case TYPE_SLICE:
        case TYPE_MAP:
        case TYPE_CHANNEL:
        case TYPE_FUNCTION:
        case TYPE_POINTER:
        case TYPE_ERROR_UNION:
        case TYPE_NULLABLE:
            if (name && !is_identifier(name)) {
                name = NULL;
            }
            break;
        default:
            break;
    }
    return name;
}

static void put_struct(IdentityText* out, const Type* t) {
    put(out, t->data.struct_type.is_result_list ? "results{" : "struct{");
    for (size_t i = 0; i < t->data.struct_type.field_count; i++) {
        const StructField* field = &t->data.struct_type.fields[i];
        // `(n int, err error)` and `(int, error)` are the same results.
        if (!t->data.struct_type.is_result_list) {
            put(out, field->is_embedded ? "embed " : "");
            if (field->package) {
                put(out, field->package->import_path);
                put(out, ".");
            }
            put(out, field->name ? field->name : "_");
            put(out, " ");
        }
        put_type(out, field->type);
        put(out, ";");
    }
    put(out, "}");
}

// The checker sorts the methods (sort_interface_methods), so the order in the
// source is not a part of the identity.
static void put_interface(IdentityText* out, const Type* t) {
    put(out, "interface{");
    for (const InterfaceMethod* m = t->data.interface.methods; m; m = m->next) {
        if (m->package) {
            put(out, m->package->import_path);
            put(out, ".");
        }
        put(out, m->name);
        put(out, " ");
        put_type(out, m->type);
        put(out, ";");
    }
    put(out, "}");
}

static void put_function(IdentityText* out, const Type* t) {
    put(out, "func(");
    for (size_t i = 0; i < t->data.function.param_count; i++) {
        put(out, (i > 0U) ? "," : "");
        put_type(out, t->data.function.param_types[i]);
    }
    put(out, t->data.function.is_variadic ? "...)" : ")");
    put_type(out, t->data.function.return_type);
}

static void put_literal(IdentityText* out, const Type* t) {
    switch (t->kind) {
        case TYPE_STRUCT:
            put_struct(out, t);
            break;
        case TYPE_INTERFACE:
            put_interface(out, t);
            break;
        case TYPE_FUNCTION:
            put_function(out, t);
            break;
        case TYPE_ARRAY:
            put(out, "[");
            put_number(out, t->data.array.length);
            put(out, "]");
            put_type(out, t->data.array.element_type);
            break;
        case TYPE_SLICE:
            put(out, "[]");
            put_type(out, t->data.slice.element_type);
            break;
        case TYPE_MAP:
            put(out, "map[");
            put_type(out, t->data.map.key_type);
            put(out, "]");
            put_type(out, t->data.map.value_type);
            break;
        case TYPE_CHANNEL:
            put(out, "chan");
            put_number(out, (size_t)t->data.channel.pattern);
            if (t->data.channel.direction != CHANNEL_BOTH) {
                put(out, (t->data.channel.direction == CHANNEL_SEND_ONLY) ? "send" : "receive");
            }
            put(out, " ");
            put_type(out, t->data.channel.element_type);
            break;
        case TYPE_POINTER:
            put(out, "*");
            put_type(out, t->data.pointer.pointee_type);
            break;
        case TYPE_ERROR_UNION:
            put(out, "!");
            put_type(out, t->data.error_union.value_type);
            break;
        case TYPE_NULLABLE:
            put(out, "?");
            put_type(out, t->data.nullable.base_type);
            break;
        default:
            // No program can write a second type of such a kind.
            put(out, "kind");
            put_number(out, (size_t)t->kind);
            break;
    }
}

// The type that the parameter `t` stands for in the current instance, or `t`.
static const Type* bound_type(const IdentityText* out, const Type* t) {
    const Type* result = t;
    if ((t->kind == TYPE_PARAM) && (t->data.type_param.index >= 0)) {
        const size_t index = (size_t)t->data.type_param.index;
        if ((index < out->binding_count) && out->bindings[index]) {
            result = out->bindings[index];
        }
    }
    return result;
}

// Ends for each program: a type can contain itself only through a declared
// name, and a declared name is written without its content.
static void put_type(IdentityText* out, const Type* t) {
    if (!t) {
        put(out, "void");
        return;
    }
    const Type* type = bound_type(out, t);
    const size_t binding_count = out->binding_count;
    if (type != t) {
        // The bound type comes from the caller of the instance, so a parameter
        // in it is not one of `bindings`: with `U = map[string]T`, T and U can
        // both have the index 0.
        out->binding_count = 0U;
    }
    const char* name = declared_name(type);
    if (!name) {
        put_literal(out, type);
    } else {
        if (type->owner_package) {
            put(out, type->owner_package->import_path);
            put(out, ".");
        }
        put(out, name);
    }
    out->binding_count = binding_count;
}

char* type_identity(const Type* t, Type* const* bindings, size_t binding_count) {
    GOO_ASSERT((binding_count == 0U) || (bindings != NULL));
    IdentityText out = {NULL, 0U, 0U, bindings, binding_count};
    put(&out, "");
    put_type(&out, t);
    return out.text;
}
