#include "comptime.h"
#include "types.h"
#include "ast.h"
#include "token.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <stdarg.h>

static ComptimeResult* comptime_eval_binary_expr(ComptimeContext* ctx, ASTNode* expr);
static ComptimeResult* comptime_eval_unary_expr(ComptimeContext* ctx, ASTNode* expr);
static ComptimeResult* comptime_eval_identifier(ComptimeContext* ctx, ASTNode* expr);
ComptimeResult* comptime_eval_function_call_enhanced(ComptimeContext* ctx, ASTNode* call);

static ComptimeResult* comptime_refuse(const char* message, Position pos) {
    return comptime_result_new(NULL, comptime_error_new(message, pos), NULL);
}

static ComptimeResult* comptime_refuse_name(const char* message, const char* name, Position pos) {
    char text[256];
    snprintf(text, sizeof(text), "%s '%s'", message, name);
    return comptime_refuse(text, pos);
}

// Refuses a node that this engine does not know, by the name that the user knows.
static ComptimeResult* comptime_refuse_form(const ASTNode* node) {
    static const char* const names[AST_NODE_COUNT] = {
        [AST_IF_LET_STMT] = "an if let statement",
        [AST_DEFER_STMT] = "a defer statement",
        [AST_GO_STMT] = "a go statement",
        [AST_SELECT_STMT] = "a select statement",
        [AST_SWITCH_STMT] = "a switch statement",
        [AST_TYPE_SWITCH] = "a type switch",
        [AST_LABEL_STMT] = "a label",
        [AST_BREAK_LABEL_STMT] = "a break with a label",
        [AST_CONTINUE_LABEL_STMT] = "a continue with a label",
        [AST_GOTO_STMT] = "a goto statement",
        [AST_ARENA_BLOCK] = "an arena block",
        [AST_INDEX_EXPR] = "an index expression",
        [AST_SLICE_INDEX_EXPR] = "a slice expression",
        [AST_SELECTOR_EXPR] = "a field or a name of another package",
        [AST_ARRAY_LITERAL] = "an array literal",
        [AST_SLICE_EXPR] = "a slice literal",
        [AST_STRUCT_LITERAL] = "a struct literal",
        [AST_FUNC_LIT] = "a function literal",
        [AST_TYPE_ASSERT] = "a type assertion",
        [AST_TRY_EXPR] = "a try expression",
        [AST_CATCH_EXPR] = "a catch expression",
        [AST_MATCH_EXPR] = "a match expression",
    };
    const char* name = names[node->type];
    char text[256];
    snprintf(text, sizeof(text), "comptime cannot evaluate %s", name ? name : "this code");
    return comptime_refuse(text, node->pos);
}

// The result of a statement that has no value.
static ComptimeResult* comptime_done(ComptimeFlow flow) {
    ComptimeResult* result = comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
    result->flow = flow;
    return result;
}

// Moves the value out of `result`, and frees the rest.
static ComptimeValue* comptime_take_value(ComptimeResult* result) {
    ComptimeValue* value = result->value;
    result->value = NULL;
    comptime_result_free(result);
    return value;
}

// Charge one step against the evaluation's total budget. Returns an error
// result once the budget is spent, otherwise NULL.
static ComptimeResult* comptime_charge_step(ComptimeContext* ctx, Position pos) {
    if (++ctx->root->steps <= GOO_COMPTIME_STEP_BUDGET) { return NULL; }
    return comptime_refuse(GOO_COMPTIME_BUDGET_ERROR, pos);
}

// Charge `n` bytes against the evaluation's byte budget. Returns an error
// result once the budget is spent, otherwise NULL.
static ComptimeResult* comptime_charge_bytes(ComptimeContext* ctx, size_t n, Position pos) {
    // Compare against the remainder so a huge `n` cannot wrap the sum.
    if (n <= GOO_COMPTIME_BYTE_BUDGET - ctx->root->bytes
        && ctx->root->bytes <= GOO_COMPTIME_BYTE_BUDGET) {
        ctx->root->bytes += n;
        return NULL;
    }
    return comptime_refuse(GOO_COMPTIME_BYTE_ERROR, pos);
}

// Bytes of variable-size payload that copying `v` allocates. Fixed-size
// values cost nothing here: the step budget already bounds how many exist.
static size_t comptime_value_bytes(const ComptimeValue* v) {
    if (!v) { return 0; }
    size_t n = 0;
    switch (v->type) {
        case COMPTIME_VALUE_STRING:
            if (v->string_value) { n += strlen(v->string_value) + 1u; }
            break;
        case COMPTIME_VALUE_ARRAY:
            for (size_t i = 0; i < v->array_value.count; i++) {
                n += sizeof(ComptimeValue*) + comptime_value_bytes(v->array_value.elements[i]);
            }
            break;
        case COMPTIME_VALUE_STRUCT:
            for (size_t i = 0; i < v->struct_value.field_count; i++) {
                n += sizeof(ComptimeValue*) + comptime_value_bytes(v->struct_value.field_values[i]);
            }
            break;
        default:
            break;
    }
    return n;
}

// The result `copy`, which it owns. A loop can copy a long string many times, so
// each copy counts against the byte budget.
static ComptimeResult* comptime_copied(ComptimeContext* ctx, ComptimeValue* copy, Position pos) {
    ComptimeResult* over_bytes = comptime_charge_bytes(ctx, comptime_value_bytes(copy), pos);
    if (!over_bytes) { return comptime_result_new(copy, NULL, NULL); }
    comptime_value_free(copy);
    return over_bytes;
}

