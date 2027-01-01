// `type Name Source`, where Source names a type: a predeclared type, a type of the
// program or a type of a package.
//
// The declaration makes a new type. It has the definition of Source, a name of its
// own and none of the methods of Source. It is a copy, because the type object of
// Source belongs to the declaration of Source: a new name on that object renames
// both types (#855).
//
// A struct type can name its own copy:
//
//     type Node struct { next *Item }
//     type Item Node
//
// The fields of Node are not known when `Item` needs them. Item is then a type with no
// fields, on a list of the checker, until the check of Node has its result. That check
// can name each type of the program, so it starts when no other type is half done
// (check_awaited_types), and not at the declaration of Item.

#include "goo_assert.h"
#include "qir_ownership.h"
#include "type_checker_internal.h"
#include "xalloc.h"

#include <stdlib.h>

struct WaitingType {
    Type* type;
    const Type* source;
    const char* source_name;  // borrowed from the tree
    struct WaitingType* next;
};

void set_declared_name(Type* type, const char* name) {
    switch (type->kind) {
        case TYPE_STRUCT:
            type->data.struct_type.name = xstrdup(name);
            break;
        case TYPE_ENUM:
            type->data.enum_type.name = xstrdup(name);
            break;
        case TYPE_INTERFACE:
            type->data.interface.name = xstrdup(name);
            break;
        default:
            free(type->name);
            type->name = xstrdup(name);
            break;
    }
}

static bool is_waiting(const TypeChecker* checker, const Type* type) {
    const struct WaitingType* waiting = checker->waiting_types;
    while (waiting && (waiting->type != type)) {
        waiting = waiting->next;
    }
    return waiting != NULL;
}

// A declared struct type gets its name together with its fields.
static bool has_fields_to_come(const TypeChecker* checker, const Type* type) {
    return (type->kind == TYPE_STRUCT) && (!type->data.struct_type.name || is_waiting(checker, type));
}

static const char* source_name(const ASTNode* source) {
    return (source->type == AST_BASIC_TYPE) ? ((const BasicTypeNode*)source)->name
                                            : ((const IdentifierNode*)source)->name;
}

// Can `name` copy `source`? A variant of an enum makes a value of that enum only, and
// the ownership check of a qubit follows the one type qir.Qubit.
static bool may_copy(TypeChecker* checker, const Type* source, const char* name, Position pos) {
    if (source->kind == TYPE_ENUM) {
        type_error(checker, pos, "type '%s' cannot copy an enum: the variants make values of the enum only", name);
        return false;
    }
    if (type_is_qir_qubit(source)) {
        type_error(checker, pos, "type '%s' cannot copy qir.Qubit: the ownership check follows qir.Qubit only", name);
        return false;
    }
    return true;
}

bool is_named_source(const ASTNode* source) {
    return (source->type == AST_BASIC_TYPE) || (source->type == AST_IDENTIFIER);
}

int check_defined_type(TypeChecker* checker, const TypeDeclNode* declaration) {
    ASTNode* right = declaration->type;
    GOO_ASSERT(is_named_source(right));
    const Position pos = declaration->base.pos;
    const Type* source = constraint_from_ast(checker, right);
    if (!source) {
        type_error(checker, pos, "Cannot resolve type for '%s'", declaration->name);
        return 0;
    }
    if (!may_copy(checker, source, declaration->name, pos)) {
        return 0;
    }

    Type* type = type_copy(source);
    set_declared_name(type, declaration->name);
    type->owner_package = checker->current_package;
    if (!bind_type_name(checker, declaration->name, type, pos)) {
        return 0;
    }
    if (!has_fields_to_come(checker, source)) {
        return 1;
    }
    struct WaitingType* waiting = xmalloc(sizeof(*waiting));
    *waiting = (struct WaitingType){.type = type,
                                    .source = source,
                                    .source_name = source_name(right),
                                    .next = checker->waiting_types};
    checker->waiting_types = waiting;
    return 1;
}

bool check_awaited_types(TypeChecker* checker) {
    while (checker->waiting_types) {
        // The source can be a copy that waits too. Such a chain has an end, and the struct
        // type there gives the fields to all of them.
        const struct WaitingType* waiting = checker->waiting_types;
        while (waiting && is_waiting(checker, waiting->source)) {
            waiting = waiting->next;
        }
        GOO_ASSERT(waiting != NULL);
        const Type* awaited = waiting->source;
        if (!check_pending_type(checker, waiting->source_name)) {
            return false;
        }
        GOO_ASSERT(awaited->data.struct_type.name != NULL);
    }
    return true;
}

// Takes one type that waits for `source` off the list. NULL if there is none.
static Type* next_waiting(TypeChecker* checker, const Type* source) {
    struct WaitingType** link = &checker->waiting_types;
    while (*link && ((*link)->source != source)) {
        link = &(*link)->next;
    }
    struct WaitingType* waiting = *link;
    if (!waiting) {
        return NULL;
    }
    Type* type = waiting->type;
    *link = waiting->next;
    free(waiting);
    return type;
}

bool complete_defined_types(TypeChecker* checker, const Type* source) {
    Type* type = next_waiting(checker, source);
    while (type) {
        char* name = type->data.struct_type.name;
        struct Package* owner = type->owner_package;
        *type = *source;
        type->data.struct_type.name = name;
        type->owner_package = owner;
        // Before the next type gets its fields: a circle of values then goes through
        // `type`, so the search for it has an end.
        if (type_holds_itself(type) || !complete_defined_types(checker, type)) {
            return false;
        }
        type = next_waiting(checker, source);
    }
    return true;
}

void discard_waiting_types(TypeChecker* checker) {
    while (checker->waiting_types) {
        struct WaitingType* waiting = checker->waiting_types;
        checker->waiting_types = waiting->next;
        free(waiting);
    }
}
