#include "init_order.h"
#include "types.h"
#include "extern_check.h"
#include "embedding.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/untyped_const.h"
#include "shim_signatures.h"  // P4.1: declarative stdlib-shim call signatures
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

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

// `S(g(f()))`, where `f` has the results `results`: write it as `r1, r2 := f()`
// and `S(g(r1, r2))`. Every later pass then sees arguments that it knows.
static bool bind_results_as_arguments(TypeChecker* checker, CallExprNode* call, const Type* results) {
    ASTNode* value = call->args;
    ASTNode** slot = checker->tc_fctx.stmt_slot;
    if (!slot || !*slot || !stmt_evaluates_first(*slot, value)) {
        type_error(checker, value->pos,
                   "a call with several results cannot be the argument here: assign the results to variables first");
        return false;
    }
    const size_t count = results->data.struct_type.field_count;
    VarDeclNode* decl = ast_var_decl_new(value->pos);
    decl->is_short_decl = 1;
    decl->name_count = count;
    decl->names = xcalloc(count, sizeof(char*));
    decl->values = value;
    ASTNode** arg = &call->args;
    for (size_t i = 0; i < count; i++) {
        char name[32];
        checker->result_name_count++;
        snprintf(name, sizeof name, "result.%u", checker->result_name_count);
        char* copy = xstrdup(name);
        decl->names[i] = copy;
        *arg = (ASTNode*)ast_identifier_new(name, value->pos);
        arg = &(*arg)->next;
    }
    decl->base.next = *slot;
    *slot = &decl->base;
    checker->tc_fctx.stmt_slot = &decl->base.next;
    return type_check_var_decl(checker, &decl->base) != 0;
}

