#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

// Helper function to duplicate strings
static char* str_dup(const char* str) {
    if (!str) return NULL;
    size_t len = strlen(str);
    char* dup = malloc(len + 1);
    if (dup) {
        strcpy(dup, str);
    }
    return dup;
}

// Type creation functions

Type* type_new(TypeKind kind) {
    Type* type = xmalloc(sizeof(Type));
    if (!type) return NULL;
    
    memset(type, 0, sizeof(Type));
    type->kind = kind;
    type->name = NULL;
    
    return type;
}

Type* type_void(void) {
    Type* type = type_new(TYPE_VOID);
    if (type) {
        type->size = 0;
        type->align = 1;
        type->name = str_dup("void");
    }
    return type;
}

Type* type_bool(void) {
    Type* type = type_new(TYPE_BOOL);
    if (type) {
        type->size = 1;
        type->align = 1;
        type->name = str_dup("bool");
    }
    return type;
}

// P2.8 T4.2: the cascade-suppression marker bound to a name whose
// initializer already failed (see register_declared_names_after_failure).
// Zero size/no real representation — it must never reach codegen, since any
// diagnostic at all fails type_check_program and codegen never runs.
Type* type_poison(void) {
    Type* type = type_new(TYPE_POISON);
    if (type) {
        type->size = 0;
        type->align = 1;
        type->name = str_dup("<poisoned>");
    }
    return type;
}

Type* type_int(int bits, int is_signed) {
    TypeKind kind;
    const char* name;
    
    switch (bits) {
        case 8:
            kind = is_signed ? TYPE_INT8 : TYPE_UINT8;
            name = is_signed ? "int8" : "uint8";
            break;
        case 16:
            kind = is_signed ? TYPE_INT16 : TYPE_UINT16;
            name = is_signed ? "int16" : "uint16";
            break;
        case 32:
            kind = is_signed ? TYPE_INT32 : TYPE_UINT32;
            name = is_signed ? "int32" : "uint32";
            break;
        case 64:
            kind = is_signed ? TYPE_INT64 : TYPE_UINT64;
            name = is_signed ? "int64" : "uint64";
            break;
        default:
            return NULL;
    }
    
    Type* type = type_new(kind);
    if (type) {
        type->size = bits / 8;
        type->align = bits / 8;
        type->name = str_dup(name);
    }
    return type;
}

Type* type_float(int bits) {
    TypeKind kind;
    const char* name;
    
    switch (bits) {
        case 32:
            kind = TYPE_FLOAT32;
            name = "float32";
            break;
        case 64:
            kind = TYPE_FLOAT64;
            name = "float64";
            break;
        default:
            return NULL;
    }
    
    Type* type = type_new(kind);
    if (type) {
        type->size = bits / 8;
        type->align = bits / 8;
        type->name = str_dup(name);
    }
    return type;
}

Type* type_string_type(void) {
    Type* type = type_new(TYPE_STRING);
    if (type) {
        type->size = sizeof(void*);  // String is a pointer to data
        type->align = sizeof(void*);
        type->name = str_dup("string");
    }
    return type;
}

Type* type_char(void) {
    Type* type = type_new(TYPE_CHAR);
    if (type) {
        type->size = 1;
        type->align = 1;
        type->name = str_dup("char");
    }
    return type;
}

Type* type_array(Type* element_type, size_t length) {
    if (!element_type) return NULL;
    
    Type* type = type_new(TYPE_ARRAY);
    if (type) {
        type->data.array.element_type = element_type;
        type->data.array.length = length;
        type->size = element_type->size * length;
        type->align = element_type->align;
        
        // Create name like "[10]int"
        char* name = malloc(64);
        if (name) {
            snprintf(name, 64, "[%zu]%s", length, type_to_string(element_type));
            type->name = name;
        }
    }
    return type;
}

