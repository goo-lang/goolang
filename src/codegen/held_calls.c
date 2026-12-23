// The calls of an assignment. Go runs them first, in the order of the source.
// Then it reads the variables of the statement and finds the addresses of its
// targets. `s[i].f = g()` stores into the slice that g leaves in s, and
// `s = append(s, g())` keeps what g appended.
//
// codegen_hold_calls runs the calls and holds their results. The code of the
// statement is then generated as if it had no calls: codegen_generate_expression
// gives back the held value of a node in place of a second call.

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

static bool hold_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, expr);
    if (!value) {
        return false;
    }
    // An address would be read later, after the other calls.
    GOO_ASSERT(!value->is_lvalue);
    HeldValue* held = xmalloc(sizeof(HeldValue));
    held->node = expr;
    held->value = value;
    held->outer = codegen->held;
    codegen->held = held;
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
           (!whole || hold_value(codegen, checker, expr));
}

ValueInfo* codegen_held_value(const CodeGenerator* codegen, const ASTNode* expr) {
    for (const HeldValue* held = codegen->held; held; held = held->outer) {
        if (held->node == expr) {
            return value_info_new(NULL, held->value->llvm_value, held->value->goo_type);
        }
    }
    return NULL;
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