// The argument of `g(f())` decides how many arguments the call has, so it is
// checked before the call. The check of the call then checks it again, which
// changes nothing: codegen also checks a call again.
static Type* type_check_call(TypeChecker* checker, ASTNode* expr) {
    CallExprNode* call = (CallExprNode*)expr;
    const bool first_check = expr->node_type == NULL;
    ASTNode* only = (call->args && !call->args->next && !call->has_spread) ? call->args : NULL;
    if (first_check && only && only->type == AST_CALL_EXPR) {
        const int errors_before = checker->error_count;
        const Type* results = type_check_expression(checker, only);
        if (checker->error_count != errors_before) { return NULL; }
        if (type_is_result_list(results) && !bind_results_as_arguments(checker, call, results)) { return NULL; }
    }
    Type* type = type_check_call_expr(checker, expr);
    for (const ASTNode* a = first_check ? call->args : NULL; type && a; a = a->next) {
        if (a->type == AST_CALL_EXPR && type_is_result_list(a->node_type)) {
            type_error(checker, a->pos, "a call with several results must be the only argument");
            return NULL;
        }
    }
    return type;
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
// Defined below beside the other writer helpers; declared here because the
// fmt.Fprint writer check inside this function needs it.
static int type_has_write_method(TypeChecker* checker, Type* t);

// A package can be part source and part shim (math, strings). Its source calls a shim
// function with the bare name, as Go's source does: `Float64bits(x)` in package math is
// `math.Float64bits(x)`. The import path is the qualifier, because an alias of the
// program (`import m "math"`) can be the name of a local variable in the package.
static void qualify_own_shim_call(TypeChecker* checker, CallExprNode* call) {
    const Package* pkg = checker->current_package;
    if (!pkg || !call->function || call->function->type != AST_IDENTIFIER) { return; }
    IdentifierNode* ident = (IdentifierNode*)call->function;
    if (!shim_signature_is_known_call(pkg->import_path, ident->name) ||
        type_checker_lookup_variable(checker, ident->name) ||
        type_checker_resolve_pending_decl(checker, ident->name, ident->base.pos) != 0) {
        return;
    }
    SelectorExprNode* selector = (SelectorExprNode*)xmalloc(sizeof(SelectorExprNode));
    *selector = (SelectorExprNode){
        .base = {.type = AST_SELECTOR_EXPR, .pos = ident->base.pos}, .expr = (ASTNode*)ident, .selector = ident->name};
    ident->name = xstrdup(pkg->import_path);
    call->function = (ASTNode*)selector;
}

// Comptime value params: comptime_value_args/comptime_value_arg_count
// are zeroed at every parser.y CallExprNode construction site (see
// ast.h's field doc comment for the ownership contract), and
// type_check_call_expr owns them thereafter. It is NOT called exactly
// once per call node: codegen re-invokes it on the same CallExprNode
// (call_codegen.c's method-call return-type recomputation and defer
// re-emission paths), and recapturing there would clobber the values
// captured on the first pass with a re-evaluation against whatever
// scope codegen currently has mirrored.
// `node_type` is the first-visit discriminator: reliably NULL at
// parse time (every construction site zeroes base.node_type) and set
// at the end of type_check_call_expr's successful main path — so node_type
// != NULL means the values were already captured by an earlier full check
// and the capture/record sites (gated on the returned flag) must leave
// them untouched.
static bool reset_comptime_capture(CallExprNode* call) {
    bool first_visit = (call->base.node_type == NULL);
    if (first_visit) {
        // Fields are zeroed from birth, so this free is unconditionally
        // safe: a true first visit frees NULL (no-op); a re-attempt after
        // a FAILED first check (node_type still NULL) frees that attempt's
        // partial capture instead of orphaning it.
        free(call->comptime_value_args);
        call->comptime_value_args = NULL;
        call->comptime_value_arg_count = 0;
    }
    return first_visit;
}

// For the escape and release analyses, which read one file and see no scope.
// Never cleared: codegen checks some calls again, with other scopes.
static void mark_declared_callee(TypeChecker* checker, CallExprNode* call) {
    if (call->function && (call->function->type == AST_IDENTIFIER) &&
        name_is_user_shadowed(checker, ((const IdentifierNode*)call->function)->name)) {
        call->callee_is_declared = true;
    }
}

// A type in call-argument position (map_type/slice_type/chan_type — the
// grammar alternative added for `make(...)`) only means something when the
// callee is the `make` builtin. Any other callee with one (e.g.
// `foo(map[string]int)`, `foo(chan int)`) is rejected here with a clean,
// specific diagnostic. Without this guard the argument would fall through to
// the generic type_check_expression() call of check_call_argument, whose
// switch has no case for AST_MAP_TYPE/AST_SLICE_TYPE/AST_CHAN_TYPE and would
// instead emit the far less useful "Unknown expression type".
// Returns true when it gave the message.
static bool reject_type_argument(TypeChecker* checker, const CallExprNode* call,
                                 const ASTNode* expr) {
    if (!call->args || (call->args->type != AST_MAP_TYPE && call->args->type != AST_SLICE_TYPE &&
                        call->args->type != AST_CHAN_TYPE)) {
        return false;
    }
    if (call->function && call->function->type == AST_IDENTIFIER &&
        strcmp(((const IdentifierNode*)call->function)->name, "make") == 0) {
        return false;
    }
    type_error(checker, expr->pos, "type used as value");
    return true;
}

// The type of the callee expression.
//
// P3.6 (method values): if the callee is a selector expression, tell
// type_check_selector_expr that ITS result feeds this call directly —
// it must keep splicing the receiver into params[0] (the existing wire
// format the recv_offset arity/arg-type logic of the call check depends
// on, unchanged). Every OTHER selector — a value position like
// `f := c.get`, a function argument, a struct field initializer — never
// sets this flag and gets the receiver-STRIPPED type instead (see
// type_check_selector_expr's method-lookup arm). Cleared right after so
// it doesn't leak into unrelated selector checks of the argument loop
// (each argument is independently call-position-neutral: an argument that
// is itself a method selector in non-call position, e.g. `f(c.get)`, must
// also be stripped).
static Type* check_callee(TypeChecker* checker, CallExprNode* call) {
    bool selector_callee = call->function && call->function->type == AST_SELECTOR_EXPR;
    if (selector_callee) {
        checker->selector_call_position = 1;
    }
    Type* func_type = type_check_expression(checker, call->function);
    if (selector_callee) {
        checker->selector_call_position = 0;
    }
    return func_type;
}

// error.Error() -> string (Phase 6 Task 3). `e.Error` resolves (via the
// selector special case) to TYPE_STRING, so the TYPE_FUNCTION check of the
// callee would reject the call. Recognize it here using the receiver type
// already computed during check_callee (no re-evaluation — avoids double
// type-checking/double-diagnostics).
static bool check_error_method_call(TypeChecker* checker, const CallExprNode* call, ASTNode* expr,
                                    Type* func_type, Type** result) {
    if (call->function->type != AST_SELECTOR_EXPR || func_type->kind != TYPE_STRING) {
        return false;
    }
    const SelectorExprNode* esel = (const SelectorExprNode*)call->function;
    const Type* erecv_t = esel->expr->node_type;
    if (!type_is_error(erecv_t) || strcmp(esel->selector, "Error") != 0) {
        return false;
    }
    if (call->args) {
        type_error(checker, expr->pos, "error.Error() takes no arguments");
        *result = NULL;
        return true;
    }
    expr->node_type = func_type; // string
    *result = func_type;
    return true;
}

// The writer of an fmt.Fprint call, and the format of fmt.Fprintf. Returns false
// when the call ends here.
//
// The writer test is STRUCTURAL, not "does it satisfy io.Writer". Go does
// not make `fmt.Fprintln(os.Stdout, ...)` require an `import "io"`, so
// neither can this. When a program DOES import io, an io.Writer value
// arrives here as an interface and passes on its declared Write.
static bool check_writer_arguments(TypeChecker* checker, const CallExprNode* call,
                                   const ASTNode* expr, const char* function) {
    ASTNode* w = call->args;
    if (!w) {
        type_error(checker, expr->pos,
                   "fmt.%s: missing writer argument", function);
        return false;
    }
    Type* wt = type_check_expression(checker, w);
    if (!wt) {
        return false;
    }
    if (!type_has_write_method(checker, wt)) {
        type_error(checker, w->pos,
                   "fmt.%s: %s is not a writer "
                   "(needs a Write([]byte) (int, error) method)",
                   function, type_to_string(wt));
        return false;
    }
    if (strcmp(function, "Fprintf") == 0) {
        ASTNode* f = w->next;
        Type* ft = f ? type_check_expression(checker, f) : NULL;
        if (!f || !ft || ft->kind != TYPE_STRING) {
            type_error(checker, f ? f->pos : expr->pos,
                       "fmt.Fprintf: the format must be a string");
            return false;
        }
    }
    return true;
}

// The fmt.Fprint family takes a WRITER, checked HERE rather than with the
// signature of the callee.
//
// The signature checks are gated on `!skip_variadic_builtin`, and the Fprint
// rows now declare ZERO fixed params (ShimParamKind is a closed enum of scalar
// kinds and cannot spell an interface), which puts them in exactly that
// skip class. Leaving the check there made a shim-table edit silently
// disable a checker diagnostic and hand the job to codegen — caught only by
// the golden-reject fixture, which is the rule that no backend noise
// reaches users.
//
// Returns true when the writer check ended the call: the result is then void.
static bool check_print_writer(TypeChecker* checker, CallExprNode* call,
                               const ASTNode* expr, Type** result) {
    if (call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    SelectorExprNode* wsel = (SelectorExprNode*)call->function;
    if (!wsel->expr || wsel->expr->type != AST_IDENTIFIER || !wsel->selector ||
        (strcmp(wsel->selector, "Fprint") != 0 &&
         strcmp(wsel->selector, "Fprintln") != 0 &&
         strcmp(wsel->selector, "Fprintf") != 0)) {
        return false;
    }
    const Package* wpkg = type_checker_selector_package(checker, wsel);
    if (!wpkg || strcmp(wpkg->import_path, "fmt") != 0) {
        return false;
    }
    if (check_writer_arguments(checker, call, expr, wsel->selector)) {
        return false;
    }
    *result = type_checker_get_builtin(checker, TYPE_VOID);
    return true;
}

// Where the parameter list of a call comes from, when it is checked.
typedef struct {
    const char* name; // the callee as the arity messages spell it
    // Comptime value params Task 2: the resolved callee Variable, captured
    // for an identifier, struct-method, or source-package-function call, so
    // the per-argument check can walk its func_decl_node (FuncDeclNode) to
    // find each parameter's is_comptime_param flag. Stays NULL for
    // interface-method calls (no concrete Variable to resolve to) — comptime
    // params on an interface method are simply not checked.
    Variable* callee;
    size_t recv_offset; // 1 when params[0] is the spliced receiver
    bool check;         // validate arity and argument types
} CalleeSignature;

// `main()` is the process ENTRY POINT here, not an ordinary function.
// Codegen gives it the C entry signature — an i32 return plus
// (argc, argv) appended by codegen_append_entry_main_params — so a
// Goo-level call emits a 0-argument call to a 2-parameter function and
// dies in the LLVM verifier with "Incorrect number of arguments passed
// to called function". That is exactly the raw backend noise the
// golden-reject harness forbids reaching users.
//
// Rejected rather than supported, and the divergence is deliberate: Go
// permits calling main. Passing dummy argc/argv instead would be WORSE
// than the current failure, because the entry prologue re-runs
// goo_os_args_init on every call (function_codegen.c), so a recursive
// call would silently wipe os.Args — a quiet wrong answer in place of a
// loud one. Supporting it properly means emitting the body under a
// non-entry symbol and making the C main a thin wrapper; that is the
// right fix, and it changes emission for every program, so it is not
// worth the blast radius for a construct this rare.
static bool is_entry_point(const Variable* callee, const char* name) {
    return !callee->is_builtin && strcmp(name, "main") == 0 &&
           callee->type && callee->type->kind == TYPE_FUNCTION &&
           callee->type->data.function.param_count == 0 &&
           callee->type->data.function.return_type &&
           callee->type->data.function.return_type->kind == TYPE_VOID;
}

// A callee that is a bare name. Returns true when the call ends here: a generic
// function, or a call of main.
static bool resolve_identifier_callee(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                      CalleeSignature* sig, Type** result) {
    const IdentifierNode* callee_ident = (const IdentifierNode*)call->function;
    Variable* callee = type_checker_lookup_variable(checker, callee_ident->name);
    // Function generics Task 6: a call through a generic Variable is
    // handled ENTIRELY by type_check_generic_call — arity, per-argument
    // type-checking, inference, and the result type all happen there,
    // bypassing the fixed-arity signature/param_types path (which knows
    // nothing about TYPE_PARAM and would either false-reject every call or,
    // worse, silently pass one through with the wrong result type). Must
    // come before the `!callee->is_builtin` test: a generic function is
    // never is_builtin, but is also not meant to fall into the ordinary
    // signature path.
    if (callee && callee->is_generic) {
        *result = type_check_generic_call(checker, expr, call, callee, callee_ident->name);
        return true;
    }
    if (callee && is_entry_point(callee, callee_ident->name)) {
        type_error(checker, expr->pos,
            "main is the program entry point and cannot be called");
        *result = type_checker_get_builtin(checker, TYPE_VOID);
        return true;
    }
    if (callee && !callee->is_builtin) {
        sig->check = true;
        sig->name = callee_ident->name;
        sig->callee = callee;
    }
    return false;
}

// A method of the struct type `st`: the receiver is spliced into params[0].
//
// Confirm the selector names a METHOD, not a struct field that happens to hold
// a function value, by re-resolving the mangled method name exactly as the
// selector checker does and demanding it yields THIS func_type. This
// precision avoids over-rejecting a function-valued field call (which has no
// receiver to offset).
static void resolve_method_callee(TypeChecker* checker, const SelectorExprNode* sel,
                                  const Type* st, const Type* func_type, CalleeSignature* sig) {
    const char* tn = type_receiver_name(st);
    if (!tn) {
        return;
    }
    char* mangled = type_method_mangled_name(tn, sel->selector);
    // P4.3: st may be a package-owned receiver type whose
    // method Variable only lives in that package's exports
    // scope (see type_checker_lookup_method's doc comment).
    Variable* m = mangled
        ? type_checker_lookup_method(checker, st, sel->selector, mangled)
        : NULL;
    free(mangled);
    if (m && m->type == func_type && !m->is_builtin) {
        sig->check = true;
        sig->recv_offset = 1;
        sig->name = sel->selector;
        sig->callee = m;
    }
}

// Interface method call (P4-4): the method type carries no
// receiver, so check args directly (recv_offset = 0).
static void resolve_interface_callee(const SelectorExprNode* sel, const Type* st,
                                     const Type* func_type, CalleeSignature* sig) {
    for (const InterfaceMethod* im = st->data.interface.methods; im; im = im->next) {
        if (im->name && strcmp(im->name, sel->selector) == 0 && im->type == func_type) {
            sig->check = true;
            sig->name = sel->selector;
            return;
        }
    }
}

// Source-compiled package function call (stdlib Phase 1):
// `pkg.Fn(args)`. Unlike the hardcoded stdlib shims — whose
// markers carry no Package* (or an empty exports scope) and
// whose func_type is a param-less stub that must NOT be
// arity-checked (else `fmt.Println("x")` would false-reject) —
// a source-package export carries a real signature. Without
// this function a `pkg.Fn` selector matches neither the struct-
// method nor interface-method case, so its args slip past
// type checking and a width mismatch (int32 arg into an int64
// param) reaches the LLVM verifier as invalid IR. Enable
// checking only when the selector resolves in the package's
// exports scope to THIS func_type (identity) — true for source
// exports, false for shim lookups (which are not in exports).
// recv_offset=0: package functions carry no spliced receiver.
static void resolve_package_callee(TypeChecker* checker, SelectorExprNode* sel,
                                   const Type* func_type, CalleeSignature* sig) {
    Package* package = type_checker_selector_package(checker, sel);
    if (!package) {
        return;
    }
    Variable* exp = scope_lookup_variable(package->exports, sel->selector);
    if (exp && exp->type == func_type) {
        sig->check = true;
        sig->name = sel->selector;
        sig->callee = exp;
    }
    // P4.1: no source export matched (true for every shim symbol —
    // the seeded shim Package carries an empty exports scope, per
    // the comment of this function) — fall back to the declarative shim
    // table. shim_signature_lookup already built func_type's real
    // param list (see stdlib_package_lookup), so this only needs
    // to confirm (package, name) names a known shim CALLABLE
    // before setting sig->check; no re-lookup of the
    // Type itself, and no Variable to record as sig->callee
    // (shim functions never have comptime params to walk).
    if (!sig->check &&
        shim_signature_is_known_call(package->import_path, sel->selector)) {
        sig->check = true;
        sig->name = sel->selector;
    }
}

// A callee that is a selector: a method, an interface method or a package
// function.
static void resolve_selector_callee(TypeChecker* checker, CallExprNode* call,
                                    const Type* func_type, CalleeSignature* sig) {
    SelectorExprNode* sel = (SelectorExprNode*)call->function;
    Type* st = sel->expr ? sel->expr->node_type : NULL;
    if (!st) {
        return;
    }
    if (st->kind == TYPE_POINTER &&
        st->data.pointer.pointee_type &&
        st->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        st = st->data.pointer.pointee_type;
    }
    if (st->kind == TYPE_STRUCT) {
        resolve_method_callee(checker, sel, st, func_type, sig);
    } else if (st->kind == TYPE_INTERFACE) {
        resolve_interface_callee(sel, st, func_type, sig);
    } else if (st->kind == TYPE_PACKAGE && sel->expr->type == AST_IDENTIFIER) {
        resolve_package_callee(checker, sel, func_type, sig);
    }
}

// Decide whether to validate arity/arg types against the callee's
// declared parameter list. We do so for ordinary *user* functions called
// by their bare name, AND for user *method* calls (selectors that resolve
// to a method). Two wrinkles:
//   - Builtins (println/print/len/cap/append/error/make_chan/new) carry
//     param_types=NULL/param_count=0 and are variadic or special-cased,
//     so checking them against their stub signature would false-reject
//     (e.g. len("x")). They are flagged is_builtin — skip them.
//   - A method's func_type carries the spliced receiver as params[0]
//     while the call's arg list omits it. So for methods we offset every
//     comparison by recv_offset=1: arg i is matched against params[i+1]
//     and the expected user-visible arity is (param_count - 1).
//   - Variadic user functions have no fixed arity to check.
// Package functions (fmt.Println) are also selectors but resolve through
// TYPE_PACKAGE, not a struct receiver, so the method case skips
// them; their variadic flag would skip them regardless.
// Task 2: a user-defined variadic function (param_types non-NULL — its
// last entry is the TYPE_SLICE the checker built in
// declare_function_signature) DOES get its signature checked, just
// with variadic-aware arity/element-type rules. Only the NULL-param
// builtins (println/print/panic, which are separately excluded via
// is_builtin) rely on skipping this entirely — gating on
// param_types instead of a blanket is_variadic exclusion preserves that
// special case while covering the new feature.
//
// Returns true when the call ends here, with its type in `*result`.
static bool resolve_callee_signature(TypeChecker* checker, ASTNode* expr, const Type* func_type,
                                     CalleeSignature* sig, Type** result) {
    CallExprNode* call = (CallExprNode*)expr;
    bool skip_variadic_builtin = func_type->data.function.is_variadic &&
                                 !func_type->data.function.param_types;
    if (skip_variadic_builtin || !call->function) {
        return false;
    }
    if (call->function->type == AST_IDENTIFIER) {
        return resolve_identifier_callee(checker, call, expr, sig, result);
    }
    if (call->function->type == AST_SELECTOR_EXPR) {
        resolve_selector_callee(checker, call, func_type, sig);
    }
    return false;
}

// Task 3 (spread `f(s...)`): validated BEFORE the per-argument loop,
// which would otherwise misread the spread's slice-typed final
// argument against the variadic slot's UNWRAPPED element type (producing
// a confusing "cannot use []int as int" instead of the precise
// diagnostics here). Go spread rules: the callee must be variadic, and
// the call must supply exactly the fixed arguments then one slice — no
// extra/missing args. The final argument's element-type match (no
// coercion) is checked by check_spread_argument, at the variadic slot
// position, once we know that position is reached exactly once.
//
// Both checks are gated on `func_type->data.function.param_types`
// (non-NULL), NOT on the signature's `check`. That flag exists to guard
// the OLD per-arg diagnostics, whose name-based resolution (re-looking-up
// the callee by mangled name/exports scope) can be unreliable for
// non-identifier callees. These two spread checks don't need that: they
// read param_count/param_types/is_variadic directly off func_type, the
// callee EXPRESSION's own static type (already validated TYPE_FUNCTION),
// which is reliable regardless of how the callee resolved — the
// `is_variadic` check is exactly this pattern. Gating these on `check`
// left a call through a function-valued struct field (e.g. `o.Sum(s...)`,
// no name-based resolution match, `check` stays false) completely
// unchecked: a width/arity mismatch reached call_codegen's spread branch,
// which passes the raw {ptr,len,cap} through with no per-element coercion —
// a latent heap-OOB read in the callee, and for a missing fixed arg, a
// silent codegen failure with zero diagnostic output.
static bool check_spread_shape(TypeChecker* checker, const CallExprNode* call, const ASTNode* expr,
                               const Type* func_type, size_t recv_offset) {
    if (!call->has_spread) {
        return true;
    }
    if (!func_type->data.function.is_variadic) {
        type_error(checker, expr->pos,
                   "spread argument requires a variadic function");
        return false;
    }
    if (!func_type->data.function.param_types) {
        return true;
    }
    size_t arg_total = 0;
    for (const ASTNode* a = call->args; a; a = a->next) {
        arg_total++;
    }
    size_t declared_total = func_type->data.function.param_count - recv_offset;
    if (arg_total != declared_total) {
        type_error(checker, expr->pos,
            "spread call must supply exactly the fixed arguments then one slice (want %zu args, got %zu)",
            declared_total, arg_total);
        return false;
    }
    return true;
}

// What the check of each argument reads: the call, the source of its signature,
// and the parameter list of the callee's type.
typedef struct {
    CallExprNode* call;
    CalleeSignature* sig;
    Type** param_types;
    size_t param_count;
    bool variadic;
    bool first_visit; // the first full check of this call node
} ArgumentContext;

// Comptime value params Task 2: a `comptime name T` parameter demands
// a compile-time-constant argument — evaluate it through the
// comptime engine and require an int result. Independent of (and
// checked before) the type-compatibility logic: this is a
// constness requirement, not a type mismatch, so it gets its own
// diagnostic rather than falling through to "cannot use T as U".
// Only reachable when the callee's real FuncDeclNode is known
// (identifier/struct-method/source-package calls); an interface
// method call has no concrete Variable to resolve is_comptime_param
// from and is not checked here.
//
// Gated on first_visit — on a codegen-phase RE-invocation of the call
// check over the same node, the values were already validated and captured
// by the first pass; re-appending would duplicate them, and re-EVALUATING
// can even false-fail (defer's re-emission path rewrites argument nodes to
// synthetic identifiers the comptime engine can't evaluate).
static bool capture_comptime_argument(TypeChecker* checker, ArgumentContext* ctx,
                                      ASTNode* arg, size_t index) {
    Variable* callee = ctx->sig->callee;
    if (!ctx->first_visit || !callee || !callee->func_decl_node ||
        callee->func_decl_node->type != AST_FUNC_DECL) {
        return true;
    }
    VarDeclNode* param_vd = func_decl_param_at((FuncDeclNode*)callee->func_decl_node,
                                               index + ctx->sig->recv_offset);
    if (!param_vd || !param_vd->is_comptime_param) {
        return true;
    }
    // Extracted (sub-project 2) into type_check_capture_comptime_arg,
    // shared with type_check_generic_call's per-arg loop — see its
    // doc comment for the two-tier fold and the ownership/
    // error-path contract: on failure the helper has already emitted the
    // diagnostic and reset call->comptime_value_args to (NULL,0).
    return type_check_capture_comptime_arg(checker, ctx->call, arg, param_vd);
}

// Whether the argument is the slice of `f(s...)`, at the variadic slot.
static bool argument_is_spread_operand(const ArgumentContext* ctx, size_t index) {
    return ctx->call->has_spread && ctx->param_types && ctx->variadic && ctx->param_count > 0 &&
           (index + ctx->sig->recv_offset) >= ctx->param_count - 1;
}

// The element type of the variadic slot of a parameter list, or NULL.
static Type* variadic_element_type(const ArgumentContext* ctx) {
    const Type* slice_t = ctx->param_types[ctx->param_count - 1];
    return (slice_t && slice_t->kind == TYPE_SLICE) ? slice_t->data.slice.element_type : NULL;
}

// The parameter type that an argument is checked against, or NULL for no check.
// For methods, recv_offset=1 skips the spliced receiver in params[0].
//
// Task 2 (variadic): once the argument index reaches the variadic
// param's position (param_count - 1 — the LAST entry, guaranteed by
// declare_function_signature's "must be final" check), every
// remaining trailing argument checks/adapts against that param's
// ELEMENT type instead of indexing further into param_types (which
// has no per-arg entries beyond the slice itself). This is what lets
// `small(300)` into `func small(bs ...int8)` hit the same
// untyped_const_is_int_rooted/untyped_const_adapt_int path that
// "constant 300 overflows int8" already comes from for non-variadic
// narrow params.
//
// A spread call reaches the variadic branch even when the signature is not
// checked: see check_spread_shape for why that is safe to trust off the
// callee's type alone. A fixed position still requires `check` before it
// indexes param_types.
static Type* argument_parameter_type(const ArgumentContext* ctx, size_t index) {
    const CalleeSignature* sig = ctx->sig;
    size_t slot = index + sig->recv_offset;
    if ((sig->check || ctx->call->has_spread) && ctx->param_types && ctx->variadic &&
        ctx->param_count > 0) {
        if (slot < ctx->param_count - 1) {
            return sig->check ? ctx->param_types[slot] : NULL;
        }
        return variadic_element_type(ctx);
    }
    if (sig->check && slot < ctx->param_count && ctx->param_types) {
        return ctx->param_types[slot];
    }
    return NULL;
}

// Task 3: the variadic slot's sole argument IS the spread
// operand ([]E), not a single element — compare the WHOLE
// slice type's element against the variadic slot's element
// with strict identity (type_equals, no coercion: Go
// requires E to match exactly, unlike the per-element path's
// type_compatible which would let []int32 slip into
// ...int64). The arg-count check of check_spread_shape guarantees
// this position is reached exactly once, by the final arg.
static bool check_spread_argument(TypeChecker* checker, const ASTNode* arg, const Type* arg_type,
                                  const Type* elem_want) {
    if (arg_type->kind != TYPE_SLICE || !elem_want ||
        !type_equals(arg_type->data.slice.element_type, elem_want)) {
        type_error(checker, arg->pos,
                   "cannot spread %s into variadic parameter ...%s",
                   type_to_string(arg_type),
                   elem_want ? type_to_string(elem_want) : "?");
        return false;
    }
    return true;
}

// Narrow integer-literal adaptation: an untyped integer literal
// adapts to an integer parameter's type (Go's untyped-constant rule,
// restricted to literals). Retype the literal node so codegen emits
// it at the parameter's width and signedness (see the node_type-
// honoring path in codegen_generate_literal); the width guard of
// check_numeric_argument then sees matching types. This is what lets
// `RotateLeft64(1, 4)` pass `1` to a uint64 parameter.
// Returns the type of the argument after it, or NULL after a message.
static Type* adapt_constant_argument(TypeChecker* checker, ASTNode* arg, Type* arg_type,
                                     Type* param_type) {
    // for_float_context=0: integer param, shifts and /,% stay valid
    if (type_is_integer(param_type) && untyped_const_is_int_rooted(checker, arg, 0)) {
        if (!untyped_const_adapt_int(checker, arg, param_type, 0, 1)) {
            return NULL;
        }
        return param_type;
    }
    return untyped_const_to_float(checker, arg, arg_type, param_type);
}

// Two numbers. Go has no implicit conversion between them, so each pair of different
// types is refused, and a constant that has no type takes the type of the parameter
// (adapt_constant_argument did that for a literal). Only a call with a known signature
// comes here. For the others, call_codegen converts the value to the width of the
// parameter, so that the LLVM verifier accepts the call.
// Returns the type of the argument after it, or NULL after a message.
static Type* check_numeric_argument(TypeChecker* checker, ASTNode* arg, Type* arg_type,
                                    Type* param_type, size_t index) {
    if (type_is_integer(arg_type) && type_is_integer(param_type)) {
        const int mismatch = int_type_mismatch(checker, arg, arg_type, param_type);
        if (mismatch > 0) {
            type_error(checker, arg->pos, "argument %zu: cannot use %s as %s", index + 1,
                       type_to_string(arg_type), type_to_string(param_type));
        }
        if (mismatch != 0) { return NULL; }
        return (arg_type->kind == param_type->kind) ? arg_type : param_type;
    }
    const bool same_kind = (type_is_float(arg_type) == type_is_float(param_type));
    const bool same_width = (type_size(arg_type) == type_size(param_type));
    if (!same_kind || !same_width) {
        type_error(checker, arg->pos,
                   "argument %zu: cannot use %s as %s",
                   index + 1,
                   type_to_string(arg_type), type_to_string(param_type));
        return NULL;
    }
    return arg_type;
}

// Interface parameter (P4-3/P4-5): a concrete implementer, or an
// interface with the same methods or more, may be passed where an
// interface is expected. Check satisfaction here so
// `f(Sq{})` into `func f(s Shape)` is accepted; codegen boxes it.
//
// F3 fix: this call-arg site duplicates check_interface_assign's
// logic inline (to keep the "argument %zu:" message prefix)
// rather than calling it, so it needs its own copy of the same
// bare-nil short-circuit: `take(nil)` must not be routed into
// type_interface_satisfied as if nil were a concrete type.
static bool check_interface_argument(TypeChecker* checker, const ASTNode* arg, Type* arg_type,
                                     Type* param_type, size_t index) {
    if (arg_type->kind == TYPE_UNKNOWN) {
        // accepted: nil is Go's sixth nilable kind for interfaces —
        // codegen_interface_box already boxes a TYPE_UNKNOWN concrete
        // to the zero {NULL,NULL} interface value.
        return true;
    }
    const char* method = NULL;
    const char* reason = NULL;
    if (type_interface_satisfied(checker, param_type, arg_type, &method, &reason)) {
        return true;
    }
    if (reason && strcmp(reason, "comptime") == 0) {
        report_comptime_method_not_satisfied(checker, arg->pos, method);
        return false;
    }
    const char* iname = param_type->data.interface.name
                            ? param_type->data.interface.name : "interface";
    const char* cname = type_receiver_name(arg_type);
    type_error(checker, arg->pos,
               "argument %zu: %s does not implement %s (%s method %s)",
               index + 1, cname ? cname : type_to_string(arg_type),
               iname, reason ? reason : "missing", method ? method : "?");
    return false;
}

// A parameter that is not an interface.
static bool check_plain_argument(TypeChecker* checker, const ASTNode* arg, const Type* arg_type,
                                 const Type* param_type, size_t index) {
    if (type_compatible(arg_type, param_type)) {
        return true;
    }
    // Fix round 6 (M-r5a): a comptime-length array ARGUMENT
    // (`sum4(a)` with a: [n]int into a [4]int param) — the
    // template-time length here is the placeholder, so the
    // length comparison is meaningless until instance time.
    // Same deferral as assignment (type_check_assignment_op,
    // fix round 5): element types must still match now; the
    // call codegen's argument loop enforces the real
    // per-instance lengths (instance-named rejection on a
    // genuine mismatch). Ordinary array arguments reject here
    // exactly as before.
    bool comptime_len_deferred =
        arg_type->kind == TYPE_ARRAY &&
        param_type->kind == TYPE_ARRAY &&
        (arg_type->data.array.comptime_length ||
         param_type->data.array.comptime_length) &&
        type_equals(arg_type->data.array.element_type,
                    param_type->data.array.element_type);
    if (comptime_len_deferred) {
        return true;
    }
    type_error(checker, arg->pos,
               "argument %zu: cannot use %s as %s",
               index + 1,
               type_to_string(arg_type), type_to_string(param_type));
    return false;
}

// Argument type compatibility: position-named so the diagnostic
// points at the offending argument rather than the LLVM verifier.
static bool check_argument_type(TypeChecker* checker, ASTNode* arg, Type* arg_type,
                                Type* param_type, size_t index) {
    arg_type = adapt_constant_argument(checker, arg, arg_type, param_type);
    if (!arg_type) {
        return false;
    }
    if (type_is_numeric(arg_type) && type_is_numeric(param_type)) {
        arg_type = check_numeric_argument(checker, arg, arg_type, param_type, index);
        if (!arg_type) {
            return false;
        }
    }
    if (param_type->kind == TYPE_INTERFACE) {
        return check_interface_argument(checker, arg, arg_type, param_type, index);
    }
    return check_plain_argument(checker, arg, arg_type, param_type, index);
}

// One argument of the call, at position `index`. Returns false after a message.
static bool check_call_argument(TypeChecker* checker, ArgumentContext* ctx, ASTNode* arg,
                                size_t index) {
    Type* arg_type = type_check_expression(checker, arg);
    if (!arg_type) {
        return false;
    }

    if (arg_type->kind == TYPE_VOID) {
        type_error(checker, arg->pos, "used as value");
        return false;
    }

    // P2.8 FIX F1 (cascade-suppression completeness): an argument bound
    // to a previously failed declaration (see
    // register_declared_names_after_failure) must not spawn a SECOND
    // diagnostic here. Mirrors the return-statement guard's placement
    // (type_checker.c) and the binary-op choke point's (this file,
    // type_check_binary_expr) — skip every check for this
    // argument (comptime-function-value, comptime-param capture, and
    // the type-compatibility comparisons that stringify arg_type).
    if (type_is_poison(arg_type)) {
        return true;
    }

    // Fix 2 (comptime-param functions are not first-class values):
    // `takesFunc(fill)` would capture fill's VALUE into takesFunc's
    // func-typed parameter — a Variable with no func_decl_node on the
    // other side, the same bypass the var-decl/assignment/return guards
    // close, for the argument-passing channel. `arg` here is a VALUE
    // argument, never the callee itself (call->function is checked
    // separately, by check_callee), so this cannot false-reject a direct
    // call's callee.
    if (!reject_comptime_function_value(checker, arg, arg_type, arg->pos,
                                        "passed as an argument")) {
        return false;
    }
    if (!capture_comptime_argument(checker, ctx, arg, index)) {
        return false;
    }
    if (argument_is_spread_operand(ctx, index)) {
        return check_spread_argument(checker, arg, arg_type, variadic_element_type(ctx));
    }
    Type* param_type = argument_parameter_type(ctx, index);
    return !param_type || check_argument_type(checker, arg, arg_type, param_type, index);
}

// Each argument in order. `*arg_count` gets the number of arguments.
static bool check_call_arguments(TypeChecker* checker, ArgumentContext* ctx,
                                 size_t* arg_count) {
    for (ASTNode* arg = ctx->call->args; arg; arg = arg->next) {
        if (!check_call_argument(checker, ctx, arg, *arg_count)) {
            return false;
        }
        (*arg_count)++;
    }
    return true;
}

// Argument count against the declared parameter list (minus the spliced
// receiver for methods: param_count >= 1 whenever recv_offset == 1, so the
// subtraction never underflows).
static bool check_argument_count(TypeChecker* checker, const ASTNode* expr, const Type* func_type,
                                 const CalleeSignature* sig, size_t arg_count) {
    if (!sig->check) {
        return true;
    }
    size_t declared = func_type->data.function.param_count - sig->recv_offset;
    if (func_type->data.function.is_variadic) {
        // The variadic param itself (declared's last slot) has no fixed
        // arity — zero or more trailing args pack into it (`sum()` is
        // valid: an empty slice). Only the FIXED prefix before it is
        // required. declared >= 1 normally holds (a variadic signature
        // carries at least the slice param), but the shim table's
        // zero-fixed-param variadic rows (fmt.Println family) encode
        // param_types=NULL/param_count=0 and rely on the
        // skip_variadic_builtin path never reaching here — an implicit
        // coupling (P4.1 review). Guard the subtraction so a future
        // table row that breaks that coupling degrades to min_args=0
        // instead of a size_t underflow that requires SIZE_MAX args.
        size_t min_args = declared > 0 ? declared - 1 : 0;
        if (arg_count < min_args) {
            type_error(checker, expr->pos,
                       "call to %s: not enough arguments (have %zu, want at least %zu)",
                       sig->name, arg_count, min_args);
            return false;
        }
    } else if (arg_count != declared) {
        type_error(checker, expr->pos,
                   "call to %s: wrong number of arguments (have %zu, want %zu)",
                   sig->name, arg_count, declared);
        return false;
    }
    return true;
}

// The arguments of the call against the parameter list of the callee's type.
static bool check_parameter_list(TypeChecker* checker, ASTNode* expr, const Type* func_type,
                                 CalleeSignature* sig, bool first_visit) {
    CallExprNode* call = (CallExprNode*)expr;
    if (!check_spread_shape(checker, call, expr, func_type, sig->recv_offset)) {
        return false;
    }
    ArgumentContext args = {
        .call = call,
        .sig = sig,
        .param_types = func_type->data.function.param_types,
        .param_count = func_type->data.function.param_count,
        .variadic = func_type->data.function.is_variadic,
        .first_visit = first_visit,
    };
    size_t arg_count = 0;
    return check_call_arguments(checker, &args, &arg_count) &&
           check_argument_count(checker, expr, func_type, sig, arg_count);
}

// Comptime value params Task 3: record this call site as a
// monomorphization seed once every argument (including each comptime
// one) has validated — mirrors type_check_record_instantiation's
// generic-axis recording (type_check_generic_call) but keyed on int64_t
// comptime VALUES instead of concrete Types. Two callee shapes reach here
// with comptime values: a plain identifier callee (a local comptime-param
// function) and — since the P6 M1 wall lift — a package-function SELECTOR
// (`pkg.Fill(4, ...)`), whose sig->callee is the surviving export copy.
// A struct-method selector never does (declare_function_signature rejects
// comptime params on methods), and an interface-method call has a NULL
// sig->callee — so gating on sig->callee alone (rather than the
// callee's AST shape) is exact. The caller gates on the first visit so a
// codegen-phase re-invocation doesn't append duplicate seeds after the
// monomorphizer already ran (see reset_comptime_capture).
static bool record_comptime_call(TypeChecker* checker, const CallExprNode* call, ASTNode* expr,
                                 CalleeSignature* sig) {
    if (call->comptime_value_arg_count == 0 || !call->function || !sig->callee) {
        return true;
    }
    // P6 M1 (comptime-wall lift, front (b)): reject a SAME-package INTERNAL
    // comptime call. Its bare-name callee is the package's own Variable, which
    // has no owner_pkg, so the instance would get the symbol and the names of
    // a function of main. A cross-package `pkg.Fill(...)` call binds the EXPORT
    // COPY (owner_pkg set), and a call of main has current_package == NULL.
    if (checker->current_package && !sig->callee->owner_pkg) {
        type_error(checker, expr->pos,
            "comptime call to '%s' from within a package is not yet supported",
            sig->name ? sig->name : "?");
        return false;
    }
    int64_t* rec_values = malloc(call->comptime_value_arg_count * sizeof(int64_t));
    if (!rec_values) {
        // A silent skip here would surface much later as an
        // undefined-symbol failure at the (never-stamped) instance's call
        // site — fail loudly at the point of the actual problem instead,
        // mirroring the capture-site realloc error.
        type_error(checker, expr->pos,
            "out of memory recording comptime instantiation of '%s'",
            sig->name ? sig->name : "?");
        return false;
    }
    memcpy(rec_values, call->comptime_value_args,
           call->comptime_value_arg_count * sizeof(int64_t));
    type_check_record_comptime_instantiation(checker, sig->callee,
        rec_values, call->comptime_value_arg_count, expr);
    return true;
}

Type* type_check_call_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    if (check_nil_pointer_conversion(checker, call, expr)) {
        return expr->node_type;
    }

    bool comptime_first_check = reset_comptime_capture(call);
    qualify_own_shim_call(checker, call);
    mark_declared_callee(checker, call);

    // A C function has its own rules, also when its name is that of a builtin.
    const Variable* extern_function = type_check_extern_callee(checker, call->function);
    if (extern_function) {
        return type_check_extern_call(checker, expr, extern_function);
    }

    Type* result = NULL;
    if (check_explicit_instance(checker, call, expr, &result)) {
        return result;
    }
    if (reject_type_argument(checker, call, expr)) {
        return NULL;
    }

    if (check_builtin_call(checker, call, expr, &result)) {
        return result;
    }

    Type* func_type = check_callee(checker, call);
    if (!func_type) {
        return NULL;
    }
    if (check_error_method_call(checker, call, expr, func_type, &result)) {
        return result;
    }
    if (func_type->kind != TYPE_FUNCTION) {
        // P2.8 cascade suppression: a poisoned callee (bound by a failed
        // declaration, e.g. the rejected `f := i.m` interface method value)
        // already carries its diagnostic — propagate silently instead of
        // stringifying "<poisoned>" into a second one.
        if (type_is_poison(func_type)) {
            return func_type;
        }
        type_error(checker, expr->pos,
                  "Cannot call non-function type %s", type_to_string(func_type));
        return NULL;
    }
    if (check_print_writer(checker, call, expr, &result)) {
        return result;
    }

    CalleeSignature sig = {0};
    if (resolve_callee_signature(checker, expr, func_type, &sig, &result)) {
        return result;
    }
    if (!check_parameter_list(checker, expr, func_type, &sig, comptime_first_check)) {
        return NULL;
    }
    if (comptime_first_check && !record_comptime_call(checker, call, expr, &sig)) {
        return NULL;
    }

    expr->node_type = func_type->data.function.return_type;
    return func_type->data.function.return_type;
}

// The array type when `type` is a pointer to an array, else NULL.
static const Type* pointed_array(const Type* type) {
    if (type->kind != TYPE_POINTER) { return NULL; }
    const Type* pointee = type->data.pointer.pointee_type;
    return (pointee && (pointee->kind == TYPE_ARRAY)) ? pointee : NULL;
}

// `op operand`, a node that the checker adds, with its type already known.
static ASTNode* typed_unary(TokenType op, ASTNode* operand, Type* type) {
    ASTNode* node = (ASTNode*)ast_unary_expr_new(op, operand, operand->pos);
    node->node_type = type;
    return node;
}

Type* type_check_index_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_INDEX_EXPR) return NULL;
    
    IndexExprNode* index = (IndexExprNode*)expr;
    
    Type* expr_type = type_check_expression(checker, index->expr);
    Type* index_type = type_check_expression(checker, index->index);
    
    if (!expr_type || !index_type) return NULL;

    if (expr_type->kind == TYPE_VOID) {
        type_error(checker, index->expr->pos, "used as value");
        return NULL;
    }
    if (index_type->kind == TYPE_VOID) {
        type_error(checker, index->index->pos, "used as value");
        return NULL;
    }
    
    // Check index type — integer for array/slice/string; a map's key can be
    // any of its admitted key kinds (string, integer, bool, char, pointer —
    // see the AST_MAP_TYPE comparability gate), so map indexing skips this
    // integer requirement and is checked against its own key type in the
    // switch below instead.
    if (expr_type->kind != TYPE_MAP && !type_is_integer(index_type)) {
        type_error(checker, index->index->pos,
                  "Array index must be integer, got %s", type_to_string(index_type));
        return NULL;
    }
    
    // `p[i]` for a pointer to an array is `(*p)[i]` in Go. The rewrite leaves each
    // later pass with a form that it knows.
    if (pointed_array(expr_type)) {
        expr_type = expr_type->data.pointer.pointee_type;
        index->expr = typed_unary(TOKEN_MULTIPLY, index->expr, expr_type);
    }

    Type* element_type = NULL;
    
    switch (expr_type->kind) {
        case TYPE_ARRAY: {
            element_type = expr_type->data.array.element_type;
            // Go rejects a CONSTANT out-of-bounds array index at COMPILE time
            // (`arr[5]` on a [3]int is "index 5 out of bounds [0:3]"; a negative
            // constant folds to a huge unsigned value and so also fails). Fold a
            // constant index and check it against the static length; a
            // non-constant index falls through to the runtime bounds check
            // (goo_bounds_check) instead.
            uint64_t ci;
            if (goo_fold_const_int_ctx(checker, index->index, &ci)) {
                if ((int64_t)ci < 0) {
                    type_error(checker, index->index->pos,
                               "array index %lld must not be negative", (long long)ci);
                    return NULL;
                }
                // Fix round 4: a comptime-length array's `length` here is
                // the TEMPLATE placeholder — validating a const index
                // against it falsely rejected `buf[3]` on `[n]int` with
                // "out of bounds [0:1]", a bound the user never wrote.
                // Defer the upper-bound check to instance time (the codegen
                // index paths re-check against the instance's re-derived
                // REAL length and hard-fail a genuine violation); ordinary
                // arrays (comptime_length == 0) keep this check unchanged.
                // The negative-index rejection above stays unconditional —
                // invalid at every instance.
                if (!expr_type->data.array.comptime_length &&
                    ci >= (uint64_t)expr_type->data.array.length) {
                    type_error(checker, index->index->pos,
                               "array index %llu out of bounds [0:%zu]",
                               (unsigned long long)ci, expr_type->data.array.length);
                    return NULL;
                }
            }
            break;
        }
        case TYPE_SLICE:
            element_type = expr_type->data.slice.element_type;
            break;
        case TYPE_MAP: {
            // For maps, check if index type is compatible with key type. An
            // interface-typed key (Task 2, interface-typed map keys) accepts
            // any concrete implementer (boxed at codegen via
            // codegen_box_map_key_if_needed) — plain type_compatible rejects
            // a concrete implementer outright (it isn't the interface type
            // itself), so route interface-typed keys through
            // check_interface_assign instead, mirroring the map-literal
            // value check above (and this function's own key check). This
            // is the single type-check choke point for `m[k]` reads AND
            // `m[k] = v` assignments (the assignment's LHS is type-checked
            // as this same index expression) and comma-ok reads.
            Type* want_key = expr_type->data.map.key_type;
            if (want_key->kind == TYPE_INTERFACE) {
                if (!check_interface_assign(checker, index_type, want_key, index->index->pos)) {
                    return NULL;
                }
            } else {
                // Arc 9 (i): gate constant keys against the declared key
                // width — `m[300]` (read, write, or comma-ok; this arm is
                // the single choke point for all three) on a map[int8]int
                // must reject like Go instead of passing the raw folded
                // i64 to the runtime, where it can never equal any key
                // that is genuinely in the int8 domain. Literal-rooted
                // shapes adapt (stamping the key to the declared width —
                // codegen widens it back by signedness, exactly); const
                // identifiers are judged by the shared representability
                // core. Non-constant keys keep the plain compatibility
                // check — a typed narrow variable is in-domain by
                // construction.
                if (type_is_integer(want_key)) {
                    if (untyped_const_is_int_rooted(checker, index->index, 0)) {
                        if (!untyped_const_adapt_int(checker, index->index,
                                                       want_key, 0, 1))
                            return NULL;
                        index_type = want_key;
                    } else if (untyped_const_check_int_fits(checker, index->index,
                                                         want_key) < 0) {
                        return NULL;
                    }
                }
                const int assignable = value_assignable(checker, index->index, index_type, want_key);
                if (assignable == 0) {
                    type_error(checker, index->index->pos,
                              "Map key type mismatch: expected %s, got %s",
                              type_to_string(want_key),
                              type_to_string(index_type));
                }
                if (assignable <= 0) { return NULL; }
            }
            element_type = expr_type->data.map.value_type;
            break;
        }
        case TYPE_STRING:
            // Go: s[i] yields the i-th byte (type byte == uint8). The result
            // is a value, not an addressable lvalue — strings are immutable, so
            // `s[i] = x` is rejected separately in the assignment checker. The
            // matching codegen lives in codegen_generate_index_expr (TYPE_STRING).
            element_type = type_checker_get_builtin(checker, TYPE_UINT8);
            break;
        default:
            type_error(checker, index->expr->pos, 
                      "Cannot index type %s", type_to_string(expr_type));
            return NULL;
    }
    
    expr->node_type = element_type;
    return element_type;
}