// Evaluate an expression at compile time
ComptimeResult* comptime_eval_expression(ComptimeContext* ctx, ASTNode* expr) {
    if (!ctx || !expr) {
        return comptime_result_new(NULL, comptime_error_new("Invalid context or expression", (Position){0}), NULL);
    }
    
    switch (expr->type) {
        case AST_LITERAL: {
            ComptimeValue* value = comptime_value_from_literal(expr);
            if (!value) {
                return comptime_result_new(NULL, comptime_error_new("Unsupported literal in comptime evaluation", expr->pos), NULL);
            }
            return comptime_copied(ctx, value, expr->pos);
        }
        
        case AST_IDENTIFIER: {
            return comptime_eval_identifier(ctx, expr);
        }
        
        case AST_BINARY_EXPR: {
            return comptime_eval_binary_expr(ctx, expr);
        }
        
        case AST_UNARY_EXPR: {
            return comptime_eval_unary_expr(ctx, expr);
        }
        
        case AST_CALL_EXPR: {
            // Route through _enhanced so user-defined function calls work.
            // The original handler still has a TODO at line ~867 that
            // short-circuits with "User-defined function calls not yet
            // implemented"; _enhanced dispatches to comptime_call_user_function.
            return comptime_eval_function_call_enhanced(ctx, expr);
        }
        
        default:
            return comptime_refuse_form(expr);
    }
}

// Evaluate an identifier
static ComptimeResult* comptime_eval_identifier(ComptimeContext* ctx, ASTNode* expr) {
    IdentifierNode* ident = (IdentifierNode*)expr;
    ComptimeValue* value = comptime_context_lookup_var(ctx, ident->name);
    
    if (!value) {
        return comptime_refuse_name("comptime has no value for", ident->name, expr->pos);
    }
    
    return comptime_copied(ctx, comptime_value_copy(value), expr->pos);
}

// Joins the text of two values. At least one is a string.
static ComptimeResult* comptime_concat(ComptimeContext* ctx, const ComptimeValue* left, const ComptimeValue* right,
                                       Position pos) {
    char* left_str = comptime_value_to_string(left);
    char* right_str = comptime_value_to_string(right);
    const size_t left_len = strlen(left_str);
    const size_t size = left_len + strlen(right_str) + 1u;
    ComptimeResult* result = comptime_charge_bytes(ctx, size, pos);
    if (!result) {
        char* joined = xmalloc(size);
        strcpy(joined, left_str);
        strcpy(joined + left_len, right_str);
        result = comptime_result_new(comptime_value_from_string(joined), NULL, NULL);
        free(joined);
    }
    free(left_str);
    free(right_str);
    return result;
}

// `left op right`, for two values.
static ComptimeResult* comptime_apply_binary(ComptimeContext* ctx, TokenType op, const ComptimeValue* left,
                                             const ComptimeValue* right, Position pos) {
    if (op == TOKEN_PLUS && (left->type == COMPTIME_VALUE_STRING || right->type == COMPTIME_VALUE_STRING)) {
        return comptime_concat(ctx, left, right, pos);
    }
    const char* why = "comptime cannot apply this operator to these operands";
    ComptimeValue* value = NULL;
    if (comptime_value_is_numeric(left) && comptime_value_is_numeric(right)) {
        value = comptime_numeric_binary(op, left, right, &why);
    } else if (left->type == COMPTIME_VALUE_BOOL && right->type == COMPTIME_VALUE_BOOL) {
        if (op == TOKEN_EQ) { value = comptime_value_from_bool(left->bool_value == right->bool_value); }
        if (op == TOKEN_NE) { value = comptime_value_from_bool(left->bool_value != right->bool_value); }
    } else {
        // No other pair of values has an operator here.
    }
    return value ? comptime_result_new(value, NULL, NULL) : comptime_refuse(why, pos);
}

// Evaluate a binary expression
static ComptimeResult* comptime_eval_binary_expr(ComptimeContext* ctx, ASTNode* expr) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    const bool logical = (binary->operator == TOKEN_AND) || (binary->operator == TOKEN_OR);
    
    ComptimeResult* left = comptime_eval_expression(ctx, binary->left);
    if (left->error) { return left; }
    // `false && f()` and `true || f()` do not run the right side.
    if (logical && comptime_value_is_truthy(left->value) == (binary->operator == TOKEN_OR)) { return left; }
    
    ComptimeResult* right = comptime_eval_expression(ctx, binary->right);
    if (right->error || logical) {
        comptime_result_free(left);
        return right;
    }
    
    ComptimeResult* result = comptime_apply_binary(ctx, binary->operator, left->value, right->value, expr->pos);
    comptime_result_free(left);
    comptime_result_free(right);
    return result;
}

// Evaluate a unary expression
static ComptimeResult* comptime_eval_unary_expr(ComptimeContext* ctx, ASTNode* expr) {
    UnaryExprNode* unary = (UnaryExprNode*)expr;
    
    ComptimeResult* operand_result = comptime_eval_expression(ctx, unary->operand);
    if (operand_result->error) {
        return operand_result;
    }
    
    const ComptimeValue* operand_val = operand_result->value;
    ComptimeValue* result_val = NULL;
    const char* why = "comptime cannot apply this operator to this operand";
    
    switch (unary->operator) {
        case TOKEN_MINUS:
            if (unary->operand->type == AST_LITERAL && operand_val->num_kind == TYPE_UINT64
                && (uint64_t)operand_val->int_value == (UINT64_C(1) << 63U)) {
                // -9223372036854775808. The literal alone needs a uint64. With
                // its sign it is the smallest int64, which has the same bits.
                result_val = comptime_value_from_int(operand_val->int_value);
            } else if (comptime_value_is_numeric(operand_val)) {
                result_val = comptime_numeric_negate(operand_val, &why);
            }
            break;
            
        case TOKEN_PLUS:
            if (comptime_value_is_numeric(operand_val)) {
                result_val = comptime_value_copy(operand_val);
            }
            break;
            
        case TOKEN_NOT:
            result_val = comptime_value_from_bool(!comptime_value_is_truthy(operand_val));
            break;
            
        case TOKEN_BIT_XOR:
        case TOKEN_BIT_NOT:
            if (comptime_value_is_numeric(operand_val)) {
                result_val = comptime_numeric_complement(operand_val, &why);
            }
            break;
            
        default:
            break;
    }
    
    comptime_result_free(operand_result);
    
    if (!result_val) {
        return comptime_result_new(NULL, comptime_error_new(why, expr->pos), NULL);
    }
    
    return comptime_result_new(result_val, NULL, NULL);
}