// Comptime value params (fix round 6, M-r5c): mark `t` as a comptime-length
// array AND rewrite its display name so template-time diagnostics never
// print the meaningless placeholder length ("[1]int64") — the dimension
// renders as the comptime parameter's name when the length expression is a
// plain identifier (`[n]int64`), or "[comptime]" for a compound length
// expression (`[n+1]...`). Safe to rewrite: type_equals compares arrays
// STRUCTURALLY (length + element), never by name, and the name is this
// type's own malloc from type_array.
void type_array_mark_comptime(Type* t, ASTNode* length_expr) {
    if (!t || t->kind != TYPE_ARRAY) return;
    t->data.array.comptime_length = 1;
    const char* dim = (length_expr && length_expr->type == AST_IDENTIFIER &&
                       ((IdentifierNode*)length_expr)->name)
                          ? ((IdentifierNode*)length_expr)->name
                          : "comptime";
    const char* elem = t->data.array.element_type ? type_to_string(t->data.array.element_type) : "?";
    size_t cap = strlen(dim) + strlen(elem) + 3;
    char* name = malloc(cap);
    if (!name) return; // keep the old (placeholder-length) name on OOM
    snprintf(name, cap, "[%s]%s", dim, elem);
    free(t->name);
    t->name = name;
}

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

Type* type_slice(Type* element_type) {
    if (!element_type) return NULL;
    
    Type* type = type_new(TYPE_SLICE);
    if (type) {
        type->data.slice.element_type = element_type;
        type->size = sizeof(void*) + sizeof(size_t) + sizeof(size_t);  // ptr + len + cap
        type->align = sizeof(void*);
        
        // Create name like "[]int". Render via type_to_string, not bare
        // ->name: structs keep their declared name in data.struct_type.name
        // and have a NULL ->name, so the bare field rendered every []Struct
        // as "[]?" in diagnostics (P2.8 sibling-constructor rendering pass;
        // see type_nullable above for the original fix this mirrors).
        char* name = malloc(64);
        if (name) {
            snprintf(name, 64, "[]%s", type_to_string(element_type));
            type->name = name;
        }
    }
    return type;
}

Type* type_map(Type* key_type, Type* value_type) {
    if (!key_type || !value_type) return NULL;

    Type* type = type_new(TYPE_MAP);
    if (type) {
        type->data.map.key_type = key_type;
        type->data.map.value_type = value_type;
        type->size = sizeof(void*);  // Map is a pointer to internal structure
        type->align = sizeof(void*);

        // Create name like "map[string]int". type_to_string, not bare
        // ->name — see type_slice above (P2.8 sibling-constructor pass).
        char* name = malloc(128);
        if (name) {
            snprintf(name, 128, "map[%s]%s",
                    type_to_string(key_type),
                    type_to_string(value_type));
            type->name = name;
        }
    }
    return type;
}

static bool is_receive_only(const Type* type) {
    return (type->kind == TYPE_CHANNEL) && (type->data.channel.direction == CHANNEL_RECEIVE_ONLY);
}

Type* type_channel(Type* element_type, ChannelPattern pattern) {
    if (!element_type) return NULL;
    
    Type* type = type_new(TYPE_CHANNEL);
    if (type) {
        type->data.channel.element_type = element_type;
        type->data.channel.pattern = pattern;
        type->data.channel.endpoint = NULL;
        type->size = sizeof(void*);  // Channel is a pointer
        type->align = sizeof(void*);
        
        // Create name like "chan int" or "pub chan Message"
        const char* pattern_str = "";
        switch (pattern) {
            case CHAN_PATTERN_PUB: pattern_str = "pub "; break;
            case CHAN_PATTERN_SUB: pattern_str = "sub "; break;
            case CHAN_PATTERN_REQ: pattern_str = "req "; break;
            case CHAN_PATTERN_REP: pattern_str = "rep "; break;
            case CHAN_PATTERN_PUSH: pattern_str = "push "; break;
            case CHAN_PATTERN_PULL: pattern_str = "pull "; break;
            default: break;
        }
        
        char* name = malloc(128);
        if (name) {
            // `chan <-chan T` is a different type: a send-only channel of `chan T`.
            snprintf(name, 128, is_receive_only(element_type) ? "%schan (%s)" : "%schan %s", pattern_str,
                    type_to_string(element_type));
            type->name = name;
        }
    }
    return type;
}

Type* type_directed_channel(Type* element_type, ChannelDirection direction) {
    Type* type = type_channel(element_type, CHAN_PATTERN_BASIC);
    if (!type || (direction == CHANNEL_BOTH)) {
        return type;
    }
    type->data.channel.direction = direction;
    const char* element = type_to_string(element_type);
    const size_t size = strlen(element) + sizeof("chan<- ");
    char* name = xmalloc(size);
    (void)snprintf(name, size, "%s%s", (direction == CHANNEL_SEND_ONLY) ? "chan<- " : "<-chan ", element);
    free(type->name);
    type->name = name;
    return type;
}