// True when `expr`, already checked, names storage that stays valid after the
// expression, so Go permits `&expr`. A map value can move, and the result of a
// call is a temporary.
static bool names_storage(const ASTNode* expr) {
    while (expr) {
        const ASTNode* base = NULL;
        if (expr->type == AST_IDENTIFIER) {
            return true;
        } else if (expr->type == AST_UNARY_EXPR) {
            return ((const UnaryExprNode*)expr)->operator == TOKEN_MULTIPLY;
        } else if (expr->type == AST_SELECTOR_EXPR) {
            base = ((const SelectorExprNode*)expr)->expr;
            if (base->node_type && (base->node_type->kind == TYPE_POINTER)) { return true; }
        } else if (expr->type == AST_INDEX_EXPR) {
            base = ((const IndexExprNode*)expr)->expr;
            if (!base->node_type || (base->node_type->kind == TYPE_MAP)) { return false; }
            if (base->node_type->kind == TYPE_SLICE) { return true; }
        } else {
            return false;
        }
        expr = base;
    }
    return false;
}

// True in the body of a function with a comptime parameter. The checker reads such a
// body one time, before any call gives the parameter its value.
static bool in_comptime_body(const TypeChecker* checker) {
    for (const Scope* scope = checker->current_scope; scope; scope = scope->parent) {
        for (const Variable* var = scope->variables; var; var = var->next) {
            const ASTNode* decl = var->decl_node;
            if (decl && (decl->type == AST_VAR_DECL) && ((const VarDeclNode*)decl)->is_comptime_param) {
                return true;
            }
        }
    }
    return false;
}

