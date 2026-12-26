// The calls of an assignment. Go runs them first, in the order of the source.
// Then it reads the variables of the statement and finds the addresses of its
// targets. `s[i].f = g()` stores into the slice that g leaves in s, and
// `s = append(s, g())` keeps what g appended.
//
// codegen_hold_calls runs the calls and holds their results. The code of the
// statement is then generated as if it had no calls: codegen_generate_expression
// gives back the held value of a node in place of a second call.
//
// The arguments of a print are held in the same way (codegen_hold_boxed_args),
// the calls in the operands of a comma-ok form (codegen_generate_comma_ok), and
// the tag of a switch, which each case reads (codegen_hold_value).

#include "codegen.h"
#include "goo_assert.h"
#include "xalloc.h"
#include <stdlib.h>

#if LLVM_AVAILABLE

typedef struct HeldValue {
    const ASTNode* node;
    ValueInfo* value;
    struct HeldValue* outer;
} HeldValue;

static void hold(CodeGenerator* codegen, const ASTNode* expr, ValueInfo* value) {
    HeldValue* held = xmalloc(sizeof(HeldValue));
    held->node = expr;
    held->value = value;
    held->outer = codegen->held;
    codegen->held = held;
}

bool codegen_hold_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, expr);
    if (!value) {
        return false;
    }
    if (value->is_lvalue) {
        // The address would be read later, after the other calls.
        LLVMTypeRef type = codegen_type_to_llvm(codegen, value->goo_type);
        GOO_ASSERT(type != NULL);
        value->llvm_value = LLVMBuildLoad2(codegen->builder, type, value->llvm_value, "held");
        value->is_lvalue = 0;
    }
    hold(codegen, expr, value);
    return true;
}

bool codegen_hold_calls_in_list(CodeGenerator* codegen, TypeChecker* checker, ASTNode* list) {
    for (ASTNode* expr = list; expr; expr = expr->next) {
        if (!codegen_hold_calls(codegen, checker, expr)) {
            return false;
        }
    }
    return true;
}

// Holds the calls in the operands of `expr`. `*whole` tells whether `expr` itself
// also runs in the order of the source. This follows the Go compiler: an index, a
// conversion, an arithmetic operator and a literal are read after the calls, but
// len, append, a slice expression, an assertion, && and || are not.
static bool hold_operands(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                          bool* whole) {
    *whole = false;
    switch (expr->type) {
        case AST_SELECTOR_EXPR:
            return codegen_hold_calls(codegen, checker, ((SelectorExprNode*)expr)->expr);
        case AST_INDEX_EXPR: {
            const IndexExprNode* index = (const IndexExprNode*)expr;
            return codegen_hold_calls(codegen, checker, index->expr) &&
                   codegen_hold_calls(codegen, checker, index->index);
        }
        case AST_STRUCT_LITERAL:
            return codegen_hold_calls_in_list(codegen, checker,
                                              ((const StructLiteralNode*)expr)->field_values);
        case AST_SLICE_EXPR:
            return codegen_hold_calls_in_list(codegen, checker,
                                              ((const SliceLitNode*)expr)->elements);
        case AST_ARRAY_LITERAL:
            return codegen_hold_calls_in_list(codegen, checker,
                                              ((const ArrayLitNode*)expr)->elements);
        case AST_KEYED_ELEMENT:
            return codegen_hold_calls(codegen, checker, ((const KeyedElementNode*)expr)->value);
        case AST_UNARY_EXPR:
            *whole = ((const UnaryExprNode*)expr)->operator == TOKEN_ARROW;
            return *whole ||
                   codegen_hold_calls(codegen, checker, ((const UnaryExprNode*)expr)->operand);
        case AST_BINARY_EXPR: {
            const BinaryExprNode* binary = (const BinaryExprNode*)expr;
            *whole = (binary->operator == TOKEN_AND) || (binary->operator == TOKEN_OR);
            return *whole || (codegen_hold_calls(codegen, checker, binary->left) &&
                              codegen_hold_calls(codegen, checker, binary->right));
        }
        case AST_SLICE_INDEX_EXPR: {
            const SliceIndexExprNode* slice = (const SliceIndexExprNode*)expr;
            *whole = true;
            return codegen_hold_calls(codegen, checker, slice->expr) &&
                   codegen_hold_calls(codegen, checker, slice->low) &&
                   codegen_hold_calls(codegen, checker, slice->high);
        }
        case AST_CALL_EXPR: {
            const CallExprNode* call = (const CallExprNode*)expr;
            *whole = !codegen_call_is_conversion(checker, call);
            if (codegen_call_boxes_args(checker, call)) {
                return true;  // it holds its arguments itself
            }
            return codegen_hold_calls(codegen, checker, call->function) &&
                   codegen_hold_calls_in_list(codegen, checker, call->args);
        }
        case AST_TRY_EXPR:
        case AST_CATCH_EXPR:
        case AST_POSTFIX_EXPR:  // a step, which is a value in Goo only
        case AST_TYPE_ASSERT:
        case AST_SLICE_CONVERSION:
        case AST_PAREN_EXPR:  // a map literal
            *whole = true;
            return true;
        default:
            // Nothing runs in a name, in a function literal, or in a type, which
            // can be an argument of make.
            return true;
    }
}