// Evaluate a function call
ComptimeResult* comptime_eval_function_call(ComptimeContext* ctx, ASTNode* call) {
    if (!ctx || !call || call->type != AST_CALL_EXPR) {
        return comptime_result_new(NULL, comptime_error_new("Invalid function call", (Position){0}), NULL);
    }
    
    CallExprNode* call_node = (CallExprNode*)call;
    
    // Check if it's a built-in intrinsic function (like @emit)
    if (call_node->function && call_node->function->type == AST_IDENTIFIER) {
        IdentifierNode* func_ident = (IdentifierNode*)call_node->function;
        
        if (strcmp(func_ident->name, "@emit") == 0) {
            // Handle @emit intrinsic
            // For now, assume args is a single argument node
            if (!call_node->args) {
                return comptime_result_new(NULL, comptime_error_new("@emit requires exactly one argument", call->pos), NULL);
            }
            
            ComptimeResult* arg_result = comptime_eval_expression(ctx, call_node->args);
            if (arg_result->error) {
                return arg_result;
            }
            
            return comptime_intrinsic_emit(ctx, arg_result->value);
        }
        
        if (strcmp(func_ident->name, "@typeof") == 0) {
            // Handle @typeof intrinsic
            if (!call_node->args) {
                return comptime_result_new(NULL, comptime_error_new("@typeof requires exactly one argument", call->pos), NULL);
            }
            
            ComptimeResult* arg_result = comptime_eval_expression(ctx, call_node->args);
            if (arg_result->error) {
                return arg_result;
            }
            
            return comptime_intrinsic_typeof(ctx, arg_result->value);
        }
        
        if (strcmp(func_ident->name, "@sizeof") == 0) {
            // Handle @sizeof intrinsic
            if (!call_node->args) {
                return comptime_result_new(NULL, comptime_error_new("@sizeof requires exactly one argument", call->pos), NULL);
            }
            
            ComptimeResult* arg_result = comptime_eval_expression(ctx, call_node->args);
            if (arg_result->error) {
                return arg_result;
            }
            
            return comptime_intrinsic_sizeof(ctx, arg_result->value);
        }

        // Non-intrinsic names land in the fallback below. User-defined
        // function calls dispatch through comptime_eval_function_call_enhanced
        // (see comptime_eval_expression's AST_CALL_EXPR arm), so this branch
        // only fires if the original handler is invoked directly with a
        // non-@-prefixed name — an API misuse rather than a comptime error.
    }
    
    return comptime_result_new(NULL, comptime_error_new("Complex function calls not supported in comptime evaluation", call->pos), NULL);
}

// The type of the number in a declared type: T for `?T`, `!T`, and the single named
// result `(r T)`. Any other type is its own answer.
static ASTNode* comptime_number_type(ASTNode* type_node) {
    while (type_node) {
        if (type_node->type == AST_NULLABLE_TYPE) {
            type_node = ((NullableTypeNode*)type_node)->base_type;
        } else if (type_node->type == AST_ERROR_UNION_TYPE) {
            type_node = ((ErrorUnionTypeNode*)type_node)->value_type;
        } else if (type_node->type == AST_STRUCT_TYPE && ((StructTypeNode*)type_node)->is_result_tuple) {
            const ASTNode* field = ((StructTypeNode*)type_node)->fields;
            if (!field || field->next || field->type != AST_VAR_DECL) { return NULL; }
            const VarDeclNode* result = (const VarDeclNode*)field;
            if (result->name_count != 1) {
                return NULL;   // several results: a comptime call has one value
            }
            type_node = result->type;
        } else {
            return type_node;
        }
    }
    return NULL;
}

// Whether the number in a declaration of `func` has the type of a type parameter.
static bool comptime_has_type_param(const ASTNode* func, ASTNode* type_node) {
    const ASTNode* named = comptime_number_type(type_node);
    if (!func || !named || (named->type != AST_IDENTIFIER && named->type != AST_BASIC_TYPE)) { return false; }
    const char* name = (named->type == AST_IDENTIFIER) ? ((const IdentifierNode*)named)->name
                                                       : ((const BasicTypeNode*)named)->name;
    for (const ASTNode* p = ((const FuncDeclNode*)func)->type_params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) { continue; }
        const VarDeclNode* group = (const VarDeclNode*)p;
        for (size_t i = 0; i < group->name_count; i++) {
            if (strcmp(group->names[i], name) == 0) { return true; }
        }
    }
    return false;
}