// Go refuses a constant bound of an array slice that is negative, above the length
// or out of order. False after an error. The bounds check of the generated code judges
// what is not known here: the length of a comptime array, and in a comptime body each
// name, because a constant there can depend on the parameter (`const k = n - 1`).
static bool check_const_array_bounds(TypeChecker* checker, const SliceIndexExprNode* slice,
                                     const Type* array) {
    ASTNode* const bounds[] = {slice->low, slice->high};
    const uint64_t length = array->data.array.length;
    GooConstInt values[] = {{0, GOO_CONST_NONNEG}, {length, GOO_CONST_NONNEG}};
    bool known[] = {true, false};
    TypeChecker* const names = in_comptime_body(checker) ? NULL : checker;
    for (size_t i = 0; i < 2U; i++) {
        if (!bounds[i]) { continue; }
        known[i] = goo_fold_const_int_signed(names, bounds[i], &values[i]) != 0;
        if (!known[i]) { continue; }
        if (values[i].sign == GOO_CONST_SIGN_UNKNOWN) {
            type_error(checker, bounds[i]->pos, "slice bound is a constant that needs more than 64 bits");
            return false;
        }
        if (values[i].sign == GOO_CONST_NEG) {
            type_error(checker, bounds[i]->pos, "slice bound %lld must not be negative",
                       (long long)values[i].bits);
            return false;
        }
        if (!array->data.array.comptime_length && (values[i].bits > length)) {
            type_error(checker, bounds[i]->pos, "slice bound %llu out of range for an array of length %zu",
                       (unsigned long long)values[i].bits, array->data.array.length);
            return false;
        }
    }
    if (known[0] && known[1] && (values[0].bits > values[1].bits)) {
        type_error(checker, slice->high->pos, "invalid slice bounds: %llu is less than %llu",
                   (unsigned long long)values[1].bits, (unsigned long long)values[0].bits);
        return false;
    }
    return true;
}