bool codegen_hold_calls(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    if (!expr) {
        return true;
    }
    bool whole = false;
    return hold_operands(codegen, checker, expr, &whole) &&
           (!whole || codegen_hold_value(codegen, checker, expr));
}

bool codegen_hold_comma_ok(CodeGenerator* codegen, TypeChecker* checker, ASTNode* form,
                           Type* pair) {
    ValueInfo* value = codegen_generate_comma_ok(codegen, checker, form, pair);
    if (!value) {
        return false;
    }
    hold(codegen, form, value);
    return true;
}

// True for a result with no address, for example `a == b` or an element of a map.
static bool is_computed(const ASTNode* expr) {
    switch (expr->type) {
        case AST_BINARY_EXPR:
        case AST_CALL_EXPR:
        case AST_STRUCT_LITERAL:
        case AST_ARRAY_LITERAL:
            return true;
        case AST_UNARY_EXPR:
            return ((const UnaryExprNode*)expr)->operator != TOKEN_MULTIPLY;
        case AST_INDEX_EXPR: {
            const Type* base = ((const IndexExprNode*)expr)->expr->node_type;
            return base && ((base->kind == TYPE_MAP) || (base->kind == TYPE_STRING));
        }
        default:
            return false;
    }
}

// True when Go needs the address of a value of this type to put it in an interface.
// It passes a string, a slice, and 2, 4 or 8 bytes with no pointer without an address.
static bool boxed_by_address(const Type* type) {
    if (!type) {
        return false;
    }
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_UINT8:
        case TYPE_POINTER:
            return true;
        case TYPE_STRUCT:
        case TYPE_ARRAY:
            return (type->size != 2U) && (type->size != 4U) && (type->size != 8U);
        default:
            return false;
    }
}

bool codegen_hold_boxed_args(CodeGenerator* codegen, TypeChecker* checker, ASTNode* args) {
    for (ASTNode* arg = args; arg; arg = arg->next) {
        if (!codegen_hold_calls(codegen, checker, arg)) {
            return false;
        }
        const bool copied = is_computed(arg) &&
                            boxed_by_address(codegen_resolve_type(codegen, arg->node_type));
        if (copied && !codegen_hold_value(codegen, checker, arg)) {
            return false;
        }
    }
    for (ASTNode* arg = args; arg; arg = arg->next) {
        if ((arg->type != AST_LITERAL) && !codegen_hold_value(codegen, checker, arg)) {
            return false;
        }
    }
    return true;
}

ValueInfo* codegen_held_value(const CodeGenerator* codegen, const ASTNode* expr) {
    for (const HeldValue* held = codegen->held; held; held = held->outer) {
        if (held->node == expr) {
            return value_info_new(NULL, held->value->llvm_value, held->value->goo_type);
        }
    }
    return NULL;
}

void codegen_resolve_held_type(CodeGenerator* codegen, const ASTNode* expr) {
    for (HeldValue* held = codegen->held; held != NULL; held = held->outer) {
        if (held->node == expr) {
            held->value->goo_type = codegen_instance_type(codegen, held->value->goo_type);
            return;
        }
    }
}

void codegen_drop_held(CodeGenerator* codegen, const struct HeldValue* outer) {
    while (codegen->held != outer) {
        HeldValue* held = codegen->held;
        codegen->held = held->outer;
        value_info_free(held->value);
        free(held);
    }
}

#endif