Type* type_function(Type** param_types, size_t param_count, Type* return_type) {
    Type* type = type_new(TYPE_FUNCTION);
    if (type) {
        // Allocate and copy the parameter types array to avoid double-free issues
        if (param_count > 0 && param_types) {
            type->data.function.param_types = malloc(param_count * sizeof(Type*));
            if (!type->data.function.param_types) {
                free(type);
                return NULL;
            }
            memcpy(type->data.function.param_types, param_types, param_count * sizeof(Type*));
        } else {
            type->data.function.param_types = NULL;
        }
        type->data.function.param_count = param_count;
        type->data.function.return_type = return_type;
        type->data.function.is_variadic = 0;
        type->size = sizeof(void*);  // Function is a pointer
        type->align = sizeof(void*);

        // Create name like "func(int, int) int" (param type names comma-
        // joined; " " + return-type name suffix only when non-void) — same
        // exact-size-then-strcpy/strcat idiom the removed type_application
        // used for "Vec<int>". Every TYPE_FUNCTION used to get the literal name "func", so
        // type_to_string (which just returns type->name) rendered every
        // signature identically — a func(int,int)int assigned to a
        // func(int)int var reported "Cannot assign func to func" instead of
        // naming the actual mismatch.
        //
        // Param/return names render via type_to_string, not bare ->name (P2.8
        // sibling-constructor pass): structs carry their declared name in
        // data.struct_type.name and have a NULL ->name, so a func(Node) int
        // otherwise rendered as "func(?) int". A NULL param_types[i] entry
        // (defensive only — never produced by the parser) still falls back
        // to "?" rather than type_to_string's "null", to keep the fallback
        // glyph consistent with the historical local convention here.
        int has_return = return_type && return_type->kind != TYPE_VOID;
        size_t name_size = strlen("func()") + 1;
        for (size_t i = 0; i < param_count; i++) {
            if (i > 0) name_size += 2;  // ", "
            name_size += strlen(param_types[i] ? type_to_string(param_types[i]) : "?");
        }
        if (has_return) {
            name_size += 1 + strlen(type_to_string(return_type));  // " " + name
        }
        char* name = malloc(name_size);
        if (name) {
            strcpy(name, "func(");
            for (size_t i = 0; i < param_count; i++) {
                if (i > 0) strcat(name, ", ");
                strcat(name, param_types[i] ? type_to_string(param_types[i]) : "?");
            }
            strcat(name, ")");
            if (has_return) {
                strcat(name, " ");
                strcat(name, type_to_string(return_type));
            }
            type->name = name;
        } else {
            type->name = str_dup("func");  // OOM fallback
        }
    }
    return type;
}

// Moved here from expression_checker.c, where it was static, when codegen
// became a second consumer (the bound-thunk path could not rely on the
// checker having stripped anything). See include/types.h for the contract.
Type* type_strip_receiver(Type* method_type) {
    if (!method_type || method_type->kind != TYPE_FUNCTION) return NULL;
    size_t recv_count = method_type->data.function.param_count;
    if (recv_count == 0) return NULL;  // invariant violation: every method has a receiver
    size_t stripped_count = recv_count - 1;
    Type** stripped_params = stripped_count > 0
        ? &method_type->data.function.param_types[1] : NULL;
    Type* stripped = type_function(stripped_params, stripped_count,
                                   method_type->data.function.return_type);
    if (stripped) stripped->data.function.is_variadic = method_type->data.function.is_variadic;
    return stripped;
}

Type* type_pointer(Type* pointee_type) {
    if (!pointee_type) return NULL;
    
    Type* type = type_new(TYPE_POINTER);
    if (type) {
        type->data.pointer.pointee_type = pointee_type;
        type->size = sizeof(void*);
        type->align = sizeof(void*);
        
        // Create name like "*int". type_to_string, not bare ->name — see
        // type_slice above (P2.8 sibling-constructor rendering pass): a
        // *Struct otherwise rendered as "*?" since structs carry their name
        // in data.struct_type.name, not the shared ->name field.
        char* name = malloc(64);
        if (name) {
            snprintf(name, 64, "*%s", type_to_string(pointee_type));
            type->name = name;
        }
    }
    return type;
}