// F5: `base[low:high]` slice/substring. A substring is a string and a reslice is
// the same slice type. A slice of an array shares the memory of the array, and Go
// defines `a[low:high]` as a slice of `&a`. The rewrite says so in the tree, so each
// pass that decides how long `a` lives sees its address taken.
Type* type_check_slice_index_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SLICE_INDEX_EXPR) return NULL;

    SliceIndexExprNode* slice = (SliceIndexExprNode*)expr;

    Type* base_type = type_check_expression(checker, slice->expr);
    if (!base_type) return NULL;
    if (base_type->kind == TYPE_VOID) {
        type_error(checker, slice->expr->pos, "used as value");
        return NULL;
    }

    // Bounds are optional (open-ended slices `s[low:]`, `s[:high]`, `s[:]`);
    // codegen defaults an omitted low to 0 and an omitted high to len.
    if (slice->low) {
        Type* low_type = type_check_expression(checker, slice->low);
        if (!low_type) return NULL;
        if (low_type->kind == TYPE_VOID) {
            type_error(checker, slice->low->pos, "used as value");
            return NULL;
        }
        if (!type_is_integer(low_type)) {
            type_error(checker, slice->low->pos,
                       "Slice low bound must be integer, got %s", type_to_string(low_type));
            return NULL;
        }
    }
    if (slice->high) {
        Type* high_type = type_check_expression(checker, slice->high);
        if (!high_type) return NULL;
        if (high_type->kind == TYPE_VOID) {
            type_error(checker, slice->high->pos, "used as value");
            return NULL;
        }
        if (!type_is_integer(high_type)) {
            type_error(checker, slice->high->pos,
                       "Slice high bound must be integer, got %s", type_to_string(high_type));
            return NULL;
        }
    }

    if ((base_type->kind == TYPE_STRING) || (base_type->kind == TYPE_SLICE)) {
        expr->node_type = base_type;
        return base_type;
    }
    if (base_type->kind == TYPE_ARRAY) {
        if (!names_storage(slice->expr)) {
            type_error(checker, slice->expr->pos,
                       "cannot slice an array that is not in a variable (type %s)",
                       type_to_string(base_type));
            return NULL;
        }
        base_type = type_pointer(base_type);
        slice->expr = typed_unary(TOKEN_BIT_AND, slice->expr, base_type);
    }
    const Type* array = pointed_array(base_type);
    if (!array) {
        type_error(checker, slice->expr->pos,
                   "Cannot slice type %s (only a string, a slice, an array or a pointer to an array)",
                   type_to_string(base_type));
        return NULL;
    }
    if (!check_const_array_bounds(checker, slice, array)) { return NULL; }
    Type* element = array->data.array.element_type;
    expr->node_type = type_slice(element);
    return expr->node_type;
}

