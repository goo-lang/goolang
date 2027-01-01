#include "init_order.h"
#include "types.h"
#include "src/types/const_range.h"
#include "src/types/untyped_const.h"
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>

// Expression type checking implementation

// M3: every nested expression form (call, binary, selector, index, slice,
// type assertion, ...) reaches its operand through type_check_expression, so
// one counter here bounds the recursion of all of them. The parser builds long
// chains iteratively, which is why the checker is where an unbounded depth
// would otherwise first overflow the C stack.
#define GOO_MAX_EXPR_DEPTH 500
static thread_local int g_expr_check_depth = 0;

static Type* type_check_expression_inner(TypeChecker* checker, ASTNode* expr);

Type* type_check_expression(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr) return NULL;
    if (g_expr_check_depth >= GOO_MAX_EXPR_DEPTH) {
        type_error(checker, expr->pos, "expression nesting exceeds %d levels",
                   GOO_MAX_EXPR_DEPTH);
        return type_checker_error_type(checker);
    }
    g_expr_check_depth++;
    Type* result = type_check_expression_inner(checker, expr);
    g_expr_check_depth--;
    return result;
}

// A concrete target must implement the interface of the operand, or the
// assertion can never succeed. False after a message.
static bool check_assert_possible(TypeChecker* checker, const ASTNode* expr,
                                  Type* operand_type, Type* target_type) {
    const char* method = NULL;
    const char* reason = NULL;
    if (type_interface_satisfied(checker, operand_type, target_type, &method, &reason)) {
        return true;
    }
    // The "comptime" reason has its own message in one place, which each caller
    // of type_interface_satisfied uses.
    if (reason && strcmp(reason, "comptime") == 0) {
        report_comptime_method_not_satisfied(checker, expr->pos, method);
        return false;
    }
    const char* iname = operand_type->data.interface.name
                             ? operand_type->data.interface.name : "interface";
    const char* cname = type_receiver_name(target_type);
    type_error(checker, expr->pos,
        "impossible type assertion: %s does not implement %s (%s method %s)",
        cname ? cname : type_to_string(target_type), iname,
        reason ? reason : "missing", method ? method : "?");
    return false;
}

// `x.(T)`. This gives T, the single-value result type, for the comma-ok form
// too: type_check_var_decl makes {T, bool} for a short decl with two names.
static Type* type_check_type_assert(TypeChecker* checker, ASTNode* expr) {
    TypeAssertNode* ta = (TypeAssertNode*)expr;
    Type* operand_type = type_check_expression(checker, ta->expr);
    if (!operand_type) {
        return NULL;
    }
    if (operand_type->kind != TYPE_INTERFACE) {
        type_error(checker, expr->pos,
            "invalid type assertion: operand is not an interface type");
        return NULL;
    }
    // ta->asserted_type is a type node, not a value expression.
    Type* target_type = type_from_ast(checker, ta->asserted_type);
    if (!target_type) {
        type_error(checker, expr->pos,
            "invalid type assertion: cannot resolve target type");
        return NULL;
    }
    // An assertion to an interface is always well-formed on an interface
    // operand: codegen decides at run time which implementers succeed
    // (codegen_interface_target_match). The static method set of the operand
    // says nothing about its dynamic value, so there is no static test.
    if (target_type->kind != TYPE_INTERFACE &&
        !check_assert_possible(checker, expr, operand_type, target_type)) {
        return NULL;
    }
    expr->node_type = target_type;
    return target_type;
}

