// Builds, copies, frees and names the Type values.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// Helper function to duplicate strings
char* types_str_dup(const char* str) {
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
        type->name = types_str_dup("void");
    }
    return type;
}

Type* type_bool(void) {
    Type* type = type_new(TYPE_BOOL);
    if (type) {
        type->size = 1;
        type->align = 1;
        type->name = types_str_dup("bool");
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
        type->name = types_str_dup("<poisoned>");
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
        type->name = types_str_dup(name);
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
        type->name = types_str_dup(name);
    }
    return type;
}

Type* type_string_type(void) {
    Type* type = type_new(TYPE_STRING);
    if (type) {
        type->size = sizeof(void*);  // String is a pointer to data
        type->align = sizeof(void*);
        type->name = types_str_dup("string");
    }
    return type;
}

Type* type_char(void) {
    Type* type = type_new(TYPE_CHAR);
    if (type) {
        type->size = 1;
        type->align = 1;
        type->name = types_str_dup("char");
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
            type->name = types_str_dup("func");  // OOM fallback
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
        type->data.concept.name = types_str_dup(name);
        type->data.concept.type_params = NULL;
        type->data.concept.requirements = NULL;
        type->size = 0;  // Concepts are compile-time only
        type->align = 0;
        type->name = types_str_dup(name);
    }
    return type;
}

// Higher-kinded type creation functions

Type* type_param(const char* name, int index, Type* constraint) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_PARAM);
    if (type) {
        type->data.type_param.name = types_str_dup(name);
        type->data.type_param.index = index;
        type->data.type_param.constraint = constraint;
        type->size = 0;  // Type parameters are compile-time only
        type->align = 0;
        type->name = types_str_dup(name);
    }
    return type;
}

Type* type_param_hkt(const char* name, int index, size_t arity, const char* kind_signature, Type* constraint) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_PARAM_HKT);
    if (type) {
        type->data.hkt_param.name = types_str_dup(name);
        type->data.hkt_param.index = index;
        type->data.hkt_param.arity = arity;
        type->data.hkt_param.kind_signature = types_str_dup(kind_signature ? kind_signature : "* -> *");
        type->data.hkt_param.constraint = constraint;
        type->size = 0;  // Type parameters are compile-time only
        type->align = 0;
        
        // Create name like "F<_>" for HKT parameters
        char* display_name = malloc(strlen(name) + 10);
        if (display_name) {
            snprintf(display_name, strlen(name) + 10, "%s<_>", name);
            type->name = display_name;
        } else {
            type->name = types_str_dup(name);
        }
    }
    return type;
}

Type* type_constructor(const char* name, size_t arity, const char* kind_signature) {
    if (!name) return NULL;
    
    Type* type = type_new(TYPE_CONSTRUCTOR);
    if (type) {
        type->data.constructor.name = types_str_dup(name);
        type->data.constructor.arity = arity;
        type->data.constructor.params = NULL;
        type->data.constructor.param_count = 0;
        type->data.constructor.kind_signature = types_str_dup(kind_signature ? kind_signature : "*");
        type->size = 0;  // Type constructors are compile-time only
        type->align = 0;
        type->name = types_str_dup(name);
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
    copy->name = types_str_dup(type->name);
    
    // Deep copy type-specific data as needed
    // TODO: Implement deep copying for complex types
    
    return copy;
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
        if (type->data.interface.type_set.is_restricted) {
            return "the type set";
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
