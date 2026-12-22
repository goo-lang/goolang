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
static ComptimeResult* comptime_charge_bytes(ComptimeContext* ctx, size_t n, Position pos);
static ComptimeResult* comptime_eval_unary_expr(ComptimeContext* ctx, ASTNode* expr);
static ComptimeResult* comptime_eval_identifier(ComptimeContext* ctx, ASTNode* expr);
// Non-static — also called from the bridge (comptime_types.c, type_checker glue).
// Forward-declared here because the block walker at line ~1085 calls it before
// its definition further down the file.
ComptimeResult* comptime_eval_statement_enhanced(ComptimeContext* ctx, ASTNode* stmt);
ComptimeResult* comptime_eval_function_call_enhanced(ComptimeContext* ctx, ASTNode* call);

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
            return comptime_result_new(value, NULL, NULL);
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
        
        default: {
            char error_msg[256];
            snprintf(error_msg, sizeof(error_msg), "Unsupported expression type in comptime evaluation: %d", expr->type);
            return comptime_result_new(NULL, comptime_error_new(error_msg, expr->pos), NULL);
        }
    }
}

// Evaluate an identifier
static ComptimeResult* comptime_eval_identifier(ComptimeContext* ctx, ASTNode* expr) {
    IdentifierNode* ident = (IdentifierNode*)expr;
    ComptimeValue* value = comptime_context_lookup_var(ctx, ident->name);
    
    if (!value) {
        char error_msg[256];
        snprintf(error_msg, sizeof(error_msg), "Undefined variable in comptime context: %s", ident->name);
        return comptime_result_new(NULL, comptime_error_new(error_msg, expr->pos), NULL);
    }
    
    return comptime_result_new(comptime_value_copy(value), NULL, NULL);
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

// Evaluate a binary expression
static ComptimeResult* comptime_eval_binary_expr(ComptimeContext* ctx, ASTNode* expr) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    
    // Evaluate left operand
    ComptimeResult* left_result = comptime_eval_expression(ctx, binary->left);
    if (left_result->error) {
        return left_result;
    }
    
    // Evaluate right operand
    ComptimeResult* right_result = comptime_eval_expression(ctx, binary->right);
    if (right_result->error) {
        comptime_result_free(left_result);
        return right_result;
    }
    
    const ComptimeValue* left_val = left_result->value;
    const ComptimeValue* right_val = right_result->value;
    ComptimeValue* result_val = NULL;
    
    if (binary->operator == TOKEN_PLUS
        && (left_val->type == COMPTIME_VALUE_STRING || right_val->type == COMPTIME_VALUE_STRING)) {
        ComptimeResult* joined = comptime_concat(ctx, left_val, right_val, expr->pos);
        comptime_result_free(left_result);
        comptime_result_free(right_result);
        return joined;
    }
    
    const char* why = "Type error in binary operation";
    const bool both_bool = left_val->type == COMPTIME_VALUE_BOOL && right_val->type == COMPTIME_VALUE_BOOL;
    
    switch (binary->operator) {
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
        case TOKEN_DIVIDE:
        case TOKEN_EQ:
        case TOKEN_NE:
        case TOKEN_LT:
        case TOKEN_LE:
        case TOKEN_GT:
        case TOKEN_GE:
            if (comptime_value_is_numeric(left_val) && comptime_value_is_numeric(right_val)) {
                result_val = comptime_numeric_binary(binary->operator, left_val, right_val, &why);
            } else if (both_bool && binary->operator == TOKEN_EQ) {
                result_val = comptime_value_from_bool(left_val->bool_value == right_val->bool_value);
            } else if (both_bool && binary->operator == TOKEN_NE) {
                result_val = comptime_value_from_bool(left_val->bool_value != right_val->bool_value);
            }
            break;
            
        case TOKEN_AND:
            result_val = comptime_value_from_bool(comptime_value_is_truthy(left_val) && comptime_value_is_truthy(right_val));
            break;
            
        case TOKEN_OR:
            result_val = comptime_value_from_bool(comptime_value_is_truthy(left_val) || comptime_value_is_truthy(right_val));
            break;
            
        default: {
            char error_msg[256];
            snprintf(error_msg, sizeof(error_msg), "Unsupported binary operator in comptime evaluation: %d", binary->operator);
            comptime_result_free(left_result);
            comptime_result_free(right_result);
            return comptime_result_new(NULL, comptime_error_new(error_msg, expr->pos), NULL);
        }
    }
    
    comptime_result_free(left_result);
    comptime_result_free(right_result);
    
    if (!result_val) {
        return comptime_result_new(NULL, comptime_error_new(why, expr->pos), NULL);
    }
    
    return comptime_result_new(result_val, NULL, NULL);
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
    const char* why = "Type error in unary operation";
    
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
            
        default: {
            char error_msg[256];
            snprintf(error_msg, sizeof(error_msg), "Unsupported unary operator in comptime evaluation: %d", unary->operator);
            comptime_result_free(operand_result);
            return comptime_result_new(NULL, comptime_error_new(error_msg, expr->pos), NULL);
        }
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

// Evaluate a statement at compile time
ComptimeResult* comptime_eval_statement(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt) {
        return comptime_result_new(NULL, comptime_error_new("Invalid context or statement", (Position){0}), NULL);
    }
    
    switch (stmt->type) {
        case AST_EXPR_STMT: {
            ExprStmtNode* expr_stmt = (ExprStmtNode*)stmt;
            return comptime_eval_expression(ctx, expr_stmt->expr);
        }
        
        case AST_CONST_DECL: {
            ConstDeclNode* const_decl = (ConstDeclNode*)stmt;
            
            // For simplicity, handle single constant declaration
            if (const_decl->name_count != 1) {
                return comptime_result_new(NULL, comptime_error_new("Multiple constants not supported in comptime", stmt->pos), NULL);
            }
            
            // Evaluate the initializer expression
            ComptimeResult* init_result = comptime_eval_expression(ctx, const_decl->values);
            if (init_result->error) {
                return init_result;
            }
            if (const_decl->type) {   // `const k = 5` stays untyped
                ComptimeResult* mismatch = comptime_declare(ctx, init_result->value, const_decl->type, stmt->pos);
                if (mismatch) {
                    comptime_result_free(init_result);
                    return mismatch;
                }
            }
            
            // Bind the constant in the context
            if (!comptime_context_bind_var(ctx, const_decl->names[0], comptime_value_copy(init_result->value))) {
                comptime_result_free(init_result);
                return comptime_result_new(NULL, comptime_error_new("Failed to bind constant", stmt->pos), NULL);
            }
            
            return init_result;
        }
        
        case AST_VAR_DECL: {
            VarDeclNode* var_decl = (VarDeclNode*)stmt;
            
            // For simplicity, handle single variable declaration
            if (var_decl->name_count != 1) {
                return comptime_result_new(NULL, comptime_error_new("Multiple variables not supported in comptime", stmt->pos), NULL);
            }
            
            ComptimeValue* init_val = NULL;
            if (var_decl->values) {
                ComptimeResult* init_result = comptime_eval_expression(ctx, var_decl->values);
                if (init_result->error) {
                    return init_result;
                }
                init_val = init_result->value;
                init_result->value = NULL; // Transfer ownership
                comptime_result_free(init_result);
                ComptimeResult* mismatch = comptime_declare(ctx, init_val, var_decl->type, stmt->pos);
                if (mismatch) {
                    comptime_value_free(init_val);
                    return mismatch;
                }
            } else {
                init_val = comptime_value_new(COMPTIME_VALUE_UNDEFINED);
            }
            
            // Bind the variable in the context
            if (!comptime_context_bind_var(ctx, var_decl->names[0], init_val)) {
                comptime_value_free(init_val);
                return comptime_result_new(NULL, comptime_error_new("Failed to bind variable", stmt->pos), NULL);
            }
            
            return comptime_result_new(comptime_value_copy(init_val), NULL, NULL);
        }
        
        default: {
            char error_msg[256];
            snprintf(error_msg, sizeof(error_msg), "Unsupported statement type in comptime evaluation: %d", stmt->type);
            return comptime_result_new(NULL, comptime_error_new(error_msg, stmt->pos), NULL);
        }
    }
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
    
    // Walk the statement linked list. Dispatch via _enhanced so IF/FOR/RETURN
    // statements are evaluated (the non-enhanced switch only knows EXPR/CONST/VAR).
    // Stop and propagate immediately on error or on a return-statement result so
    // the function's return value isn't overwritten by a trailing statement.
    for (ASTNode* stmt = block_node->statements; stmt; stmt = stmt->next) {
        comptime_result_free(last_result);
        last_result = comptime_eval_statement_enhanced(block_ctx, stmt);

        if (!last_result) break;
        if (last_result->error || last_result->is_return) {
            comptime_context_free(block_ctx);
            return last_result;
        }
    }
    
    // Copy generated code from block context to parent
    if (block_ctx->generated_code) {
        // TODO: Merge generated code properly
    }
    
    comptime_context_free(block_ctx);
    
    if (!last_result) {
        last_result = comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
    }
    
    return last_result;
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

// Forward declarations for control flow
static ComptimeResult* comptime_eval_if_stmt(ComptimeContext* ctx, ASTNode* stmt);
static ComptimeResult* comptime_eval_for_stmt(ComptimeContext* ctx, ASTNode* stmt);
static ComptimeResult* comptime_eval_return_stmt(ComptimeContext* ctx, ASTNode* stmt);

// Charge one step against the evaluation's total budget. Returns an error
// result once the budget is spent, otherwise NULL.
static ComptimeResult* comptime_charge_step(ComptimeContext* ctx, Position pos) {
    if (++ctx->root->steps <= GOO_COMPTIME_STEP_BUDGET) { return NULL; }
    return comptime_result_new(NULL, comptime_error_new(
        GOO_COMPTIME_BUDGET_ERROR, pos), NULL);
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
    return comptime_result_new(NULL, comptime_error_new(GOO_COMPTIME_BYTE_ERROR, pos), NULL);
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

            // A return-statement-carrying result should propagate the *value*
            // up but not the is_return flag — the call expression is itself a
            // value-producing expression, not a return inside the caller.
            if (call_res) call_res->is_return = false;
            return call_res;
        }
        
        // Function not found
        char error_msg[256];
        snprintf(error_msg, sizeof(error_msg), "Undefined function in comptime context: %s", func_ident->name);
        return comptime_result_new(NULL, comptime_error_new(error_msg, call->pos), NULL);
    }
    
    return comptime_result_new(NULL, comptime_error_new("Complex function calls not supported in comptime evaluation", call->pos), NULL);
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
    
    // Execute appropriate branch via the enhanced dispatcher so block bodies
    // (the common case — `if cond { return n }`) and nested if/for/return
    // statements are handled. The non-enhanced dispatcher only knows
    // EXPR/CONST/VAR_DECL.
    if (condition_true) {
        return comptime_eval_statement_enhanced(ctx, if_stmt->then_stmt);
    } else if (if_stmt->else_stmt) {
        return comptime_eval_statement_enhanced(ctx, if_stmt->else_stmt);
    } else {
        // No else branch, return null
        return comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
    }
}