static Type* type_check_expression_inner(TypeChecker* checker, ASTNode* expr) {
    switch (expr->type) {
        case AST_IDENTIFIER:
            return type_check_identifier(checker, expr);
        case AST_LITERAL:
            return type_check_literal(checker, expr);
        case AST_BINARY_EXPR:
            return type_check_binary_expr(checker, expr);
        case AST_UNARY_EXPR:
            return type_check_unary_expr(checker, expr);
        case AST_CALL_EXPR:
            return type_check_call(checker, expr);
        case AST_INDEX_EXPR:
            return type_check_index_expr(checker, expr);
        case AST_SLICE_INDEX_EXPR:
            return type_check_slice_index_expr(checker, expr);
        case AST_SELECTOR_EXPR:
            return type_check_selector_expr(checker, expr);
        case AST_TRY_EXPR:
            return type_check_try_expr(checker, expr);
        case AST_CATCH_EXPR:
            return type_check_catch_expr(checker, expr);
        case AST_POSTFIX_EXPR:
            return type_check_postfix_expr(checker, expr);
        // The parser gives a map literal the node type AST_PAREN_EXPR.
        case AST_PAREN_EXPR:
            return type_check_map_lit(checker, expr);
        case AST_SLICE_EXPR:
            return type_check_slice_lit(checker, expr);
        case AST_STRUCT_LITERAL:
            return type_check_struct_literal(checker, expr);
        case AST_ARRAY_LITERAL:
            return type_check_array_lit(checker, expr);
        case AST_MATCH_EXPR:
            return type_check_match_expr(checker, expr);
        case AST_FUNC_LIT:
            return type_check_func_lit(checker, expr);
        case AST_SLICE_CONVERSION:
            return type_check_slice_conversion(checker, expr);
        case AST_TYPE_ASSERT:
            return type_check_type_assert(checker, expr);
        default:
            type_error(checker, expr->pos, "Unknown expression type");
            return NULL;
    }
}

// Closures Task 2: record a capture detected by type_check_identifier's
// scope walk. `depth` is the number of function/literal boundaries the walk
// crossed to reach `var`'s declaring scope — exactly the count of
// currently-open literals (innermost first, i.e. the TOP `depth` entries of
// checker->tc_fctx.literal_stack) that must ALSO carry this name through their own
// env, per the transitive-capture rule: an inner literal's env is populated
// correctly, but each INTERMEDIATE literal between the reference and the
// declaration must relay the slot pointer inward through its own env too
// (the classic nested-closure "missing middle env" bug).
//
// Marks var->is_captured and stamps the declaring VarDeclNode (via
// var->decl_node) so codegen's promotion pass (function_codegen.c) can find
// it, then appends `name` (deduped) to the captured_names of each of those
// `depth` literals.
//
// Returns 0 (after emitting a type_error) if var->decl_node is NULL or not
// an AST_VAR_DECL: this happens for a binding form that carries no
// VarDeclNode backref today — an if-let bind, a for-range loop variable, or
// a 2-value `a, b := x, y` short decl (a MultiAssignNode, not a VarDeclNode
// — see type_check_multi_assign). Silently allowing the capture would
// type-check successfully but leave the variable un-promotable at codegen
// time (nothing keys promotion off these forms), a silent miscompile once
// the closure outlives the frame. Rejecting cleanly here is the T2
// equivalent of T1's "Undefined variable" stand-in: a real, documented gap
// instead of a wrong answer.
static int type_checker_record_capture(TypeChecker* checker, Variable* var,
                                        const char* name, int depth, Position pos) {
    // Loop-variable capture: REJECT (checked before the decl_node guard —
    // it is the more specific diagnosis, and a range binding would otherwise
    // fall through to the generic "unsupported form" message below). Modern
    // Go (1.22+) gives each loop iteration its OWN variable, so `for i := 0;
    // i < 3; i = i + 1 { fs = append(fs, func() int { return i }) }` sums to
    // 3 there. Codegen makes a slot for each iteration only when the ADDRESS of
    // the variable outlives one (escape_outlives_iteration, escape_prepass.c).
    // A capture is not in that rule, so it would silently compute the
    // pre-Go-1.22 shared-slot answer (9). Reject-rather-than-silently-deviate,
    // per the #101 precedent. The suggested `i := i`
    // body-local copy works because an ordinary local's captured slot is
    // minted per EXECUTION of its declaration — once per iteration inside a
    // loop body (see codegen_alloc_local_promoted, local_slots.c).
    if (var->is_loop_var) {
        type_error(checker, pos,
                   "cannot capture loop variable '%s' in a closure "
                   "(per-iteration capture semantics not yet supported; "
                   "copy it to a local first: %s := %s)",
                   name, name, name);
        return 0;
    }

    if (!var->decl_node || var->decl_node->type != AST_VAR_DECL) {
        type_error(checker, pos,
                   "cannot capture '%s' in a closure: declared via a form not "
                   "yet supported for capture (multi-value ':=', an if-let "
                   "binding, or a for-range loop variable) — bind it with a "
                   "plain 'name := value' first", name);
        return 0;
    }

    var->is_captured = 1;
    ((VarDeclNode*)var->decl_node)->is_captured = 1;

    if (depth > (int)checker->tc_fctx.literal_stack_len) depth = (int)checker->tc_fctx.literal_stack_len;
    for (int i = (int)checker->tc_fctx.literal_stack_len - depth; i < (int)checker->tc_fctx.literal_stack_len; i++) {
        FuncLitNode* lit = (FuncLitNode*)checker->tc_fctx.literal_stack[i];
        int already = 0;
        for (size_t j = 0; j < lit->captured_count; j++) {
            if (strcmp(lit->captured_names[j], name) == 0) { already = 1; break; }
        }
        if (already) continue;
        char** grown = realloc(lit->captured_names, sizeof(char*) * (lit->captured_count + 1));
        if (!grown) continue;  // defensive: leave this literal's env short rather than crash
        grown[lit->captured_count] = xstrdup(name);
        lit->captured_names = grown;
        lit->captured_count++;
    }
    return 1;
}

