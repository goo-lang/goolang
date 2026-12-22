// Whether a statement evaluates one of its calls before everything else.
//
// `g(f())`, where `f` has several results, is written as `r1, r2 := f()` and
// `g(r1, r2)`. This moves the call to `f` in front of its statement, so the
// statement must evaluate it always, once, and before each other call, receive
// or store. Go does not specify when a variable is read relative to a call
// (https://go.dev/ref/spec#Order_of_evaluation), so a variable that comes
// before the call does not matter.
//
// A node that the switch does not name gives ORDER_LATER. The checker then
// refuses the program, and does not compile it in a different order.
//
// Like terminating_stmt.c, this is a walk over the tree with no state.

#include "types.h"

typedef enum {
    ORDER_ABSENT,  // the call is not in this part, and this part has no effect
    ORDER_FIRST,   // the call is in this part, and nothing with an effect is before it
    ORDER_LATER,   // something with an effect, or a condition, is before it
} EvalOrder;

static EvalOrder order_in(const ASTNode* n, const ASTNode* call);

// What `n` gives when it has an effect of its own after its operands.
static EvalOrder with_effect(EvalOrder operands) {
    return (operands == ORDER_ABSENT) ? ORDER_LATER : operands;
}

static EvalOrder order_in_list(const ASTNode* head, const ASTNode* call) {
    EvalOrder order = ORDER_ABSENT;
    for (const ASTNode* n = head; n && (order == ORDER_ABSENT); n = n->next) {
        order = order_in(n, call);
    }
    return order;
}

static EvalOrder order_in_two(const ASTNode* first, const ASTNode* second, const ASTNode* call) {
    const EvalOrder order = order_in(first, call);
    return (order == ORDER_ABSENT) ? order_in(second, call) : order;
}

static EvalOrder order_in_binary(const BinaryExprNode* bin, const ASTNode* call) {
    const EvalOrder left = order_in(bin->left, call);
    if (left != ORDER_ABSENT) {
        return left;
    }
    const EvalOrder right = order_in(bin->right, call);
    const bool conditional = (bin->operator == TOKEN_AND) || (bin->operator == TOKEN_OR);
    return (conditional && (right == ORDER_FIRST)) ? ORDER_LATER : right;
}

static EvalOrder order_in_expression(const ASTNode* n, const ASTNode* call) {
    switch (n->type) {
        case AST_IDENTIFIER:
        case AST_LITERAL:
        case AST_FUNC_LIT:
            return ORDER_ABSENT;
        case AST_BINARY_EXPR:
            return order_in_binary((const BinaryExprNode*)n, call);
        case AST_UNARY_EXPR: {
            const UnaryExprNode* un = (const UnaryExprNode*)n;
            const EvalOrder order = order_in(un->operand, call);
            return (un->operator == TOKEN_ARROW) ? with_effect(order) : order;
        }
        case AST_POSTFIX_EXPR:
            return order_in(((const PostfixExprNode*)n)->operand, call);
        case AST_CALL_EXPR: {
            const CallExprNode* c = (const CallExprNode*)n;
            const EvalOrder order = order_in(c->function, call);
            return with_effect((order == ORDER_ABSENT) ? order_in_list(c->args, call) : order);
        }
        case AST_TRY_EXPR:
            return with_effect(order_in(((const TryExprNode*)n)->expr, call));
        case AST_CATCH_EXPR:
            return with_effect(order_in(((const CatchExprNode*)n)->expr, call));
        case AST_SELECTOR_EXPR:
            return order_in(((const SelectorExprNode*)n)->expr, call);
        case AST_TYPE_ASSERT:
            return order_in(((const TypeAssertNode*)n)->expr, call);
        case AST_INDEX_EXPR: {
            const IndexExprNode* ix = (const IndexExprNode*)n;
            return order_in_two(ix->expr, ix->index, call);
        }
        case AST_SLICE_INDEX_EXPR: {
            const SliceIndexExprNode* sl = (const SliceIndexExprNode*)n;
            const EvalOrder order = order_in_two(sl->expr, sl->low, call);
            return (order == ORDER_ABSENT) ? order_in(sl->high, call) : order;
        }
        case AST_STRUCT_LITERAL:
            return order_in_list(((const StructLiteralNode*)n)->field_values, call);
        case AST_SLICE_EXPR:
            return order_in_list(((const SliceLitNode*)n)->elements, call);
        default:
            return ORDER_LATER;
    }
}

static EvalOrder order_in(const ASTNode* n, const ASTNode* call) {
    if (!n) {
        return ORDER_ABSENT;
    }
    return (n == call) ? ORDER_FIRST : order_in_expression(n, call);
}

bool stmt_evaluates_first(const ASTNode* stmt, const ASTNode* call) {
    EvalOrder order = ORDER_LATER;
    switch (stmt->type) {
        case AST_EXPR_STMT:
            order = order_in(((const ExprStmtNode*)stmt)->expr, call);
            break;
        case AST_VAR_DECL:
            order = order_in_list(((const VarDeclNode*)stmt)->values, call);
            break;
        case AST_MULTI_ASSIGN: {
            const MultiAssignNode* ma = (const MultiAssignNode*)stmt;
            order = order_in_list(ma->targets, call);
            order = (order == ORDER_ABSENT) ? order_in_list(ma->values, call) : order;
            break;
        }
        case AST_RETURN_STMT:
            order = order_in_list(((const ReturnStmtNode*)stmt)->values, call);
            break;
        case AST_IF_STMT:
            order = order_in(((const IfStmtNode*)stmt)->condition, call);
            break;
        case AST_IF_LET_STMT:
            order = order_in(((const IfLetStmtNode*)stmt)->nullable_expr, call);
            break;
        case AST_SWITCH_STMT:
            order = order_in(((const SwitchStmtNode*)stmt)->tag, call);
            break;
        case AST_TYPE_SWITCH:
            order = order_in(((const TypeSwitchNode*)stmt)->expr, call);
            break;
        case AST_FOR_STMT:
            // The condition and the post statement run again for each iteration.
            order = order_in(((const ForStmtNode*)stmt)->range_expr, call);
            break;
        case AST_GO_STMT:
            order = order_in(((const GoStmtNode*)stmt)->call, call);
            break;
        case AST_DEFER_STMT:
            order = order_in(((const DeferStmtNode*)stmt)->call, call);
            break;
        default:
            break;
    }
    return order == ORDER_FIRST;
}