// Gives `v` the declared type `type_node`, or the default type when there is
// none (`x := v`). Only a number changes: the checker already accepted the
// program, so a bool or a string has its type. Returns an error result, or NULL.
static ComptimeResult* comptime_declare(const ComptimeContext* ctx, ComptimeValue* v, ASTNode* type_node, Position pos) {
    if (!comptime_value_is_numeric(v)) { return NULL; }
    if (!type_node) {
        comptime_numeric_default(v);
        return NULL;
    }
    const ComptimeContext* root = ctx->root;
    TypeKind kind = TYPE_UNKNOWN;
    if (comptime_has_type_param(ctx->func, type_node)) {
        // A type parameter has the type of its argument, which the value brings.
        // An untyped constant in the body brings none.
        kind = v->num_kind;
    } else if (root->resolve_type) {
        ASTNode* number_type = comptime_number_type(type_node);
        if (number_type) { kind = root->resolve_type(root->resolve_env, number_type); }
    } else {
        // No resolver: the type stays unknown, and the value is refused.
    }
    if (kind != TYPE_UNKNOWN && comptime_numeric_assign(v, kind)) { return NULL; }
    return comptime_result_new(NULL, comptime_error_new("Value does not have the declared type in comptime evaluation", pos), NULL);
}

// The zero value of a declared type, or NULL when comptime has none.
static ComptimeValue* comptime_zero(const ComptimeContext* ctx, ASTNode* type_node) {
    const ComptimeContext* root = ctx->root;
    if (!type_node || !root->resolve_type || comptime_has_type_param(ctx->func, type_node)) { return NULL; }
    const TypeKind kind = root->resolve_type(root->resolve_env, type_node);
    if (kind == TYPE_STRING) { return comptime_value_from_string(""); }
    if (kind == TYPE_BOOL) { return comptime_value_from_bool(false); }
    return comptime_numeric_zero(kind);
}

// Declares variable `name` in `ctx` with the value `v`, which it owns. Returns an
// error result, or NULL.
static ComptimeResult* comptime_bind(ComptimeContext* ctx, const char* name, ComptimeValue* v, ASTNode* type_node,
                                     Position pos) {
    ComptimeResult* refused = comptime_declare(ctx, v, type_node, pos);
    if (!refused && !comptime_context_bind_var(ctx, name, v)) { refused = comptime_refuse("Failed to bind variable", pos); }
    if (refused) { comptime_value_free(v); }
    return refused;
}

// Gives `v` the type of the variable that has the value `old`.
static bool comptime_convert_like(ComptimeValue* v, const ComptimeValue* old) {
    if (comptime_value_is_numeric(old)) { return comptime_numeric_assign(v, old->num_kind); }
    return v->type == old->type;
}

// The variable that an assignment names, or NULL for `s[i]`, `p.x` and so on. The
// engine runs before the checker reads the body, so `:=` can have these too.
static const char* comptime_target_name(const ASTNode* target) {
    return (target->type == AST_IDENTIFIER) ? ((const IdentifierNode*)target)->name : NULL;
}

// `target = v`: the value takes the type of the variable. Owns `v`. Returns an
// error result, or NULL.
static ComptimeResult* comptime_assign(const ComptimeContext* ctx, const ASTNode* target, ComptimeValue* v) {
    const char* name = comptime_target_name(target);
    ComptimeValue** slot = comptime_context_var_slot(ctx, name);
    ComptimeResult* refused = NULL;
    if (!name) {
        refused = comptime_refuse("comptime can assign to a variable only", target->pos);
    } else if (strcmp(name, "_") == 0) {
        slot = NULL;   // the value is dropped below
    } else if (!slot) {
        refused = comptime_refuse_name("comptime cannot assign to", name, target->pos);
    } else if (!comptime_convert_like(v, *slot)) {
        refused = comptime_refuse_name("the value does not have the type of", name, target->pos);
    } else {
        // The variable can take the value.
    }
    if (refused || !slot) {
        comptime_value_free(v);
        return refused;
    }
    comptime_value_free(*slot);
    *slot = v;
    return NULL;
}

// `target op= right`. Owns `right`.
static ComptimeResult* comptime_eval_update(ComptimeContext* ctx, ASTNode* target, TokenType op, ComptimeResult* right,
                                            Position pos) {
    if (right->error) { return right; }
    ComptimeResult* left = comptime_eval_expression(ctx, target);
    if (left->error) {
        comptime_result_free(right);
        return left;
    }
    ComptimeResult* updated = comptime_apply_binary(ctx, op, left->value, right->value, pos);
    comptime_result_free(left);
    comptime_result_free(right);
    if (updated->error) { return updated; }
    ComptimeResult* refused = comptime_assign(ctx, target, comptime_take_value(updated));
    return refused ? refused : comptime_done(COMPTIME_FLOW_NEXT);
}

// Whether `:=` declares `name` here. A name that this scope has is assigned. The
// parameters are in the scope of the body in Go, and one context above it here.
static bool comptime_short_decl_declares(const ComptimeContext* ctx, const char* name) {
    const ComptimeContext* outer = ctx->parent;
    const bool is_body = outer && outer->parent && outer->func != outer->parent->func;
    return strcmp(name, "_") != 0 && !comptime_context_binds_var(ctx, name)
           && !(is_body && comptime_context_binds_var(outer, name));
}

// `a, b = b, a+b` and `a, b := 0, 1`.
static ComptimeResult* comptime_eval_multi_assign(ComptimeContext* ctx, const MultiAssignNode* assign) {
    ComptimeResult* refused = NULL;
    ComptimeValue** values = xcalloc(assign->count, sizeof(*values));
    size_t count = 0;
    // The right side is complete before the first name changes.
    for (ASTNode* v = assign->values; v && !refused && count < assign->count; v = v->next) {
        ComptimeResult* result = comptime_eval_expression(ctx, v);
        if (result->error) {
            refused = result;
        } else {
            values[count] = comptime_take_value(result);
            count++;
        }
    }
    if (!refused && count != assign->count) {
        refused = comptime_refuse("comptime cannot evaluate a call with several results", assign->base.pos);
    }
    const ASTNode* target = assign->targets;
    for (size_t i = 0; i < count; i++) {
        if (refused) {
            comptime_value_free(values[i]);
        } else {
            const char* name = assign->is_short_decl ? comptime_target_name(target) : NULL;
            const bool declares = name && comptime_short_decl_declares(ctx, name);
            if (declares) { comptime_numeric_default(values[i]); }
            refused = declares ? comptime_bind(ctx, name, values[i], NULL, target->pos)
                               : comptime_assign(ctx, target, values[i]);
        }
        target = target->next;
    }
    free(values);
    return refused ? refused : comptime_done(COMPTIME_FLOW_NEXT);
}