// The scope walk of type_check_identifier: the innermost binding of `name`,
// the scope that holds it, and how many function boundaries the walk left
// before it found the binding (the capture test needs that count).
static Variable* lookup_counting_boundaries(TypeChecker* checker, const char* name,
                                            Scope** found_scope, int* boundaries_crossed) {
    *found_scope = NULL;
    *boundaries_crossed = 0;
    for (Scope* s = checker->current_scope; s; s = s->parent) {
        Variable* v = s->variables;
        while (v && strcmp(v->name, name) != 0) v = v->next;
        if (v) {
            *found_scope = s;
            return v;
        }
        if (s->is_function_boundary) (*boundaries_crossed)++;
    }
    return NULL;
}

// See IdentBinding. Every scope other than the root or a package's top-level
// scope has a function-boundary scope in its ancestor-or-self chain, because
// every other scope_push happens inside a function or literal.
static IdentBinding binding_of_scope(const Scope* found) {
    if (found->is_function_boundary) { return IDENT_FUNCTION_SCOPE; }
    for (const Scope* s = found->parent; s; s = s->parent) {
        if (s->is_function_boundary) { return IDENT_BLOCK_SCOPE; }
    }
    return IDENT_PACKAGE_LEVEL;
}

Type* type_check_identifier(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_IDENTIFIER) return NULL;

    if (checker->in_codegen && expr->node_type && (expr->node_type->kind == TYPE_PACKAGE)) {
        return expr->node_type;  // the scope of the file with this name is closed
    }

    IdentifierNode* ident = (IdentifierNode*)expr;

    // Closures Task 2: resolve via our own scope walk (mirrors
    // scope_lookup_variable's semantics exactly for the non-capture case —
    // same first-match-per-scope, then parent, traversal) instead of
    // calling type_checker_lookup_variable: that raw helper is ALSO used by
    // package/global lookups and other checker passes (see its call sites)
    // which must stay side-effect-free. Only THIS identifier arm may record
    // a capture. See "Capture" in docs/superpowers/specs/2026-07-03-
    // closures-design.md and the file-level note above type_check_func_lit.
    Scope* found_scope = NULL;
    int boundaries_crossed = 0;
    Variable* var = lookup_counting_boundaries(checker, ident->name,
                                               &found_scope, &boundaries_crossed);

    // Go resolves a package-level name whatever its position in the source.
    // A miss can be a const, var or function that the unit declares further
    // down, or in a later file: check that declaration now, then look again.
    if (!var) {
        int resolved = type_checker_resolve_pending_decl(checker, ident->name, expr->pos);
        if (resolved < 0) {
            return NULL;
        }
        if (resolved > 0) {
            var = lookup_counting_boundaries(checker, ident->name,
                                             &found_scope, &boundaries_crossed);
        }
    }

    if (!var) {
        type_error(checker, expr->pos, "Undefined variable '%s'", ident->name);
        return NULL;
    }

    if (var->type && var->type->kind == TYPE_FUNCTION && var->type->data.function.extern_decl) {
        type_error(checker, expr->pos, "extern \"C\": '%s' can only be called", ident->name);
        return NULL;
    }

    init_order_use(checker, var);
    ident->binding = binding_of_scope(found_scope);
    ident->arena_depth = found_scope->arena_depth;

    // A capture is a resolution that (a) had to leave at least one
    // function/literal body scope to find the binding, AND (b) landed on a
    // binding that itself belongs to SOME function activation (a local or
    // param — not a global or package-level symbol, which resolve exactly
    // as before).
    if (boundaries_crossed > 0 && ident->binding != IDENT_PACKAGE_LEVEL) {
        if (!type_checker_record_capture(checker, var, ident->name,
                                         boundaries_crossed, expr->pos)) {
            return NULL;  // capture of an unsupported binding form; error already emitted
        }
    }

    // Check if variable has been moved (ownership tracking)
    if (var->is_moved) {
        type_error(checker, expr->pos, 
                  "Use of moved variable '%s' (moved at %s:%d:%d)",
                  ident->name,
                  var->declared_pos.filename ? var->declared_pos.filename : "<unknown>",
                  var->declared_pos.line, var->declared_pos.column);
        return NULL;
    }
    
    // Check if variable is initialized
    if (!var->is_initialized) {
        type_error(checker, expr->pos, "Use of uninitialized variable '%s'", ident->name);
        return NULL;
    }
    
    // Store the resolved type in the AST node for later use
    expr->node_type = var->type;
    
    return var->type;
}