Type* type_reference(Type* referenced_type, int is_mutable) {
    if (!referenced_type) return NULL;

    Type* type = type_new(TYPE_REFERENCE);
    if (type) {
        type->data.reference.referenced_type = referenced_type;
        type->data.reference.is_mutable = is_mutable;
        type->size = sizeof(void*);
        type->align = sizeof(void*);

        // Create name like "&int" or "mut &int". type_to_string, not bare
        // ->name — see type_slice above (P2.8 sibling-constructor pass).
        char* name = malloc(80);
        if (name) {
            if (is_mutable) {
                snprintf(name, 80, "mut &%s", type_to_string(referenced_type));
            } else {
                snprintf(name, 80, "&%s", type_to_string(referenced_type));
            }
            type->name = name;
        }
    }
    return type;
}

// Goo extension types

Type* type_error_union(Type* value_type, Type* error_type) {
    if (!value_type) return NULL;
    
    Type* type = type_new(TYPE_ERROR_UNION);
    if (type) {
        type->data.error_union.value_type = value_type;
        type->data.error_union.error_type = error_type;  // Can be NULL for default error
        
        // Error union needs space for both value and error indicator
        type->size = value_type->size + sizeof(int);  // value + error flag
        type->align = (value_type->align > sizeof(int)) ? value_type->align : sizeof(int);
        
        // Create name like "!int". type_to_string, not bare ->name — see
        // type_slice above (P2.8 sibling-constructor pass): a !Struct
        // otherwise rendered as "!?".
        char* name = malloc(64);
        if (name) {
            snprintf(name, 64, "!%s", type_to_string(value_type));
            type->name = name;
        }
    }
    return type;
}

Type* type_nullable(Type* base_type) {
    if (!base_type) return NULL;
    
    Type* type = type_new(TYPE_NULLABLE);
    if (type) {
        type->data.nullable.base_type = base_type;
        
        // Nullable type needs space for value + null indicator
        type->size = base_type->size + sizeof(char);  // value + null flag
        type->align = base_type->align;
        
        // Create name like "?int". Render the base via type_to_string, not
        // bare ->name: structs keep their declared name in
        // data.struct_type.name and have a NULL ->name, so the bare field
        // rendered every ?Struct as the two-character string "??" in
        // diagnostics (found by the P2.5 review on the ?Struct==?Struct
        // reject path).
        char* name = malloc(64);
        if (name) {
            snprintf(name, 64, "?%s", type_to_string(base_type));
            type->name = name;
        }
    }
    return type;
}

Type* type_qualified(Type* base_type, OwnershipKind ownership, MutabilityKind mutability) {
    if (!base_type) return NULL;
    
    Type* type = type_new(TYPE_QUALIFIED);
    if (type) {
        type->data.qualified.base_type = base_type;
        type->data.qualified.ownership = ownership;
        type->data.qualified.mutability = mutability;
        type->size = base_type->size;
        type->align = base_type->align;
        
        // Create name with qualifiers
        const char* ownership_str = "";
        switch (ownership) {
            case OWNERSHIP_OWNED: ownership_str = "owned "; break;
            case OWNERSHIP_BORROWED: ownership_str = "borrowed "; break;
            case OWNERSHIP_SHARED: ownership_str = "shared "; break;
            default: break;
        }
        
        const char* mut_str = (mutability == MUTABILITY_MUTABLE) ? "mut " : "";
        
        char* name = malloc(128);
        if (name) {
            snprintf(name, 128, "%s%s%s", ownership_str, mut_str,
                    base_type->name ? base_type->name : "?");
            type->name = name;
        }
    }
    return type;
}

Type* type_concept(const char* name) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_CONCEPT);
    if (type) {
        type->data.concept.name = str_dup(name);
        type->data.concept.type_params = NULL;
        type->data.concept.requirements = NULL;
        type->size = 0;  // Concepts are compile-time only
        type->align = 0;
        type->name = str_dup(name);
    }
    return type;
}

// Higher-kinded type creation functions

Type* type_param(const char* name, int index, Type* constraint) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_PARAM);
    if (type) {
        type->data.type_param.name = str_dup(name);
        type->data.type_param.index = index;
        type->data.type_param.constraint = constraint;
        type->size = 0;  // Type parameters are compile-time only
        type->align = 0;
        type->name = str_dup(name);
    }
    return type;
}