// stdlib_package_lookup returns a Type for a (package, name) pair drawn from
// the stdlib shim surface. Returns NULL if the pair isn't known. Package
// VALUE members (not calls) are handled inline here, exactly as before —
// they carry no type_function wrapper and are outside shim_signatures.c's
// table (see that file's doc comment). Every CALLABLE member is now built
// from the declarative table (P4.1) via shim_signature_lookup, which
// supplies REAL parameter lists instead of the old param-less
// `type_function(NULL, 0, ret)` stubs — see shim_signatures.h for the full
// design and shim_signature_is_known_call for the call-checker hook this
// enables.
// Does `t` have a `Write` method usable as a writer?
//
// An INTERFACE answers by declaring Write; a concrete type answers by having
// one registered. Structural on purpose: it is what lets fmt.Fprintln accept
// os.Stdout with no `import "io"`, matching Go, while io.Writer itself stays
// the ordinary interface any program can name.
//
// The signature is NOT re-verified here beyond the name. A concrete type whose
// Write has the wrong shape fails at the call the lowering emits, with that
// call's own diagnostic — and the two writers that exist in this cut
// (*os.File, and anything satisfying io.Writer) are both checked where they
// are declared.
static int type_has_write_method(TypeChecker* checker, Type* t) {
    if (!t) return 0;
    if (t->kind == TYPE_INTERFACE) {
        for (InterfaceMethod* im = t->data.interface.methods; im; im = im->next)
            if (im->name && strcmp(im->name, "Write") == 0) return 1;
        return 0;
    }
    const Type* base = (t->kind == TYPE_POINTER) ? t->data.pointer.pointee_type : t;
    const char* tn = type_receiver_name(base);
    if (!tn) return 0;
    char* mangled = type_method_mangled_name(tn, "Write");
    if (!mangled) return 0;
    Variable* mv = type_checker_lookup_method(checker, base, "Write", mangled);
    free(mangled);
    return mv && mv->type && mv->type->kind == TYPE_FUNCTION;
}