Type* type_check_literal(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_LITERAL) return NULL;
    
    LiteralNode* lit = (LiteralNode*)expr;
    Type* type = NULL;

    // The lexer checks syntax only, so the two value overflows land here, in
    // every context (also inside constant arithmetic, where a wrapped or NaN
    // result would otherwise go through silently). Goo has no arbitrary-
    // precision constants yet, so an integer above UINT64_MAX has no value to
    // carry. The parser stores a float above DBL_MAX as the text "inf".
    GOO_ASSERT(!lit->int_overflow || lit->literal_type == TOKEN_INT); // only INT_LITERAL sets the flag
    if (lit->literal_type == TOKEN_INT && lit->int_overflow) {
        // Keep going with the default type: a NULL here would leave the
        // enclosing const or variable undeclared and add a cascade error.
        type_error(checker, expr->pos, "integer constant overflow");
    }
    if (lit->literal_type == TOKEN_FLOAT && lit->value &&
        !const_range_is_finite(const_range_parse_float(lit->value, NULL))) {
        type_error(checker, expr->pos, "floating-point constant overflow");
    }

    switch (lit->literal_type) {
        case TOKEN_INT:
            // Go: an untyped integer constant's default type is `int` (64-bit
            // here). The shape-based literal adaptation retypes it to a sized
            // context (param/operand) where one applies; this is the fallback.
            // The default type of a character literal is `rune`.
            type = type_checker_get_builtin(checker, lit->is_rune ? TYPE_INT32 : TYPE_INT64);
            break;
        case TOKEN_FLOAT:
            type = type_checker_get_builtin(checker, TYPE_FLOAT64);
            break;
        case TOKEN_STRING:
            type = type_checker_get_builtin(checker, TYPE_STRING);
            break;
        case TOKEN_CHAR:
            type = type_checker_get_builtin(checker, TYPE_CHAR);
            break;
        case TOKEN_TRUE:
        case TOKEN_FALSE:
            type = type_checker_get_builtin(checker, TYPE_BOOL);
            break;
        case TOKEN_NIL:
            // nil has special type that can be assigned to any nullable type
            type = type_new(TYPE_UNKNOWN);  // Special nil type
            if (type) {
                type->name = xstrdup("nil");
            }
            break;
        default:
            type_error(checker, expr->pos, "Unknown literal type");
            return NULL;
    }
    
    expr->node_type = type;
    return type;
}