Type* type_param_hkt(const char* name, int index, size_t arity, const char* kind_signature, Type* constraint) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_PARAM_HKT);
    if (type) {
        type->data.hkt_param.name = str_dup(name);
        type->data.hkt_param.index = index;
        type->data.hkt_param.arity = arity;
        type->data.hkt_param.kind_signature = str_dup(kind_signature ? kind_signature : "* -> *");
        type->data.hkt_param.constraint = constraint;
        type->size = 0;  // Type parameters are compile-time only
        type->align = 0;
        
        // Create name like "F<_>" for HKT parameters
        char* display_name = malloc(strlen(name) + 10);
        if (display_name) {
            snprintf(display_name, strlen(name) + 10, "%s<_>", name);
            type->name = display_name;
        } else {
            type->name = str_dup(name);
        }
    }
    return type;
}

Type* type_constructor(const char* name, size_t arity, const char* kind_signature) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_CONSTRUCTOR);
    if (type) {
        type->data.constructor.name = str_dup(name);
        type->data.constructor.arity = arity;
        type->data.constructor.params = NULL;
        type->data.constructor.param_count = 0;
        type->data.constructor.kind_signature = str_dup(kind_signature ? kind_signature : "*");
        type->size = 0;  // Type constructors are compile-time only
        type->align = 0;
        type->name = str_dup(name);
    }
    return type;
}

// Type operations

void type_free(Type* type) {
    if (!type) return;
    
    free(type->name);
    
    // Free type-specific data
    switch (type->kind) {
        case TYPE_FUNCTION:
            if (type->data.function.param_types) {
                free(type->data.function.param_types);
            }
            break;
        case TYPE_STRUCT:
            for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
                free(type->data.struct_type.fields[i].name);
            }
            free(type->data.struct_type.fields);
            free(type->data.struct_type.name);
            break;
        case TYPE_INTERFACE:
            for (size_t i = 0; i < type->data.interface.method_count; i++) {
                free(type->data.interface.methods[i].name);
            }
            free(type->data.interface.methods);
            free(type->data.interface.name);
            break;
        case TYPE_CHANNEL:
            free(type->data.channel.endpoint);
            break;
        case TYPE_CONCEPT:
            free(type->data.concept.name);
            // Note: type_params and requirements are AST nodes,
            // they should be freed by the AST cleanup, not here
            break;
        case TYPE_PARAM:
            free(type->data.type_param.name);
            // Note: constraint is a Type*, should be freed separately if owned
            break;
        case TYPE_PARAM_HKT:
            free(type->data.hkt_param.name);
            free(type->data.hkt_param.kind_signature);
            // Note: constraint is a Type*, should be freed separately if owned
            break;
        case TYPE_CONSTRUCTOR:
            free(type->data.constructor.name);
            free(type->data.constructor.kind_signature);
            if (type->data.constructor.params) {
                free(type->data.constructor.params);
            }
            break;
        case TYPE_APPLICATION:
            // Note: constructor and arguments are Type*, should be freed separately if owned
            if (type->data.application.arguments) {
                free(type->data.application.arguments);
            }
            break;
        default:
            break;
    }
    
    free(type);
}