// An expression as a statement. The parser gives an assignment this shape too.
static ComptimeResult* comptime_eval_expr_stmt(ComptimeContext* ctx, ASTNode* expr) {
    if (expr && expr->type == AST_BINARY_EXPR) {
        const BinaryExprNode* binary = (const BinaryExprNode*)expr;
        ASTNode* target = binary->left;
        ASTNode* source = binary->right;
        const TokenType op = token_compound_base(binary->operator);
        if (op != TOKEN_UNKNOWN) {
            return comptime_eval_update(ctx, target, op, comptime_eval_expression(ctx, source), expr->pos);
        }
        if (binary->operator == TOKEN_ASSIGN) {
            ComptimeResult* right = comptime_eval_expression(ctx, source);
            if (right->error) { return right; }
            ComptimeResult* refused = comptime_assign(ctx, target, comptime_take_value(right));
            return refused ? refused : comptime_done(COMPTIME_FLOW_NEXT);
        }
    }
    if (expr && expr->type == AST_POSTFIX_EXPR) {
        const PostfixExprNode* postfix = (const PostfixExprNode*)expr;
        if (postfix->operator == TOKEN_INCREMENT || postfix->operator == TOKEN_DECREMENT) {
            ASTNode* target = postfix->operand;
            const TokenType op = (postfix->operator == TOKEN_INCREMENT) ? TOKEN_PLUS : TOKEN_MINUS;
            ComptimeResult* one = comptime_result_new(comptime_value_from_int(1), NULL, NULL);
            return comptime_eval_update(ctx, target, op, one, expr->pos);
        }
    }
    return comptime_eval_expression(ctx, expr);
}

static ComptimeResult* comptime_eval_const_decl(ComptimeContext* ctx, const ConstDeclNode* decl) {
    if (decl->name_count != 1u) {
        return comptime_refuse("comptime cannot evaluate a declaration of several constants", decl->base.pos);
    }
    ASTNode* source = decl->values;
    ASTNode* type = decl->type;
    ComptimeResult* init = comptime_eval_expression(ctx, source);
    if (init->error) { return init; }
    ComptimeValue* value = comptime_take_value(init);
    if (type) {
        ComptimeResult* refused = comptime_bind(ctx, decl->names[0], value, type, decl->base.pos);
        return refused ? refused : comptime_done(COMPTIME_FLOW_NEXT);
    }
    // `const k = 5` stays untyped.
    if (!comptime_context_bind_var(ctx, decl->names[0], value)) {
        comptime_value_free(value);
        return comptime_refuse("Failed to bind constant", decl->base.pos);
    }
    return comptime_done(COMPTIME_FLOW_NEXT);
}

static ComptimeResult* comptime_eval_var_decl(ComptimeContext* ctx, const VarDeclNode* decl) {
    if (decl->values && decl->name_count != 1u) {
        return comptime_refuse("comptime cannot evaluate a call with several results", decl->base.pos);
    }
    ASTNode* source = decl->values;
    ASTNode* type = decl->type;
    for (size_t i = 0; i < decl->name_count; i++) {
        ComptimeValue* value = NULL;
        if (source) {
            ComptimeResult* init = comptime_eval_expression(ctx, source);
            if (init->error) { return init; }
            value = comptime_take_value(init);
        } else {
            value = comptime_zero(ctx, type);
            if (!value) {
                return comptime_refuse_name("comptime supports numbers, strings and bools, not the type of variable", decl->names[i],
                                            decl->base.pos);
            }
        }
        ComptimeResult* refused = comptime_bind(ctx, decl->names[i], value, type, decl->base.pos);
        if (refused) { return refused; }
    }
    return comptime_done(COMPTIME_FLOW_NEXT);
}

// Evaluate a block at compile time
ComptimeResult* comptime_eval_block(ComptimeContext* ctx, ASTNode* block) {
    if (!ctx || !block || block->type != AST_BLOCK_STMT) {
        return comptime_result_new(NULL, comptime_error_new("Invalid context or block", (Position){0}), NULL);
    }
    
    BlockStmtNode* block_node = (BlockStmtNode*)block;
    ComptimeResult* last_result = NULL;
    
    // Create a new context for the block scope
    ComptimeContext* block_ctx = comptime_context_new(ctx);
    if (!block_ctx) {
        return comptime_result_new(NULL, comptime_error_new("Failed to create block context", block->pos), NULL);
    }
    
    // A return, a break or a continue skips the rest of the block. The function or
    // the loop around the block acts on it.
    for (ASTNode* stmt = block_node->statements; stmt; stmt = stmt->next) {
        comptime_result_free(last_result);
        last_result = comptime_eval_statement(block_ctx, stmt);

        if (last_result->error || last_result->flow != COMPTIME_FLOW_NEXT) {
            comptime_context_free(block_ctx);
            return last_result;
        }
    }
    
    // Copy generated code from block context to parent
    if (block_ctx->generated_code) {
        // TODO: Merge generated code properly
    }
    
    comptime_context_free(block_ctx);
    
    return last_result ? last_result : comptime_done(COMPTIME_FLOW_NEXT);
}

