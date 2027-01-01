#include "init_order.h"
#include "types.h"
#include "embedding.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/untyped_const.h"
#include "shim_signatures.h"  // P4.1: declarative stdlib-shim call signatures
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