// Go gives `x++` and `x = y` no value, so a handler that ends in one recovers
// with none, and the width rule does not apply to it.
static bool is_assignment(const ASTNode* n) {
    if (n->type == AST_POSTFIX_EXPR) {
        const TokenType op = ((const PostfixExprNode*)n)->operator;
        return op == TOKEN_INCREMENT || op == TOKEN_DECREMENT;
    }
    if (n->type != AST_BINARY_EXPR) { return false; }
    const TokenType op = ((const BinaryExprNode*)n)->operator;
    return op == TOKEN_ASSIGN || token_compound_base(op) != TOKEN_UNKNOWN;
}

Type* type_check_try_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_TRY_EXPR) return NULL;

    TryExprNode* try_expr = (TryExprNode*)expr;

    Type* expr_type = type_check_expression(checker, try_expr->expr);
    if (!expr_type) return NULL;

    // P2.6 (T2): a user-declared (T, error) result tuple is accepted
    // alongside a genuine !T error union — see type_is_error_result_tuple's
    // doc comment (types.c) for why this is a structural (not flag-based)
    // check. Everything below keys off `is_tuple` to run the identical
    // control flow the !T path already established.
    int is_tuple = type_is_error_result_tuple(expr_type);

    // Expression must be an error union OR a (T, error) tuple
    if (!is_tuple && !type_is_error_union(expr_type)) {
        type_error(checker, expr->pos,
                  "try can only be used with error union types, got %s",
                  type_to_string(expr_type));
        return NULL;
    }

    // `try` propagates the error out of the ENCLOSING function on the error
    // path, so that function must itself return an error union (!T) —
    // regardless of whether the OPERAND is a !T or a (T,error) tuple. A
    // (T,error)-returning enclosing function is a distinct, out-of-scope
    // shape (design doc's Out of scope list): v1 `try` only propagates OUT
    // of !T-returning functions. Rejecting this here keeps the codegen
    // propagation path (LLVMBuildRet operand) total — before this check a
    // `try` in a non-!T function silently emitted `unreachable` (garbage
    // IR, no diagnostic).
    Type* enclosing = checker->current_return_type;
    if (!enclosing || !type_is_error_union(enclosing)) {
        type_error(checker, expr->pos,
                  "try requires the enclosing function to return an error union (!T)");
        return NULL;
    }

    if (is_tuple) {
        // The tuple's error field is always the boxed `error` interface
        // (type_is_error_result_tuple guarantees field 1 satisfies
        // type_is_error) — there is no distinct declared error ARM type to
        // compare against the enclosing union's, unlike the !T branch below.
        // try extracts the value type from field 0.
        Type* value_type = expr_type->data.struct_type.fields[0].type;
        expr->node_type = value_type;
        return value_type;
    }

    // Error-union-ness of the enclosing function is NECESSARY. The VALUE types
    // need NOT match: `try` propagates the operand's ERROR (not its value) out
    // of the enclosing function, and codegen re-wraps that error into the
    // enclosing function's error-union type. This enables the headline
    // cross-value-type propagation pattern — e.g. `name := try getName()` where
    // getName() is `!string`, used inside a `process() !int` function: the
    // unwrapped string is consumed locally while any error propagates up as the
    // function's own `!int`. Only the ERROR types must be compatible; in Phase 1
    // the error slot is always a string (default error type, represented as a
    // NULL error_type), so any two `!T`s are compatible. Reject only an explicit
    // error-type mismatch, which has no faithful re-wrap today.
    Type* operand_err = expr_type->data.error_union.error_type;
    Type* enclosing_err = enclosing->data.error_union.error_type;
    if (operand_err && enclosing_err && !type_equals(operand_err, enclosing_err)) {
        type_error(checker, expr->pos,
                  "try operand error type %s does not match the enclosing "
                  "function's error type %s",
                  type_to_string(operand_err), type_to_string(enclosing_err));
        return NULL;
    }

    // try extracts the value type from the error union
    Type* value_type = expr_type->data.error_union.value_type;
    expr->node_type = value_type;
    return value_type;
}