// `*os.File`, with the File of goostd/os/file.go. A second File type would not be the
// same type for codegen, which knows a struct by the address of its Type. NULL is for a
// package os without its source.
static Type* os_file_pointer_type(TypeChecker* checker) {
    Package* os_pkg = type_checker_find_package(checker, "os");
    if (!os_pkg || !os_pkg->exports) return NULL;
    Variable* fv = scope_lookup_variable(os_pkg->exports, "File");
    if (!fv || !fv->type) return NULL;
    return type_pointer(fv->type);
}

static Type* stdlib_package_lookup(TypeChecker* checker,
                                   const char* package,
                                   const char* name) {
    if (!checker || !package || !name) return NULL;

    // os.Args -> []string. A package VALUE member, not a call — mirrors
    // math.Pi below (no type_function wrapper). Real argv is captured
    // once at process entry (codegen's is_entry_main prologue calling
    // goo_os_args_init); argv[0] is always present for a real process,
    // so len(os.Args) >= 1 always holds even with no extra args.
    if (strcmp(package, "os") == 0 && strcmp(name, "Args") == 0) {
        Type* string_t = type_checker_get_builtin(checker, TYPE_STRING);
        return type_slice(string_t);
    }

    // os.Stdout / os.Stderr -> *os.File. Package VALUE members, like os.Args.
    // Written as two separate arms, not one combined condition, because
    // check_stdlib_coverage.sh extracts value members by pattern-matching the
    // one-package-one-name shape of the comparisons below. A combined
    // `(name == "Stdout" || name == "Stderr")` compiles identically and is
    // INVISIBLE to that extractor, which would leave both symbols ungated
    // while the gate still reported PASS.
    //
    // Do not spell that extractor pattern out literally anywhere in this file:
    // the extractor greps the SOURCE, so a comment quoting the shape is
    // matched as if it were a real arm and invents a phantom symbol.
    if (strcmp(package, "os") == 0 && strcmp(name, "Stdout") == 0) {
        return os_file_pointer_type(checker);
    }
    if (strcmp(package, "os") == 0 && strcmp(name, "Stderr") == 0) {
        return os_file_pointer_type(checker);
    }

    // math.Pi -> float64. A package VALUE member, not a call — the
    // returned type is the value's type, no type_function wrapper.
    double math_value = 0.0;
    if (strcmp(package, "math") == 0 && goo_math_const(name, &math_value)) {
        return type_checker_get_builtin(checker, TYPE_FLOAT64);
    }

    if (shim_error_value_symbol(package, name)) {
        return type_checker_error_type(checker);
    }

    return shim_signature_lookup(checker, package, name);
}

// For the escape analyses, which see no scope. Codegen checks a generic body again for each
// instance, and `x.m` can then be a method of another type. No declaration is right for all
// of them, so a second answer that differs from the first gives NULL.
static void record_method_decl(SelectorExprNode* selector, const Variable* method) {
    const bool checked_before = selector->base.node_type != NULL;
    const bool changed = checked_before && selector->method_decl != method->func_decl_node;
    selector->method_decl = changed ? NULL : method->func_decl_node;
}

// Struct embedding desugar: rewrite `o.X` into `(o.Hop1.Hop2).X` in place, so
// every downstream consumer (lvalue addressing, method receiver auto-address,
// pointer auto-deref) sees only constructs that already ship. Promotion in Go
// is DEFINED as this sugar — the rewrite is the spec, executed.
static ASTNode* embed_wrap_base(ASTNode* base, const EmbedResult* r, Position pos) {
    for (size_t i = 0; i < r->len; i++) {
        SelectorExprNode* s = (SelectorExprNode*)xmalloc(sizeof(SelectorExprNode));
        s->base.type = AST_SELECTOR_EXPR;
        s->base.pos = pos;
        s->base.node_type = NULL;
        s->base.next = NULL;
        s->base.tail = NULL;
        s->expr = base;
        s->selector = xstrdup(r->path[i]);
        s->constant = NULL;
        s->package_path = NULL;
        s->method_decl = NULL;
        base = (ASTNode*)s;
    }
    return base;
}

// P3.6 (method values): type_strip_receiver builds the func type a method
// selector yields in VALUE position. It lived here as a static until codegen
// became a second consumer, and now lives in types.c — see include/types.h
// for the contract and the reason for the move.

// The type of `pkg.Name`, or NULL after a message. A package with source has a Package
// whose `exports` scope holds copies of its A-Z symbols with their real signatures, so
// these come first. The table of the shims is for the names that have no source.
static Type* package_member_type(TypeChecker* checker, SelectorExprNode* selector) {
    const char* name = selector->selector;
    const Position pos = selector->base.pos;
    Package* package = type_checker_selector_package(checker, selector);
    if (package) {
        const Variable* exp = scope_lookup_variable(package->exports, name);
        if (exp && exp->type && exp->type->kind == TYPE_FUNCTION && exp->type->data.function.extern_decl) {
            type_error(checker, pos, "extern \"C\": '%s' can only be called", name);
            return NULL;
        }
        if (exp && exp->type) {
            return exp->type;
        }
        // The table of the shims goes by import path, so `import f "fmt"` and a user
        // package with the name `fmt` both find the correct function.
        // A name with a small letter is for the Goo source of that package only.
        const bool visible = name_is_exported(name) || (package == checker->current_package) || checker->in_codegen;
        Type* shim = visible ? stdlib_package_lookup(checker, package->import_path, name) : NULL;
        if (shim) {
            return shim;
        }
    }
    type_error(checker, pos, "Package '%s' has no member '%s'", ((IdentifierNode*)selector->expr)->name, name);
    return NULL;
}