// Main entry point for compile-time execution
ComptimeResult* execute_comptime_block(ASTNode* comptime_block, ComptimeContext* global_ctx) {
    if (!comptime_block || comptime_block->type != AST_COMPTIME_BLOCK) {
        return comptime_result_new(NULL, comptime_error_new("Invalid comptime block", (Position){0}), NULL);
    }
    
    ComptimeBlockNode* block = (ComptimeBlockNode*)comptime_block;
    
    // Create execution context if not provided
    ComptimeContext* ctx = global_ctx;
    bool created_context = false;
    if (!ctx) {
        ctx = comptime_context_new(NULL);
        if (!ctx) {
            return comptime_result_new(NULL, comptime_error_new("Failed to create comptime context", comptime_block->pos), NULL);
        }
        created_context = true;
    }
    
    comptime_context_reset_steps(ctx);

    // Execute the block body
    ComptimeResult* result = comptime_eval_block(ctx, block->body);
    
    // Copy generated code from context to result
    if (ctx->generated_code && !result->generated_code) {
        result->generated_code = xstrdup(ctx->generated_code);
    }
    
    if (created_context) {
        comptime_context_free(ctx);
    }
    
    return result;
}

// Execute a user-defined function. `ctx` is the context that binds the function
// (comptime_context_func_scope), so the body cannot see the caller's locals.
ComptimeResult* comptime_call_user_function(ComptimeContext* ctx, ASTNode* func_node, 
                                           ComptimeValue** args, size_t arg_count) {
    if (!ctx || !func_node || func_node->type != AST_FUNC_DECL) {
        return comptime_result_new(NULL, comptime_error_new("Invalid function for comptime call", (Position){0}), NULL);
    }
    
    FuncDeclNode* func = (FuncDeclNode*)func_node;
    
    ComptimeResult* over_budget = comptime_charge_step(ctx, func_node->pos);
    if (over_budget) { return over_budget; }

    // Check recursion depth
    // The depth lives on the root context and follows the call chain: block
    // and loop contexts are new scopes, not new calls, so a per-context
    // counter would restart at 0 inside every function body.
    if (ctx->root->current_recursion_depth >= ctx->max_recursion_depth) {
        return comptime_result_new(NULL, comptime_error_new(GOO_COMPTIME_DEPTH_ERROR, func_node->pos), NULL);
    }
    
    // Create new context for function scope
    ComptimeContext* func_ctx = comptime_context_new(ctx);
    if (!func_ctx) {
        return comptime_result_new(NULL, comptime_error_new("Failed to create function context", func_node->pos), NULL);
    }
    
    func_ctx->func = func_node;
    
    ctx->root->current_recursion_depth++;
    
    // Bind arguments to parameters using the parameters' real names from
    // func->params. Each param decl is an AST_VAR_DECL with names[]/name_count,
    // so a single decl may declare several params (e.g. `a, b int`). Walk both
    // axes in lockstep with the flat args[] array.
    size_t arg_idx = 0;
    for (ASTNode* p = func->params; p && arg_idx < arg_count; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        VarDeclNode* pd = (VarDeclNode*)p;
        for (size_t n = 0; n < pd->name_count && arg_idx < arg_count; n++) {
            ComptimeResult* over_bytes = comptime_charge_bytes(ctx, comptime_value_bytes(args[arg_idx]), func_node->pos);
            if (over_bytes) {
                ctx->root->current_recursion_depth--;
                comptime_context_free(func_ctx);
                return over_bytes;
            }
            ComptimeValue* bound = comptime_value_copy(args[arg_idx]);
            // The checker infers T from the default type of an untyped argument.
            if (comptime_has_type_param(func_node, pd->type)) { comptime_numeric_default(bound); }
            ComptimeResult* mismatch = comptime_declare(func_ctx, bound, pd->type, func_node->pos);
            if (mismatch) {
                comptime_value_free(bound);
                ctx->root->current_recursion_depth--;
                comptime_context_free(func_ctx);
                return mismatch;
            }
            if (!comptime_context_bind_var(func_ctx, pd->names[n], bound)) {
                ctx->root->current_recursion_depth--;
                comptime_context_free(func_ctx);
                return comptime_result_new(NULL, comptime_error_new("Failed to bind function parameter", func_node->pos), NULL);
            }
            arg_idx++;
        }
    }
    
    // Execute function body
    ComptimeResult* result = comptime_eval_block(func_ctx, func->body);
    if (!result->error && result->flow != COMPTIME_FLOW_RETURN && func->return_type) {
        comptime_result_free(result);
        result = comptime_refuse("the call ends without a return", func_node->pos);
    }
    
    if (result && !result->error && comptime_value_is_numeric(result->value)) {
        ComptimeResult* mismatch = comptime_declare(func_ctx, result->value, func->return_type, func_node->pos);
        if (mismatch) {
            comptime_result_free(result);
            result = mismatch;
        }
    }
    
    // Copy generated code from function context
    if (func_ctx->generated_code && result && !result->generated_code) {
        result->generated_code = xstrdup(func_ctx->generated_code);
    }
    
    ctx->root->current_recursion_depth--;
    comptime_context_free(func_ctx);
    return result;
}