Type* type_copy(const Type* type) {
    if (!type) return NULL;
    
    Type* copy = xmalloc(sizeof(Type));
    if (!copy) return NULL;
    
    *copy = *type;
    copy->name = str_dup(type->name);
    
    // Deep copy type-specific data as needed
    // TODO: Implement deep copying for complex types
    
    return copy;
}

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
        fields[i].name = t->data.struct_type.fields[i].name ? str_dup(t->data.struct_type.fields[i].name) : NULL;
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
            !type_equals(x->type, y->type)) {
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

const char* type_to_string(const Type* type) {
    if (!type) return "null";
    // Structs carry their declared name in data.struct_type.name, not the
    // shared `name` field (which is NULL for them) — so a bare `type->name`
    // rendered every struct as "(null)" in diagnostics (e.g. the map-key
    // reject messages). Prefer the struct name; fall back to "struct" for an
    // anonymous struct.
    if (type->kind == TYPE_STRUCT) {
        return type->data.struct_type.name ? type->data.struct_type.name : "struct";
    }
    // The same for an enum and an interface.
    if ((type->kind == TYPE_ENUM) && type->data.enum_type.name) {
        return type->data.enum_type.name;
    }
    if (type->kind == TYPE_INTERFACE) {
        if (type->data.interface.name) {
            return type->data.interface.name;
        }
        if (!type->name) {
            return (type->data.interface.method_count == 0U) ? "any" : "interface";
        }
    }
    return type->name ? type->name : "?";
}

size_t type_size(const Type* type) {
    return type ? type->size : 0;
}

size_t type_align(const Type* type) {
    return type ? type->align : 1;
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

// Method name mangling: `func (T) m()` is lowered to an ordinary function
// named "T__m". The declaration and every call site derive the same name
// from the receiver's type, so a plain function/variable lookup resolves
// methods without a separate method table. Returns a malloc'd string.
char* type_method_mangled_name(const char* type_name, const char* method_name) {
    if (!type_name || !method_name) return NULL;
    size_t n = strlen(type_name) + 2 /* "__" */ + strlen(method_name) + 1;
    char* buf = malloc(n);
    if (!buf) return NULL;
    snprintf(buf, n, "%s__%s", type_name, method_name);
    return buf;
}

// Receiver type name for mangling: unwraps a pointer receiver (*T) to T and
// returns the struct's declared name. Falls back to the base type name.
const char* type_receiver_name(const Type* type) {
    if (!type) return NULL;
    if (type->kind == TYPE_POINTER && type->data.pointer.pointee_type) {
        type = type->data.pointer.pointee_type;
    }
    if (type->kind == TYPE_STRUCT && type->data.struct_type.name) {
        return type->data.struct_type.name;
    }
    return type->name;
}

// P4.3 (packages-B): same *T-unwrap rule as type_receiver_name, but returns
// the owning Package* (see Type.owner_package's doc comment, types.h) so
// codegen and the checker can decide whether a method call/value on this
// receiver needs the cross-package (goo_pkg__<path>__) symbol/export-scope
// treatment.
struct Package* type_receiver_owner_package(const Type* type) {
    if (!type) return NULL;
    if (type->kind == TYPE_POINTER && type->data.pointer.pointee_type) {
        type = type->data.pointer.pointee_type;
    }
    return type->owner_package;
}

// Variable management

Variable* variable_new(const char* name, Type* type, Position pos) {
    // Zeroed, so a field nobody lists below still starts NULL/0. The list
    // missed owner_pkg for five months: comptime_instantiate read a garbage
    // package pointer and crashed under ASan (tests/unit/types/variable_new_test.c).
    Variable* var = xcalloc(1, sizeof(Variable));
    if (!var) return NULL;

    var->name = str_dup(name);
    var->type = type;
    var->ownership = OWNERSHIP_OWNED;  // Default ownership
    var->mutability = MUTABILITY_IMMUTABLE;  // Default immutable
    var->is_moved = 0;
    var->is_borrowed = 0;
    var->borrow_count = 0;
    var->is_initialized = 0;
    var->is_builtin = 0;
    var->declared_pos = pos;
    var->comptime_value = NULL;  // populated by type_check_const_decl for is_comptime consts
    var->package = NULL;  // set only on TYPE_PACKAGE markers (stdlib Phase 0)
    var->next = NULL;
    var->decl_node = NULL;  // Closures Task 2: set by VarDeclNode-backed registration sites
    var->is_captured = 0;   // Closures Task 2: set by type_checker_record_capture
    var->is_loop_var = 0;   // Closures Task 2: set by type_check_for_stmt's loop-binding sites
    var->has_const_int_value = 0;  // fix/const-array-length: set by type_check_const_decl
    var->has_const_float_value = 0;
    var->const_float_value = 0.0;
    var->is_untyped_const = false;
    var->is_untyped_int = false;
    var->const_int_value = 0;
    var->const_int_sign = GOO_CONST_SIGN_UNKNOWN;
    var->is_generic = 0;       // Function generics Task 4: set by declare_function_signature
    var->generic_decl = NULL;
    var->type_param_count = 0;
    var->func_decl_node = NULL;  // Comptime value params Task 2: set by declare_function_signature

    return var;
}

void variable_free(Variable* var) {
    if (var) {
        free(var->name);
        if (var->comptime_value) comptime_value_free(var->comptime_value);
        free(var->const_string_value);
        free(var);
    }
}

int variable_set_const_string(Variable* var, const char* bytes, size_t len) {
    if (!var || (!bytes && len > (size_t)0)) {
        return 0;
    }
    char* copy = (char*)malloc(len + (size_t)1);
    if (!copy) {
        return 0;
    }
    if (len > (size_t)0) {
        memcpy(copy, bytes, len);
    }
    copy[len] = '\0';
    free(var->const_string_value);
    var->const_string_value = copy;
    var->const_string_len = len;
    var->has_const_string_value = 1;
    return 1;
}

// Scope management

Scope* scope_new(Scope* parent) {
    Scope* scope = xmalloc(sizeof(Scope));
    if (!scope) return NULL;
    
    scope->variables = NULL;
    scope->parent = parent;
    scope->scope_id = parent ? parent->scope_id + 1 : 0;
    scope->is_function_boundary = 0;  // Closures Task 2: set explicitly by function/literal body pushes
    scope->arena_depth = parent ? parent->arena_depth : 0U;

    return scope;
}

void scope_free(Scope* scope) {
    if (!scope) return;
    
    Variable* var = scope->variables;
    while (var) {
        Variable* next = var->next;
        variable_free(var);
        var = next;
    }
    
    free(scope);
}

int scope_add_variable(Scope* scope, Variable* var) {
    if (!scope || !var) return 0;
    
    // Check for redeclaration in current scope
    Variable* existing = scope->variables;
    while (existing) {
        if (strcmp(existing->name, var->name) == 0) {
            return 0;  // Variable already exists
        }
        existing = existing->next;
    }
    
    // Add to front of list
    var->next = scope->variables;
    scope->variables = var;
    return 1;
}

Variable* scope_lookup_variable(Scope* scope, const char* name) {
    if (!scope || !name) return NULL;
    
    Variable* var = scope->variables;
    while (var) {
        if (strcmp(var->name, name) == 0) {
            return var;
        }
        var = var->next;
    }
    
    // Look in parent scope
    if (scope->parent) {
        return scope_lookup_variable(scope->parent, name);
    }
    
    return NULL;
}

// Error reporting

void type_error(TypeChecker* checker, Position pos, const char* format, ...) {
    if (!checker) return;
    
    va_list args;
    va_start(args, format);
    
    diag_vemit(DIAG_ERROR, pos, NULL, NULL, format, args);
    
    va_end(args);
    checker->error_count++;
}

void type_error_help(TypeChecker* checker, Position pos, const char* help, const char* format, ...) {
    if (!checker) { return; }

    va_list args;
    va_start(args, format);

    diag_vemit(DIAG_ERROR, pos, NULL, help, format, args);

    va_end(args);
    checker->error_count++;
}

bool type_help_format(char* buf, size_t cap, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buf, cap, format, args);
    va_end(args);
    return n > 0 && (size_t)n < cap;
}

bool type_name_in_current_scope(const TypeChecker* checker, const char* name) {
    if (!checker || !checker->current_scope || !name) { return false; }
    for (const Variable* v = checker->current_scope->variables; v; v = v->next) {
        if (v->name && strcmp(v->name, name) == 0) { return true; }
    }
    return false;
}

const char* type_package_alias(TypeChecker* checker, const char* import_path) {
    if (!checker || !import_path) { return NULL; }
    for (const Scope* sc = checker->current_scope; sc; sc = sc->parent) {
        for (const Variable* v = sc->variables; v; v = v->next) {
            if (!v->name || !v->package || !v->package->import_path ||
                strcmp(v->package->import_path, import_path) != 0) {
                continue;
            }
            // A nearer binding of the same name hides this alias.
            const Variable* seen = type_checker_lookup_variable(checker, v->name);
            if (seen == v) { return v->name; }
        }
    }
    return NULL;
}

bool type_call_help_text(const ASTNode* call, char* buf, size_t cap) {
    if (!call || call->type != AST_CALL_EXPR) { return false; }
    return diag_source_call_text(call->pos, buf, cap);
}

void type_warning(TypeChecker* checker, Position pos, const char* format, ...) {
    if (!checker) return;
    
    va_list args;
    va_start(args, format);
    
    diag_vemit(DIAG_WARNING, pos, NULL, NULL, format, args);
    
    va_end(args);
    checker->warning_count++;
}