// Evaluate a for statement (simplified)
static ComptimeResult* comptime_eval_for_stmt(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt || stmt->type != AST_FOR_STMT) {
        return comptime_result_new(NULL, comptime_error_new("Invalid for statement", (Position){0}), NULL);
    }
    
    ForStmtNode* for_stmt = (ForStmtNode*)stmt;
    
    // Create new scope for the loop
    ComptimeContext* loop_ctx = comptime_context_new(ctx);
    if (!loop_ctx) {
        return comptime_result_new(NULL, comptime_error_new("Failed to create loop context", stmt->pos), NULL);
    }
    
    ComptimeResult* last_result = NULL;
    
    // Execute initialization if present
    // The init result has its own variable. last_result holds only the result
    // of a body, and every later path frees or returns it: a freed init result
    // left in it was freed a second time before the first body (issue #537).
    if (for_stmt->init) {
        ComptimeResult* init_result = comptime_eval_statement(loop_ctx, for_stmt->init);
        if (init_result->error) {
            comptime_context_free(loop_ctx);
            return init_result;
        }
        comptime_result_free(init_result);
    }
    
    // Loop execution with iteration limit
    size_t max_iterations = 1000; // Prevent infinite loops
    size_t iteration_count = 0;
    
    while (iteration_count < max_iterations) {
        ComptimeResult* over_budget = comptime_charge_step(loop_ctx, stmt->pos);
        if (over_budget) {
            comptime_result_free(last_result);
            comptime_context_free(loop_ctx);
            return over_budget;
        }

        // Check condition if present
        if (for_stmt->condition) {
            ComptimeResult* cond_result = comptime_eval_expression(loop_ctx, for_stmt->condition);
            if (cond_result->error) {
                comptime_context_free(loop_ctx);
                return cond_result;
            }
            
            bool should_continue = comptime_value_is_truthy(cond_result->value);
            comptime_result_free(cond_result);
            
            if (!should_continue) {
                break;
            }
        }
        
        // Execute body
        comptime_result_free(last_result);
        last_result = comptime_eval_statement(loop_ctx, for_stmt->body);
        if (last_result->error) {
            comptime_context_free(loop_ctx);
            return last_result;
        }
        
        // Execute post statement if present
        if (for_stmt->post) {
            ComptimeResult* post_result = comptime_eval_statement(loop_ctx, for_stmt->post);
            if (post_result->error) {
                comptime_result_free(last_result);
                comptime_context_free(loop_ctx);
                return post_result;
            }
            comptime_result_free(post_result);
        }
        
        iteration_count++;
    }
    
    if (iteration_count >= max_iterations) {
        comptime_result_free(last_result);
        comptime_context_free(loop_ctx);
        return comptime_result_new(NULL, comptime_error_new("Loop iteration limit exceeded in comptime evaluation", stmt->pos), NULL);
    }
    
    // Copy generated code from loop context
    if (loop_ctx->generated_code && last_result && !last_result->generated_code) {
        last_result->generated_code = xstrdup(loop_ctx->generated_code);
    }
    
    comptime_context_free(loop_ctx);
    
    if (!last_result) {
        last_result = comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
    }
    
    return last_result;
}