// Enhanced function call evaluation with user-defined functions
ComptimeResult* comptime_eval_function_call_enhanced(ComptimeContext* ctx, ASTNode* call) {
    if (!ctx || !call || call->type != AST_CALL_EXPR) {
        return comptime_result_new(NULL, comptime_error_new("Invalid function call", (Position){0}), NULL);
    }
    
    CallExprNode* call_node = (CallExprNode*)call;
    
    // Check if it's a built-in intrinsic function
    if (call_node->function && call_node->function->type == AST_IDENTIFIER) {
        IdentifierNode* func_ident = (IdentifierNode*)call_node->function;
        
        // Handle built-in intrinsics first
        if (func_ident->name[0] == '@') {
            // This is handled in the original function
            return comptime_eval_function_call(ctx, call);
        }
        
        // Look up user-defined function
        ComptimeContext* func_scope = comptime_context_func_scope(ctx, func_ident->name);
        if (func_scope) {
            ASTNode* func_node = comptime_context_lookup_func(func_scope, func_ident->name);
            // Evaluate each argument in the call site's context, threading the
            // resulting ComptimeValue* into a flat args[] array for the callee.
            // Args are a linked list (CallExprNode.args -> next). On any
            // argument-evaluation error we free everything evaluated so far
            // and bubble the error up.
            ComptimeValue* args[16];
            size_t actual_arg_count = 0;
            for (ASTNode* a = call_node->args; a && actual_arg_count < 16; a = a->next) {
                ComptimeResult* arg_res = comptime_eval_expression(ctx, a);
                if (!arg_res || arg_res->error || !arg_res->value) {
                    for (size_t i = 0; i < actual_arg_count; i++) {
                        comptime_value_free(args[i]);
                    }
                    if (arg_res) return arg_res;
                    return comptime_result_new(NULL, comptime_error_new("Argument evaluation failed", call->pos), NULL);
                }
                args[actual_arg_count++] = arg_res->value;
                arg_res->value = NULL; // ownership transferred into args[]
                comptime_result_free(arg_res);
            }

            ComptimeResult* call_res = comptime_call_user_function(func_scope, func_node, args, actual_arg_count);

            // The callee copied each arg into its scope (comptime_value_copy in
            // the bind loop), so the originals here are ours to free.
            for (size_t i = 0; i < actual_arg_count; i++) {
                comptime_value_free(args[i]);
            }

            // The return ends the callee, not the caller.
            if (call_res) { call_res->flow = COMPTIME_FLOW_NEXT; }
            return call_res;
        }
        
        // Function not found
        return comptime_refuse_name("comptime cannot call", func_ident->name, call->pos);
    }
    
    return comptime_refuse("comptime cannot call a method or a function of another package", call->pos);
}

// Evaluate an if statement
static ComptimeResult* comptime_eval_if_stmt(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt || stmt->type != AST_IF_STMT) {
        return comptime_result_new(NULL, comptime_error_new("Invalid if statement", (Position){0}), NULL);
    }
    
    IfStmtNode* if_stmt = (IfStmtNode*)stmt;
    
    // Evaluate condition
    ComptimeResult* cond_result = comptime_eval_expression(ctx, if_stmt->condition);
    if (cond_result->error) {
        return cond_result;
    }
    
    bool condition_true = comptime_value_is_truthy(cond_result->value);
    comptime_result_free(cond_result);
    
    ASTNode* branch = condition_true ? if_stmt->then_stmt : if_stmt->else_stmt;
    return branch ? comptime_eval_statement(ctx, branch) : comptime_done(COMPTIME_FLOW_NEXT);
}

// Runs the iterations of a loop. `loop_ctx` has the variables of its init clause.
static ComptimeResult* comptime_run_loop(ComptimeContext* loop_ctx, const ForStmtNode* loop) {
    ASTNode* test = loop->condition;
    ASTNode* block = loop->body;
    ASTNode* step = loop->post;
    size_t iterations = 0;
    while (true) {
        ComptimeResult* over_budget = comptime_charge_step(loop_ctx, loop->base.pos);
        if (over_budget) { return over_budget; }

        if (test) {
            ComptimeResult* condition = comptime_eval_expression(loop_ctx, test);
            if (condition->error) { return condition; }
            const bool more = comptime_value_is_truthy(condition->value);
            comptime_result_free(condition);
            if (!more) { return comptime_done(COMPTIME_FLOW_NEXT); }
        }
        if (iterations >= GOO_COMPTIME_LOOP_LIMIT) { return comptime_refuse(GOO_COMPTIME_LOOP_ERROR, loop->base.pos); }
        iterations++;

        ComptimeResult* body = comptime_eval_statement(loop_ctx, block);
        if (body->error || body->flow == COMPTIME_FLOW_RETURN) { return body; }
        const bool leaves = (body->flow == COMPTIME_FLOW_BREAK);
        comptime_result_free(body);
        if (leaves) { return comptime_done(COMPTIME_FLOW_NEXT); }

        if (step) {
            ComptimeResult* post = comptime_eval_statement(loop_ctx, step);
            if (post->error) { return post; }
            comptime_result_free(post);
        }
    }
}

// Evaluate a for statement
static ComptimeResult* comptime_eval_for_stmt(ComptimeContext* ctx, const ForStmtNode* loop) {
    if (loop->range_expr) { return comptime_refuse("comptime cannot evaluate a range loop", loop->base.pos); }
    
    ComptimeContext* loop_ctx = comptime_context_new(ctx);
    if (!loop_ctx) { return comptime_refuse("Failed to create loop context", loop->base.pos); }
    
    ASTNode* init = loop->init;
    ComptimeResult* result = init ? comptime_eval_statement(loop_ctx, init) : NULL;
    if (!result || !result->error) {
        comptime_result_free(result);
        result = comptime_run_loop(loop_ctx, loop);
    }
    
    // Copy generated code from loop context
    if (loop_ctx->generated_code && !result->generated_code) {
        result->generated_code = xstrdup(loop_ctx->generated_code);
    }
    comptime_context_free(loop_ctx);
    return result;
}