Type* type_check_catch_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_CATCH_EXPR) return NULL;

    CatchExprNode* catch_expr = (CatchExprNode*)expr;

    Type* expr_type = type_check_expression(checker, catch_expr->expr);
    if (!expr_type) return NULL;

    // P2.6 (T2): a user-declared (T, error) result tuple is accepted
    // alongside a genuine !T error union — see type_is_error_result_tuple's
    // doc comment (types.c). Unlike try, catch has no enclosing-function
    // requirement: it handles the tuple locally, so the tuple path is a
    // pure sibling of the !T path from here on.
    int is_tuple = type_is_error_result_tuple(expr_type);

    // Expression must be an error union OR a (T, error) tuple
    if (!is_tuple && !type_is_error_union(expr_type)) {
        type_error(checker, expr->pos,
                  "catch can only be used with error union types, got %s",
                  type_to_string(expr_type));
        return NULL;
    }

    // Type-check the catch body as a STATEMENT (the grammar always produces a
    // block: `expression CATCH identifier block`). Calling type_check_expression
    // on an AST_BLOCK_STMT hits the default "Unknown expression type" error.
    if (catch_expr->catch_body) {
        scope_push(checker);

        // Add error variable to scope so the catch body can reference it.
        //
        // P2-7: bind the same `error` interface type the n,err destructure
        // path binds (type_checker.c:1969's type_checker_error_type call),
        // not the union's raw error arm (which defaults to plain
        // TYPE_STRING and has no method set — e.Error() failed with
        // "Selector on non-struct, non-package type"). This is unconditional
        // regardless of the union's declared error arm, mirroring the
        // destructure path exactly; codegen degrades a non-string arm
        // identically (function_codegen.c:1705-1734 / error_union_codegen.c).
        if (catch_expr->error_var) {
            Type* error_type = type_checker_error_type(checker);

            Variable* error_var = variable_new(catch_expr->error_var, error_type, expr->pos);
            if (error_var) {
                error_var->is_initialized = 1;
                scope_add_variable(checker->current_scope, error_var);
            }
        }

        type_check_statement(checker, catch_expr->catch_body);
        scope_pop(checker);
    }

    // The type of a catch expression is the value type of the error union,
    // or field 0 for a (T,error) tuple.
    Type* value_type = is_tuple
        ? expr_type->data.struct_type.fields[0].type
        : expr_type->data.error_union.value_type;

    // P2-1: a value-producing handler (one whose final statement is an
    // expression) recovers with that expression's value on the error path, so
    // its type must be assignable to the value type T. A void trailing
    // expression (e.g. `fmt.Println(e)`) is a side-effect-only handler that
    // recovers with the zero value of T — that is allowed and not checked here.
    ASTNode* trailing = ast_block_trailing_expr(catch_expr->catch_body);
    if (trailing && trailing->node_type && trailing->node_type->kind != TYPE_VOID) {
        const int width = is_assignment(trailing)
            ? 0 : int_type_mismatch(checker, trailing, trailing->node_type, value_type);
        if (width < 0) { return NULL; }
        if (width > 0 || !type_compatible(trailing->node_type, value_type)) {
            type_error(checker, trailing->pos,
                       "catch handler value of type %s is not assignable to %s",
                       type_to_string(trailing->node_type),
                       type_to_string(value_type));
            return NULL;
        }
    }

    expr->node_type = value_type;
    return value_type;
}