// Evaluate a return statement
static ComptimeResult* comptime_eval_return_stmt(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt || stmt->type != AST_RETURN_STMT) {
        return comptime_result_new(NULL, comptime_error_new("Invalid return statement", (Position){0}), NULL);
    }
    
    ReturnStmtNode* return_stmt = (ReturnStmtNode*)stmt;
    
    if (return_stmt->values) {
        // Evaluate return expression
        ComptimeResult* expr_result = comptime_eval_expression(ctx, return_stmt->values);
        if (expr_result->error) {
            return expr_result;
        }

        expr_result->is_return = true;
        return expr_result;
    } else {
        ComptimeResult* res = comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
        if (res) res->is_return = true;
        return res;
    }
}

// Enhanced statement evaluation with control flow
ComptimeResult* comptime_eval_statement_enhanced(ComptimeContext* ctx, ASTNode* stmt) {
    if (!ctx || !stmt) {
        return comptime_result_new(NULL, comptime_error_new("Invalid context or statement", (Position){0}), NULL);
    }
    
    switch (stmt->type) {
        case AST_BLOCK_STMT:
            // Blocks (e.g. an if/for body) recurse into comptime_eval_block,
            // which walks all statements and propagates is_return up.
            return comptime_eval_block(ctx, stmt);

        case AST_IF_STMT:
            return comptime_eval_if_stmt(ctx, stmt);

        case AST_FOR_STMT:
            return comptime_eval_for_stmt(ctx, stmt);

        case AST_RETURN_STMT:
            return comptime_eval_return_stmt(ctx, stmt);

        case AST_FUNC_DECL: {
            // Register function in context
            FuncDeclNode* func_decl = (FuncDeclNode*)stmt;
            
            if (!comptime_context_bind_func(ctx, func_decl->name, stmt)) {
                return comptime_result_new(NULL, comptime_error_new("Failed to bind function", stmt->pos), NULL);
            }
            
            return comptime_result_new(comptime_value_new(COMPTIME_VALUE_NULL), NULL, NULL);
        }
        
        default:
            // Fall back to original implementation
            return comptime_eval_statement(ctx, stmt);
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