// Evaluate a return statement
static ComptimeResult* comptime_eval_return_stmt(ComptimeContext* ctx, const ReturnStmtNode* return_stmt) {
    ASTNode* value = return_stmt->values;
    if (!value) { return comptime_done(COMPTIME_FLOW_RETURN); }
    ComptimeResult* result = comptime_eval_expression(ctx, value);
    if (!result->error) { result->flow = COMPTIME_FLOW_RETURN; }
    return result;
}

// Evaluate a statement at compile time
ComptimeResult* comptime_eval_statement(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt) { return comptime_refuse("Invalid context or statement", (Position){0}); }
    
    switch (stmt->type) {
        case AST_EXPR_STMT:     return comptime_eval_expr_stmt(ctx, ((ExprStmtNode*)stmt)->expr);
        case AST_CONST_DECL:    return comptime_eval_const_decl(ctx, (const ConstDeclNode*)stmt);
        case AST_VAR_DECL:      return comptime_eval_var_decl(ctx, (const VarDeclNode*)stmt);
        case AST_MULTI_ASSIGN:  return comptime_eval_multi_assign(ctx, (const MultiAssignNode*)stmt);
        case AST_BLOCK_STMT:    return comptime_eval_block(ctx, stmt);
        case AST_IF_STMT:       return comptime_eval_if_stmt(ctx, stmt);
        case AST_FOR_STMT:      return comptime_eval_for_stmt(ctx, (const ForStmtNode*)stmt);
        case AST_RETURN_STMT:   return comptime_eval_return_stmt(ctx, (const ReturnStmtNode*)stmt);
        case AST_BREAK_STMT:    return comptime_done(COMPTIME_FLOW_BREAK);
        case AST_CONTINUE_STMT: return comptime_done(COMPTIME_FLOW_CONTINUE);
        case AST_FUNC_DECL:
            return comptime_context_bind_func(ctx, ((FuncDeclNode*)stmt)->name, stmt)
                       ? comptime_done(COMPTIME_FLOW_NEXT)
                       : comptime_refuse("Failed to bind function", stmt->pos);
        default:
            return comptime_refuse_form(stmt);
    }
}

// Constant folding optimization
ComptimeValue* comptime_constant_fold(ComptimeContext* ctx, ASTNode* expr) {
    if (!ctx || !expr) return NULL;
    
    // Only fold simple expressions that don't have side effects
    switch (expr->type) {
        case AST_LITERAL:
            return comptime_value_from_literal(expr);
            
        case AST_BINARY_EXPR: {
            BinaryExprNode* binary = (BinaryExprNode*)expr;
            
            // Try to fold both operands
            ComptimeValue* left = comptime_constant_fold(ctx, binary->left);
            ComptimeValue* right = comptime_constant_fold(ctx, binary->right);
            
            if (left && right) {
                // Both operands are constants, perform the operation
                ComptimeResult* result = comptime_eval_expression(ctx, expr);
                if (result && !result->error) {
                    ComptimeValue* folded = result->value;
                    result->value = NULL; // Transfer ownership
                    comptime_result_free(result);
                    comptime_value_free(left);
                    comptime_value_free(right);
                    return folded;
                }
                comptime_result_free(result);
            }
            
            comptime_value_free(left);
            comptime_value_free(right);
            return NULL;
        }
        
        case AST_UNARY_EXPR: {
            UnaryExprNode* unary = (UnaryExprNode*)expr;
            
            ComptimeValue* operand = comptime_constant_fold(ctx, unary->operand);
            if (operand) {
                ComptimeResult* result = comptime_eval_expression(ctx, expr);
                if (result && !result->error) {
                    ComptimeValue* folded = result->value;
                    result->value = NULL;
                    comptime_result_free(result);
                    comptime_value_free(operand);
                    return folded;
                }
                comptime_result_free(result);
            }
            
            comptime_value_free(operand);
            return NULL;
        }
        
        case AST_IDENTIFIER: {
            IdentifierNode* ident = (IdentifierNode*)expr;
            ComptimeValue* value = comptime_context_lookup_var(ctx, ident->name);
            
            // Only fold if it's a constant (we'd need additional metadata to track this)
            if (value) {
                return comptime_value_copy(value);
            }
            return NULL;
        }
        
        default:
            return NULL; // Cannot fold
    }
}

// Check if an expression can be evaluated at compile time
bool comptime_is_evaluable(ComptimeContext* ctx, ASTNode* expr) {
    if (!ctx || !expr) return false;
    
    switch (expr->type) {
        case AST_LITERAL:
            return true;
            
        case AST_IDENTIFIER: {
            IdentifierNode* ident = (IdentifierNode*)expr;
            ComptimeValue* value = comptime_context_lookup_var(ctx, ident->name);
            return value != NULL;
        }
        
        case AST_BINARY_EXPR: {
            BinaryExprNode* binary = (BinaryExprNode*)expr;
            return comptime_is_evaluable(ctx, binary->left) && 
                   comptime_is_evaluable(ctx, binary->right);
        }
        
        case AST_UNARY_EXPR: {
            UnaryExprNode* unary = (UnaryExprNode*)expr;
            return comptime_is_evaluable(ctx, unary->operand);
        }
        
        case AST_CALL_EXPR: {
            CallExprNode* call = (CallExprNode*)expr;
            
            // Check if it's a comptime intrinsic
            if (call->function && call->function->type == AST_IDENTIFIER) {
                IdentifierNode* func_ident = (IdentifierNode*)call->function;
                if (func_ident->name[0] == '@') {
                    return true; // Intrinsics are always evaluable
                }
                
                // Check if it's a user-defined function
                ASTNode* func_node = comptime_context_lookup_func(ctx, func_ident->name);
                return func_node != NULL;
            }
            
            return false;
        }
        
        default:
            return false;
    }
}