// Channel operation type checking
bool type_check_can_send(TypeChecker* checker, const Type* channel, const char* use, Position pos) {
    if (channel->data.channel.direction != CHANNEL_RECEIVE_ONLY) {
        return true;
    }
    type_error(checker, pos, "Cannot %s a receive-only channel (%s)", use, type_to_string(channel));
    return false;
}

bool type_check_can_receive(TypeChecker* checker, const Type* channel, const char* use, Position pos) {
    if (channel->data.channel.direction != CHANNEL_SEND_ONLY) {
        return true;
    }
    type_error(checker, pos, "Cannot %s a send-only channel (%s)", use, type_to_string(channel));
    return false;
}

Type* type_check_channel_send_op(TypeChecker* checker, Type* channel_type, Type* value_type, ASTNode* value_expr, Position pos) {
    if (!checker || !channel_type || !value_type) return NULL;

    if (value_type->kind == TYPE_VOID) {
        type_error(checker, value_expr ? value_expr->pos : pos, "used as value");
        return NULL;
    }

    // Left operand must be a channel
    if (channel_type->kind != TYPE_CHANNEL) {
        type_error(checker, pos, "Cannot send to non-channel type %s", type_to_string(channel_type));
        return NULL;
    }
    if (!type_check_can_send(checker, channel_type, "send to", pos)) {
        return NULL;
    }

    Type* element_type = channel_type->data.channel.element_type;

    // Task 1 (chan-send representability, arc 3; const-identifier extension,
    // arc 4 item (j)): a compile-time integer constant — literal shape OR an
    // expression over cached const identifiers — sent into an integer-element
    // channel of a DIFFERENT kind (`ch <- 300`, `const k = 300; ch <- k` into
    // chan int8) used to fall straight through to the blanket type_compatible
    // check below, which treats any two integer kinds as compatible — so
    // codegen materialized the constant at its own width and the runtime
    // silently truncated on receive (300 -> 44). Gate through the shared
    // representability helper (untyped_const_gate_send, untyped_const.c —
    // see its doc comment for the case classes and the negated/bare_literal
    // reconstruction). Same-kind sends and non-constant values need no gate —
    // they flow through type_compatible below unchanged.
    int gate = untyped_const_gate_send(checker, value_expr, value_type, element_type);
    if (gate < 0) return NULL;

    const int assignable = value_assignable(checker, value_expr, value_type, element_type);
    if (assignable == 0) {
        type_error(checker, pos, "Cannot send %s to channel of %s",
                  type_to_string(value_type), type_to_string(element_type));
    }
    if (assignable <= 0) { return NULL; }

    // Channel send operation returns void
    return type_checker_get_builtin(checker, TYPE_VOID);
}

Type* type_check_channel_receive_op(TypeChecker* checker, Type* channel_type, Position pos) {
    if (!checker || !channel_type) return NULL;

    // Operand must be a channel
    if (channel_type->kind != TYPE_CHANNEL) {
        type_error(checker, pos, "Cannot receive from non-channel type %s", type_to_string(channel_type));
        return NULL;
    }
    if (!type_check_can_receive(checker, channel_type, "receive from", pos)) {
        return NULL;
    }

    // Channel receive operation returns the element type
    return channel_type->data.channel.element_type;
}