Type* type_check_selector_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SELECTOR_EXPR) return NULL;

    SelectorExprNode* selector = (SelectorExprNode*)expr;
    if (!checker->in_codegen) {
        selector->package_path = NULL;   // this check of the node decides
    }

    // P3.6 (method values): capture-and-clear the call-position flag the
    // caller (type_check_call_expr) set for us, immediately. Cleared before
    // the recursive base-expression check just below (selector->expr —
    // e.g. `c` in `c.get` — is never itself a call callee) so that check
    // can't inherit it; restored around the embedding re-invocation further
    // down (this function calling itself after embed_wrap_base rewrites the
    // AST), which resolves this SAME logical selector post-rewrite and must
    // see the original call-position verdict again.
    int is_call_callee = checker->selector_call_position;
    checker->selector_call_position = 0;

    Type* expr_type = type_check_expression(checker, selector->expr);
    if (!expr_type) return NULL;

    if (expr_type->kind == TYPE_VOID) {
        type_error(checker, selector->expr->pos, "used as value");
        return NULL;
    }

    // P2.8 FIX F1 (cascade-suppression completeness): a poisoned base
    // expression (bound to a previously failed declaration — see
    // register_declared_names_after_failure) must not spawn a SECOND
    // diagnostic here. Single choke point, mirroring type_check_binary_
    // expr's guard: every struct/package/interface resolution below falls
    // through to "Selector on non-struct, non-package type" on a mismatch,
    // so guarding this one entry (e.g. a poisoned composite-literal
    // variable's `.field` access) covers all of them uniformly.
    if (type_is_poison(expr_type)) {
        expr->node_type = expr_type;
        return expr_type;
    }

    if (expr_type->kind == TYPE_PACKAGE && selector->expr->type == AST_IDENTIFIER) {
        Type* member = package_member_type(checker, selector);
        if (member) {
            expr->node_type = member;
        }
        return member;
    }

    // Struct field access (also covers *Struct via the codegen layer
    // which dereferences pointers automatically). Walk the fields of
    // the resolved struct Type until we find a matching name.
    Type* struct_type = expr_type;
    if (struct_type->kind == TYPE_POINTER &&
        struct_type->data.pointer.pointee_type &&
        struct_type->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        struct_type = struct_type->data.pointer.pointee_type;
    }
    if (struct_type->kind == TYPE_STRUCT) {
        for (size_t i = 0; i < struct_type->data.struct_type.field_count; i++) {
            StructField* f = &struct_type->data.struct_type.fields[i];
            if (f->name && strcmp(f->name, selector->selector) == 0) {
                expr->node_type = f->type;
                return f->type;
            }
        }
        // Not a field — try a method `T__selector`. Methods are registered
        // as ordinary functions under their mangled name, so a plain
        // variable lookup resolves them. Returns the method's function type;
        // the call expression then yields its return type.
        const char* tn = type_receiver_name(struct_type);
        if (tn) {
            char* mangled = type_method_mangled_name(tn, selector->selector);
            // P4.3: struct_type may be a package-owned receiver type (e.g.
            // shapes.Point) — its method Variable is never in main's own
            // scope chain; see type_checker_lookup_method's doc comment.
            Variable* m = mangled
                ? type_checker_lookup_method(checker, struct_type, selector->selector, mangled)
                : NULL;
            free(mangled);
            if (m && m->type && m->type->kind == TYPE_FUNCTION) {
                init_order_use(checker, m);
                record_method_decl(selector, m);
                if (is_call_callee) {
                    // Existing method-CALL path, byte-for-byte unchanged:
                    // the receiver stays spliced as params[0] — see
                    // type_check_call_expr's recv_offset logic just above
                    // this function in the file.
                    expr->node_type = m->type;
                    return m->type;
                }
                // P4.7 (sync shim): reached only when !is_call_callee (the
                // is_call_callee branch above always returns). sync.Mutex /
                // sync.WaitGroup methods lower directly to goo_sync_*
                // runtime wrappers keyed off the CALL SITE's receiver
                // expression (call_codegen.c) — there is no goo_pkg__sync__
                // symbol for a bound thunk to close over (sync has no Goo
                // source body; see type_checker_is_shim_import). Reject method
                // VALUES here, mirroring the interface method-value scope
                // cut above, rather than let this reach codegen and either
                // crash or bind the wrong thing. Rejection (not a thunk
                // that also calls the wrapper) is the v1 choice — sync
                // method values are rare in practice and the thunk path
                // would need its own lazy-init-aware codegen with no reuse
                // from the direct-call path built for B3.
                {
                    Package* owner = type_receiver_owner_package(struct_type);
                    // import_path, not ->name: ->name is the call-site
                    // identifier (`import s "sync"` sets it to "s"), which
                    // would silently miss this check under an alias.
                    // import_path is the canonical path, alias-independent.
                    if (owner && owner->import_path && strcmp(owner->import_path, "sync") == 0) {
                        type_error(checker, expr->pos,
                                   "method values on sync.%s are not supported in v1 "
                                   "(call %s directly)",
                                   tn, selector->selector);
                        return NULL;
                    }
                }
                // P3.6: value position (`f := c.get`, a callback argument, a
                // struct field initializer, ...) — yield the receiver-
                // STRIPPED signature (params[1..]) so `f` type-checks and
                // calls as a plain 0-or-more-arg func value. The receiver
                // itself is bound into the func value's env cell at codegen
                // time (composite_codegen.c's method arm); nothing here
                // allocates or copies — this is a pure type-level view.
                Type* stripped = type_strip_receiver(m->type);
                if (!stripped) return NULL;
                expr->node_type = stripped;
                return stripped;
            }
        }
        EmbedResult er = embedding_resolve(checker, struct_type, selector->selector);
        if (er.kind == EMBED_FIELD || er.kind == EMBED_METHOD) {
            selector->expr = embed_wrap_base(selector->expr, &er, expr->pos);
            // Re-resolve: each inserted hop is a real (embedded) field, and
            // the leaf is now a direct member of its owner. Restore the
            // call-position verdict captured at entry — this recursive call
            // resolves the SAME logical selector (post-rewrite), so it must
            // see it again, not the cleared default.
            checker->selector_call_position = is_call_callee;
            return type_check_selector_expr(checker, expr);
        }
        if (er.kind == EMBED_AMBIGUOUS) {
            type_error(checker, expr->pos,
                       "ambiguous selector '%s' (found via %s and %s)",
                       selector->selector, er.ambig_a, er.ambig_b);
            return NULL;
        }
        type_error(checker, expr->pos, "Struct has no field or method '%s'", selector->selector);
        return NULL;
    }

    // Interface method access (P4-4): resolve the selector in the interface's
    // method set. The method's function type carries NO receiver (unlike a
    // struct method's mangled function), so a call `a.M(args)` checks its args
    // directly against the method signature.
    if (expr_type->kind == TYPE_INTERFACE) {
        for (InterfaceMethod* im = expr_type->data.interface.methods; im; im = im->next) {
            if (im->name && strcmp(im->name, selector->selector) == 0) {
                // P3.6 follow-up (sub-B review): interface METHOD VALUES
                // (`f := i.m`) are a v1 scope cut — binding needs vtable
                // dispatch through the bound thunk, which doesn't exist.
                // Reject HERE with an accurate positioned message; without
                // this the value passes typecheck and dies at codegen with
                // a misleading "Selector can only be applied to struct
                // types" attributed to the wrong line.
                if (!is_call_callee) {
                    type_error(checker, expr->pos,
                               "method values on interface types are not supported in v1 "
                               "(call the method directly, or bind from the concrete type)");
                    return NULL;
                }
                expr->node_type = im->type;
                return im->type;
            }
        }
        type_error(checker, expr->pos, "%s has no method '%s'",
                   expr_type->data.interface.name ? expr_type->data.interface.name
                                                  : "interface",
                   selector->selector);
        return NULL;
    }

    // error.Error() -> string (Phase 6 Task 3). The error type is the tagged
    // nullable handle (name=="error"); it carries no method set, so it must
    // be special-cased here BEFORE the named-type method lookup below (which
    // would look for a nonexistent "error__Error" function and fall through
    // to the generic rejection).
    if (type_is_error(expr_type) &&
        strcmp(selector->selector, "Error") == 0) {
        Type* ret = type_checker_get_builtin(checker, TYPE_STRING);
        expr->node_type = ret;
        return ret;
    }

    // Named non-struct type (e.g. `type IntSlice []int`) method call: resolve
    // `Name__selector` exactly like the struct method path above (1199-1208).
    // P3.6: same call-vs-value fork as that path too — a named-int method in
    // value position (`f := n.double`) yields the receiver-stripped
    // signature, while a call callee keeps the spliced receiver for
    // type_check_call_expr's recv_offset logic. A call can also go through a
    // pointer to the named type (`p.double()`, p *MyInt), which `defer` needs
    // (see defer_bind_receiver). A method VALUE through a pointer
    // falls through to the rejection below.
    const Type* named = expr_type;
    if (is_call_callee && expr_type->kind == TYPE_POINTER && expr_type->data.pointer.pointee_type) {
        named = expr_type->data.pointer.pointee_type;
    }
    if (named->name) {
        char* mangled = type_method_mangled_name(named->name, selector->selector);
        // P4.3: same package-owned-receiver fallback as the struct arm above.
        Variable* m = mangled
            ? type_checker_lookup_method(checker, named, selector->selector, mangled)
            : NULL;
        free(mangled);
        if (m && m->type && m->type->kind == TYPE_FUNCTION) {
            init_order_use(checker, m);
            record_method_decl(selector, m);
            if (is_call_callee) {
                expr->node_type = m->type;
                return m->type;
            }
            Type* stripped = type_strip_receiver(m->type);
            if (!stripped) return NULL;
            expr->node_type = stripped;
            return stripped;
        }
    }

    // Function generics Tier B: a method call on a bounded type parameter.
    // `x.M()` where x : TYPE_PARAM resolves M against the bound interface's
    // method set (the checker sees the abstract T; monomorphization later
    // dispatches to the concrete type's M). An `any` (0-method) bound has no
    // methods, so an attempted method call correctly reaches the reject below.
    if (expr_type->kind == TYPE_PARAM &&
        expr_type->data.type_param.constraint &&
        expr_type->data.type_param.constraint->kind == TYPE_INTERFACE) {
        Type* bound = expr_type->data.type_param.constraint;
        for (InterfaceMethod* im = bound->data.interface.methods; im; im = im->next) {
            if (im->name && strcmp(im->name, selector->selector) == 0) {
                expr->node_type = im->type;
                return im->type;
            }
        }
        type_error(checker, expr->pos,
                   "type parameter %s (constraint %s) has no method '%s'",
                   expr_type->data.type_param.name ? expr_type->data.type_param.name : "T",
                   bound->data.interface.name ? bound->data.interface.name : "interface",
                   selector->selector);
        return NULL;
    }

    type_error(checker, expr->pos, "Selector on non-struct, non-package type");
    return NULL;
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
