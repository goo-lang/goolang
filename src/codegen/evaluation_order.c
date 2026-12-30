#include "src/codegen/evaluation_order.h"
#include "goo_assert.h"
#include "src/codegen/call_arguments.h"

// True when Go runs `expr` in the order of the source, as it does a call. This follows
// the Go compiler: an index, a conversion, an arithmetic operator and a literal are
// read after the calls, but len, append, a slice expression, an assertion, && and ||
// are not.
bool codegen_runs_in_order(TypeChecker* checker, const ASTNode* expr) {
    switch (expr->type) {
        case AST_CALL_EXPR:
            return !codegen_call_is_conversion(checker, (const CallExprNode*)expr);
        case AST_UNARY_EXPR:
            return ((const UnaryExprNode*)expr)->operator == TOKEN_ARROW;
        case AST_BINARY_EXPR: {
            const TokenType op = ((const BinaryExprNode*)expr)->operator;
            return (op == TOKEN_AND) || (op == TOKEN_OR);
        }
        case AST_SLICE_INDEX_EXPR:
        case AST_TRY_EXPR:
        case AST_CATCH_EXPR:
        case AST_POSTFIX_EXPR:  // a step, which is a value in Goo only
        case AST_TYPE_ASSERT:
        case AST_SLICE_CONVERSION:
        case AST_PAREN_EXPR:  // a map literal
            return true;
        default:
            return false;
    }
}

// True for a value with no address, for example `a == b` or an element of a map.
static bool is_computed(const ASTNode* expr) {
    switch (expr->type) {
        case AST_BINARY_EXPR:
        case AST_CALL_EXPR:
        case AST_STRUCT_LITERAL:
        case AST_ARRAY_LITERAL:
            return true;
        case AST_UNARY_EXPR:
            return ((const UnaryExprNode*)expr)->operator != TOKEN_MULTIPLY;
        case AST_SELECTOR_EXPR: {
            const ASTNode* base = ((const SelectorExprNode*)expr)->expr;
            return base->node_type && (base->node_type->kind == TYPE_STRUCT) && is_computed(base);
        }
        case AST_INDEX_EXPR: {
            const ASTNode* base = ((const IndexExprNode*)expr)->expr;
            const TypeKind kind = base->node_type ? base->node_type->kind : TYPE_UNKNOWN;
            return (kind == TYPE_MAP) || (kind == TYPE_STRING) ||
                   ((kind == TYPE_ARRAY) && is_computed(base));
        }
        default:
            return false;
    }
}

// The type of the only field or the only element of `type`, at each level, or `type`.
static const Type* sole_part(const Type* type) {
    for (;;) {
        if ((type->kind == TYPE_STRUCT) && (type->data.struct_type.field_count == 1U)) {
            type = type->data.struct_type.fields[0].type;
        } else if ((type->kind == TYPE_ARRAY) && (type->data.array.length == 1U)) {
            type = type->data.array.element_type;
        } else {
            return type;
        }
    }
}

// True when Go needs the address of a value of this type to put it in an interface.
// It passes a string, a slice, and a number of 2, 4 or 8 bytes without an address.
static bool boxed_by_address(const Type* type) {
    if (!type || (type->kind == TYPE_INTERFACE)) {
        return false;  // an interface goes into another one as it is
    }
    switch (sole_part(type)->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_POINTER:
        case TYPE_MAP:
        case TYPE_CHANNEL:
        case TYPE_FUNCTION:
        case TYPE_INTERFACE:
        case TYPE_STRUCT:
        case TYPE_ARRAY:
            return true;
        default:
            return false;
    }
}

bool evaluation_order_copies_to_interface(CodeGenerator* codegen, const ASTNode* expr) {
    return is_computed(expr) && boxed_by_address(codegen_resolve_type(codegen, expr->node_type));
}

// The bytes of the integers, the bools and the pointers in a value. Less than the size of
// the type when a part is something else, or when there is a gap between two parts.
static unsigned long long plain_bytes(const Type* type) {
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_UINT8:
            return 1U;
        case TYPE_INT16:
        case TYPE_UINT16:
            return 2U;
        case TYPE_INT32:
        case TYPE_UINT32:
            return 4U;
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_POINTER:
        case TYPE_CHANNEL:
            return 8U;
        case TYPE_ARRAY:
            return type->data.array.length * plain_bytes(type->data.array.element_type);
        case TYPE_STRUCT: {
            unsigned long long bytes = 0;
            for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
                bytes += plain_bytes(type->data.struct_type.fields[i].type);
            }
            return bytes;
        }
        default:
            return 0;
    }
}

static unsigned long long size_of(CodeGenerator* codegen, const Type* type) {
    LLVMTypeRef lowered = codegen_type_to_llvm(codegen, type);
    GOO_ASSERT(lowered != NULL);
    return LLVMABISizeOfType(LLVMGetModuleDataLayout(codegen->module), lowered);
}

// True when Go copies the key of a map of type `map` in the order of the source. It passes
// a string, a pointer, and a number of 4 or 8 bytes to its runtime as it is, unless an
// element is larger than 128 bytes. It copies a struct or an array of that size into such a
// number. All other keys go by address, so Go copies one that has no address.
bool evaluation_order_copies_key(CodeGenerator* codegen, const ASTNode* key, const Type* map) {
    if (key->type == AST_LITERAL) {
        return false;
    }
    const Type* type = codegen_resolve_type(codegen, map->data.map.key_type);
    const Type* given = codegen_resolve_type(codegen, key->node_type);
    if ((type->kind == TYPE_INTERFACE) && given && !type_equals(given, type)) {
        return true;  // the interface is a new value
    }
    const bool large = size_of(codegen, map->data.map.value_type) > 128U;
    switch (type->kind) {
        case TYPE_INT32:
        case TYPE_UINT32:
        case TYPE_INT64:
        case TYPE_UINT64:
        case TYPE_POINTER:
        case TYPE_CHANNEL:
        case TYPE_STRING:
            return large && is_computed(key);
        case TYPE_STRUCT:
        case TYPE_ARRAY: {
            const unsigned long long size = size_of(codegen, type);
            const bool number = ((size == 4U) || (size == 8U)) && (plain_bytes(type) == size);
            const bool fast = !large && (number || (sole_part(type)->kind == TYPE_STRING));
            return fast || is_computed(key);
        }
        default:
            return is_computed(key);
    }
}