// Typecheck a match expression (statement-style, yields void).
// For each arm: open a per-arm scope, bind positional payload names to
// variant field types (PATTERN_DESTRUCTURE over TYPE_ENUM), typecheck
// the guard and body, close the scope.  Enforces exhaustiveness when
// the scrutinee is a TYPE_ENUM and no wildcard arm is present.
Type* type_check_match_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr) return NULL;

    MatchExprNode* m = (MatchExprNode*)expr;
    Type* scrut = type_check_expression(checker, m->expr);
    if (!scrut) return NULL;

    int is_enum = (scrut->kind == TYPE_ENUM);
    size_t vcount = is_enum ? scrut->data.enum_type.variant_count : 0;
    // covered[i] tracks whether variant i has an arm; xcalloc zeroes it.
    int* covered = vcount ? xcalloc(vcount, sizeof(int)) : NULL;
    int has_default = 0;

    for (ASTNode* c = m->cases; c; c = c->next) {
        MatchCaseNode* mc = (MatchCaseNode*)c;
        PatternNode* p = (PatternNode*)mc->pattern;

        // Per-arm scope so payload bindings don't leak to siblings or caller.
        scope_push(checker);

        if (p->pattern_type == PATTERN_WILDCARD) {
            if (has_default) {
                type_error(checker, c->pos,
                    "duplicate default arm in match");
                scope_pop(checker);
                free(covered);
                return NULL;
            }
            has_default = 1;
        } else if (is_enum && p->pattern_type == PATTERN_DESTRUCTURE) {
            const char* vn = p->data.destructure.type_name;
            EnumVariant* variant = NULL;
            int vidx = -1;
            for (size_t i = 0; i < vcount; i++) {
                if (strcmp(scrut->data.enum_type.variants[i].name, vn) == 0) {
                    variant = &scrut->data.enum_type.variants[i];
                    vidx = (int)i;
                    break;
                }
            }
            if (!variant) {
                type_error(checker, c->pos,
                    "'%s' is not a variant of enum '%s'",
                    vn, scrut->data.enum_type.name);
                scope_pop(checker);
                free(covered);
                return NULL;
            }
            if (covered[vidx]) {
                type_error(checker, c->pos,
                    "Duplicate match arm for variant '%s'", vn);
                scope_pop(checker);
                free(covered);
                return NULL;
            }
            covered[vidx] = 1;

            // Bind each positional identifier in data.destructure.fields to
            // the corresponding variant payload field type.
            Type* payload = variant->payload;
            size_t field_count = payload ? payload->data.struct_type.field_count : 0;
            size_t fi = 0;
            for (ASTNode* b = p->data.destructure.fields; b; b = b->next, fi++) {
                if (fi >= field_count) {
                    type_error(checker, c->pos,
                        "Too many bindings for variant '%s' (has %zu field(s))",
                        vn, field_count);
                    scope_pop(checker);
                    free(covered);
                    return NULL;
                }
                // Only bind AST_IDENTIFIER nodes; ignore wildcards named `_`.
                if (b->type != AST_IDENTIFIER) continue;
                IdentifierNode* bind = (IdentifierNode*)b;
                if (strcmp(bind->name, "_") == 0) continue;
                Variable* var = variable_new(bind->name,
                    payload->data.struct_type.fields[fi].type, c->pos);
                if (var) {
                    var->is_initialized = 1;
                    scope_add_variable(checker->current_scope, var);
                }
            }
        }
        // Non-enum destructure / literal / identifier patterns: no enum-specific
        // bookkeeping; existing value-match semantics apply.

        // Typecheck the optional guard in the arm's scope.
        if (mc->guard) {
            type_check_expression(checker,
                ((GuardConditionNode*)mc->guard)->condition);
        }

        // Typecheck body statements in the arm's scope.
        for (ASTNode* s = mc->body; s; s = s->next)
            type_check_statement(checker, s);

        scope_pop(checker);
    }

    // Exhaustiveness: every variant must be covered when there is no default.
    if (is_enum && !has_default) {
        for (size_t i = 0; i < vcount; i++) {
            if (!covered[i]) {
                type_error(checker, expr->pos,
                    "Non-exhaustive match: variant '%s' not handled "
                    "(add a case or `default:`)",
                    scrut->data.enum_type.variants[i].name);
                free(covered);
                return NULL;
            }
        }
    }

    free(covered);
    expr->node_type = type_checker_get_builtin(checker, TYPE_VOID);
    return expr->node_type;
}
