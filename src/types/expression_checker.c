#include "init_order.h"
#include "types.h"
#include "extern_check.h"
#include "embedding.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/operator_types.h"
#include "src/types/untyped_const.h"
#include "shim_signatures.h"  // P4.1: declarative stdlib-shim call signatures
#include "comptime.h"  // comptime_eval_expression and the comptime context
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Comptime value params (fix round 4): goo_expr_references_comptime_param
// now lives in const_fold.c, declared in const_fold.h.
// Task 3b: the composite-value adaptation helper (defined below, near
// type_check_struct_literal, its original #101 sink) is now ALSO the
// element-value hook for slice literals (check_slice_elements), array
// literals, and map literal values — all four sinks share the exact same
// "adapt an untyped numeric-rooted value to the declared slot type, with
// the task-3 range check" shape, so they share the one function instead of
// growing four copies. Forward-declared because the element sinks appear
// earlier in this file than the definition.
static Type* adapt_field_init_value(TypeChecker* checker, ASTNode* v, Type* field_type, Type* vt);

// An elided composite value `{...}` in a slice, array or map literal has no type
// of its own. The declared element type goes on the node, so that
// type_check_struct_literal can resolve it.
static void stamp_elided_literal(ASTNode* value, Type* declared) {
    if (value->type == AST_STRUCT_LITERAL &&
        ((StructLiteralNode*)value)->type_name == NULL) {
        value->node_type = declared;
    }
}

// Validate each element of a slice composite literal against the declared
// element type. Returns 1 on success; emits a type_error and returns 0 on the
// first incompatible element. Shared by the anonymous []T{} path and the named
// slice-type path so the element rules live in one place.
static int check_slice_elements(TypeChecker* checker, ASTNode* elements,
                                Type* want_elem, Position pos) {
    (void)pos; // reserved; per-element errors use e->pos for precision
    size_t i = 0;
    for (ASTNode* e = elements; e; e = e->next, i++) {
        // Keyed elements (`index: value`) are supported for array literals but
        // not yet for slices (a slice's backing length would grow to max
        // index + 1). Reject cleanly rather than fall through to a confusing
        // "Unknown expression type".
        if (e->type == AST_KEYED_ELEMENT) {
            type_error(checker, e->pos,
                       "keyed elements in slice literals are not yet supported "
                       "(use an array literal `[N]T{...}`)");
            return 0;
        }
        stamp_elided_literal(e, want_elem);
        Type* et = type_check_expression(checker, e);
        if (!et) return 0;
        // Task 3b: adapt an untyped numeric-rooted element to the declared
        // element type BEFORE the compat checks below — carries the task-3
        // range check, so `[]int8{300}` is rejected ("constant 300 overflows
        // int8", Go-conformant) instead of silently truncating to 44 at
        // codegen's width coercion. NULL means that rejection fired (error
        // already emitted). A float-rooted element meeting an integer
        // element type is deliberately NOT adapted (adapt_field_init_value's
        // #100 asymmetry), so it still falls through to the explicit
        // float->int rejection just below.
        et = adapt_field_init_value(checker, e, want_elem, et);
        if (!et) return 0;
        // A float element in an integer slice would silently truncate
        // (`[]int{1, 2.5, 3}` -> 1 0 3) — type_compatible wrongly permits it
        // as a numeric conversion. Reject the lossy float->int case explicitly.
        if (type_is_integer(want_elem)
            && (et->kind == TYPE_FLOAT32 || et->kind == TYPE_FLOAT64)) {
            type_error(checker, e->pos,
                       "Slice literal element %zu: cannot use float "
                       "value in a '%s' slice (would truncate)",
                       i, type_to_string(want_elem));
            return 0;
        }
        // An interface element type accepts any concrete implementer
        // (boxed at codegen); check_interface_assign emits its own
        // "does not implement" diagnostic.
        if (want_elem->kind == TYPE_INTERFACE) {
            if (!check_interface_assign(checker, et, want_elem, e->pos)) {
                return 0;
            }
        } else {
            const int assignable = value_assignable(checker, e, et, want_elem);
            if (assignable == 0) {
                type_error(checker, e->pos,
                           "Slice literal element %zu type '%s' is not "
                           "compatible with declared element type '%s'",
                           i, type_to_string(et), type_to_string(want_elem));
            }
            if (assignable <= 0) { return 0; }
        }
    }
    return 1;
}

// Closures Branch B, Task 1: func literal `func(params) result { body }` in
// expression position. Builds the signature from the literal's OWN
// params/return_type — the exact same param-walk as type_from_ast's
// AST_FUNC_TYPE arm (type_checker.c), including the #105 variadic-last-
// param model (wrap in TYPE_SLICE, set is_variadic on the resulting
// function Type). Not shared code with that arm (it lives in a different
// file outside this task's allowlist) but deliberately kept in lockstep —
// see that arm's comment for the shape this mirrors.
//
// Closures Task 2 (capture): the literal's body scope now chains directly
// onto the ENCLOSING scope (no more T1's "root at package/global" stand-in —
// see the git history of this comment for that earlier behavior), with
// is_function_boundary=1 marking the scope pushed for the literal's own
// body. type_check_identifier's scope walk uses that marker to detect a
// capture: a resolution that has to leave this (or a nested literal's) own
// boundary scope to find its binding. Codegen's promotion pass
// (function_codegen.c) heap-allocates every captured variable's storage so
// the closure's env can hold a pointer to it that outlives the declaring
// frame — see "Capture" in docs/superpowers/specs/2026-07-03-closures-
// design.md. Package-level functions/vars/consts/imports still resolve
// exactly as before (never captures): they live in the root/package scope,
// which is never is_function_boundary, so type_check_identifier's "found in
// a FUNCTION scope" check excludes them.
static Type* type_check_func_lit(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_FUNC_LIT) return NULL;
    FuncLitNode* lit = (FuncLitNode*)expr;

    size_t param_count = 0;
    for (ASTNode* p = lit->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        // Comptime-value params gap-fix: a comptime parameter demands a
        // concrete callee Variable with a func_decl_node (Task 2's
        // type_check_call_expr walks that back-reference to find
        // is_comptime_param) — a func literal is called through its
        // expression's Type alone, never resolving to such a Variable, so
        // the check silently never fires and `comptime n` behaves as a
        // plain runtime int. Reject it here, at the literal's own
        // signature-build time.
        if (((VarDeclNode*)p)->is_comptime_param) {
            type_error(checker, p->pos,
                "comptime parameters are only supported on named functions");
            return NULL;
        }
        param_count++;
    }

    Type** param_types = NULL;
    int is_variadic = 0;
    if (param_count > 0) {
        param_types = calloc(param_count, sizeof(Type*));
        if (!param_types) return NULL;
        size_t idx = 0;
        for (ASTNode* p = lit->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            Type* pt = pd->type ? type_from_ast(checker, pd->type)
                                : type_checker_get_builtin(checker, TYPE_INT32);
            if (!pt) { free(param_types); return NULL; }
            if (pd->is_variadic_param) {
                pt = type_slice(pt);
                is_variadic = 1;
            }
            param_types[idx++] = pt;
        }
    }

    Type* return_type = lit->return_type
        ? type_from_ast(checker, lit->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);
    if (lit->return_type && !return_type) { free(param_types); return NULL; }

    Type* func_type = type_function(param_types, param_count, return_type);
    if (func_type) func_type->data.function.is_variadic = is_variadic;
    free(param_types);  // type_function copies what it needs
    if (!func_type) return NULL;

    // Chain the literal's body scope onto the currently-active (enclosing)
    // scope — Closures Task 2 (see the doc comment above); T1 rooted this at
    // package/global instead.
    Scope* enclosing_scope = checker->current_scope;

    scope_push(checker);
    checker->current_scope->is_function_boundary = 1;

    // Codegen-hardening R1-TC: snapshot the WHOLE per-function scratch
    // struct (active_type_params, literal_stack, label registry, goto-label
    // registry, arena-nesting chain) in one assignment before this
    // literal's own body-check mutates any of it — mirrors cfctx_save's
    // role for codegen (function_codegen.c's codegen_generate_func_lit).
    // Captured BEFORE the literal-stack push just below, so tc_fctx_restore
    // at the end both restores the label/goto/arena namespaces AND pops
    // this literal's own stack entry in the same single assignment — no
    // separate literal_stack_len-restore line needed.
    TcFunctionContext saved_tcfctx;
    tc_fctx_save(&saved_tcfctx, &checker->tc_fctx);

    // Push this literal onto the checker's literal stack so
    // type_check_identifier can relay a transitive capture through every
    // currently-open literal (types.h's TcFunctionContext.literal_stack doc
    // comment). Degrades gracefully at GOO_CLOSURE_MAX_NESTING (push
    // silently skipped) instead of desyncing the stack — tc_fctx_restore
    // above still balances it either way.
    if (checker->tc_fctx.literal_stack_len < GOO_CLOSURE_MAX_NESTING) {
        checker->tc_fctx.literal_stack[checker->tc_fctx.literal_stack_len] = expr;
        checker->tc_fctx.literal_stack_len++;
    }

    // Track the return type so a `return` inside the literal's body checks
    // against the LITERAL's declared return, not whatever enclosing
    // function's return type was active (mirrors type_check_function_decl's
    // save/restore of this exact field, type_checker.c).
    Type* saved_return_type = checker->current_return_type;
    checker->current_return_type = return_type;

    // Codegen-hardening R1-TC: a func literal gets its own label AND
    // goto-label namespace, same rationale as type_check_function_decl's
    // own tc_fctx_reset (type_checker.c) — a label/goto inside the closure
    // must not collide with (or be visible to) the enclosing function's.
    // Unlike that boundary, arena_chain_depth ALSO needs an explicit reset
    // here (a closure's own arena-nesting path must be measured from ITS
    // OWN body, not offset by however many `arena{}` blocks happen to
    // lexically enclose the literal in the outer function) — inlined the
    // same way ControlFlowContext.loop_depth gets an extra explicit reset
    // in codegen_generate_func_lit beyond cfctx_reset's own minimal scope.
    tc_fctx_reset(&checker->tc_fctx);
    checker->tc_fctx.arena_chain_depth = 0;
    if (lit->body) {
        type_check_collect_goto_labels(checker, lit->body);
    }

    // gofmt-syntax-b Task 3: same independent-namespace save/restore as
    // the label/goto-label registries just above — `fallthrough` cannot
    // cross a func-literal boundary even when the literal is lexically
    // written inside a switch case's body (Go: the literal is its own
    // function). Kept outside TcFunctionContext (see that struct's own doc
    // comment, types.h).
    FallthroughContext saved_fallthrough_ctx = checker->fallthrough_ctx;
    checker->fallthrough_ctx = FALLTHROUGH_CTX_NONE;

    if (lit->params) {
        for (ASTNode* p = lit->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            Type* pt = pd->type ? type_from_signature(checker, pd->type)
                                : type_checker_get_builtin(checker, TYPE_INT32);
            if (pd->is_variadic_param && pt) pt = type_slice(pt);
            if (pt) {
                for (size_t i = 0; i < pd->name_count; i++) {
                    Variable* pv = variable_new(pd->names[i], pt, pd->base.pos);
                    if (pv) {
                        pv->is_initialized = 1;
                        // Closures Task 2: backref for capture stamping (see
                        // type_check_function_decl's identical convention).
                        pv->decl_node = (struct ASTNode*)pd;
                        scope_add_variable(checker->current_scope, pv);
                    }
                }
            }
        }
    }

    // Check the body statements — reuse type_check_statement exactly like
    // type_check_function_decl's own body traversal (type_checker.c) rather
    // than duplicating that logic.
    int ok = 1;
    if (lit->body) {
        ok = type_check_statement(checker, lit->body);
    }

    // P2.4: missing-return analysis — same rule and rationale as
    // type_check_function_decl's identical check (type_checker.c), applied
    // to a func literal's own declared return type/body instead of an
    // enclosing named function's.
    if (ok && lit->body && return_type && return_type->kind != TYPE_VOID) {
        if (!stmt_is_terminating(lit->body)) {
            type_error(checker, lit->body->pos, "missing return");
            ok = 0;
        }
    }

    checker->fallthrough_ctx = saved_fallthrough_ctx;
    tc_fctx_restore(&checker->tc_fctx, &saved_tcfctx);
    checker->current_return_type = saved_return_type;
    scope_pop(checker);
    checker->current_scope = enclosing_scope;

    if (!ok) return NULL;

    expr->node_type = func_type;
    return func_type;
}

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

// `j++` / `j--`: the type is the operand's type, and it must be numeric.
// Codegen adds or subtracts one of that type, and it reports an operand that is
// not an lvalue.
static Type* type_check_postfix_expr(TypeChecker* checker, ASTNode* expr) {
    PostfixExprNode* p = (PostfixExprNode*)expr;
    Type* t = type_check_expression(checker, p->operand);
    if (!t) {
        return NULL;
    }
    if (!type_is_poison(t) && !type_is_numeric(t)) {
        type_error(checker, expr->pos, "%s requires a numeric operand, got %s",
                   p->operator == TOKEN_INCREMENT ? "++" : "--", type_to_string(t));
        return NULL;
    }
    expr->node_type = t;
    return t;
}

static bool is_nil_literal(const ASTNode* e) {
    return e && (e->type == AST_LITERAL) && (((const LiteralNode*)e)->literal_type == TOKEN_NIL);
}

// `[]byte(s)` and `[]T(nil)`. Each other `[]T(x)` is refused here, because codegen has
// no lowering for it.
static Type* type_check_slice_conversion(TypeChecker* checker, ASTNode* expr) {
    SliceConvNode* conv = (SliceConvNode*)expr;
    // conv->slice_type is a type node, not a value expression, so it goes
    // through type_from_ast: type_check_expression has no AST_SLICE_TYPE case.
    Type* target = type_from_ast(checker, conv->slice_type);
    Type* src = type_check_expression(checker, conv->operand);
    if (!target || !src) {
        return NULL;
    }
    if (target->kind == TYPE_SLICE && is_nil_literal(conv->operand)) {
        expr->node_type = target;
        conv->operand->node_type = target;
        return target;
    }
    if (target->kind != TYPE_SLICE ||
        target->data.slice.element_type->kind != TYPE_UINT8) {
        type_error(checker, expr->pos,
            "[]T(x) conversion is only supported for []byte(string) in v1");
        return NULL;
    }
    if (src->kind != TYPE_STRING) {
        type_error(checker, expr->pos,
            "[]byte(x) requires a string operand, got %s", type_to_string(src));
        return NULL;
    }
    expr->node_type = target;
    return target;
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

// Checks key number `index` of a map literal against the declared key type.
// False after a message.
static bool check_map_key(TypeChecker* checker, ASTNode* key, Type* want_key, size_t index) {
    Type* kt = type_check_expression(checker, key);
    if (!kt) {
        return false;
    }
    // An interface key type accepts each concrete implementer.
    // check_interface_assign gives its own message.
    if (want_key->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, kt, want_key, key->pos) != 0;
    }
    // Keys take the same adaption and range check as values: an untyped `300`
    // is type_compatible with int8, so without it `map[int8]int{300: 1}` passes
    // and the raw i64 key reaches the runtime, outside the declared key type. A
    // key in range is safe: codegen widens a narrow key to the i64 of the
    // runtime by its signedness, which equals the folded value.
    kt = adapt_field_init_value(checker, key, want_key, kt);
    if (!kt) {
        return false;
    }
    const int assignable = value_assignable(checker, key, kt, want_key);
    if (assignable == 0) {
        type_error(checker, key->pos,
                   "Map literal key %zu type '%s' is not compatible "
                   "with declared key type '%s'",
                   index, type_to_string(kt), type_to_string(want_key));
    }
    return assignable > 0;
}

// Checks value number `index` of a map literal against the declared value type.
// False after a message.
static bool check_map_value(TypeChecker* checker, ASTNode* value, Type* want_val, size_t index) {
    stamp_elided_literal(value, want_val); // map[string]P{"p": {X: 1}}
    Type* vt = type_check_expression(checker, value);
    if (!vt) {
        return false;
    }
    // The element adaption and range check of slices and arrays:
    // `map[string]int8{"a": 300}` is refused and not truncated.
    vt = adapt_field_init_value(checker, value, want_val, vt);
    if (!vt) {
        return false;
    }
    // An interface value type accepts each concrete implementer, which codegen
    // boxes. type_compatible refuses a concrete type here.
    // check_interface_assign gives its own message.
    if (want_val->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, vt, want_val, value->pos) != 0;
    }
    const int assignable = value_assignable(checker, value, vt, want_val);
    if (assignable < 0) {
        return false;
    }
    if (assignable == 0) {
        type_error(checker, value->pos,
                   "Map literal value %zu type '%s' is not compatible "
                   "with declared value type '%s'",
                   index, type_to_string(vt), type_to_string(want_val));
        return false;
    }
    return true;
}

// `map[K]V{ ... }`. The type is TYPE_MAP(K, V). Each key and each value is
// checked against the declared types, so that a wrong entry is a type error and
// not an LLVM failure.
static Type* type_check_map_lit(TypeChecker* checker, ASTNode* expr) {
    MapLitNode* lit = (MapLitNode*)expr;
    Type* mt = type_from_ast(checker, lit->map_type);
    if (!mt) {
        return NULL;
    }
    if (mt->kind != TYPE_MAP) {
        // Only a literal of a NAMED type gets here: the parser made a map
        // literal of `T{"k": v}` because a key is not a field name
        // (composite_lit_new), and T is not a map type.
        type_error(checker, expr->pos,
                   "a composite literal of type '%s' cannot have a key that "
                   "is not a field name: the type is not a map",
                   type_to_string(mt));
        return NULL;
    }
    size_t ki = 0;
    for (ASTNode* k = lit->keys; k; k = k->next, ki++) {
        if (!check_map_key(checker, k, mt->data.map.key_type, ki)) {
            return NULL;
        }
    }
    size_t vi = 0;
    for (ASTNode* v = lit->values; v; v = v->next, vi++) {
        if (!check_map_value(checker, v, mt->data.map.value_type, vi)) {
            return NULL;
        }
    }
    expr->node_type = mt;
    return mt;
}

// The Go form `[]T{...}`: the node holds the declared slice type. Each element
// is checked against T, and the literal gets the declared type, also when it is
// empty.
static Type* type_check_typed_slice_lit(TypeChecker* checker, ASTNode* expr) {
    SliceLitNode* lit = (SliceLitNode*)expr;
    Type* declared = type_from_ast(checker, lit->elem_type);
    if (!declared || declared->kind != TYPE_SLICE) {
        return NULL;
    }
    Type* want = declared->data.slice.element_type;
    if (!want) {
        return NULL;
    }
    // codegen_generate_slice_lit coerces each element to the declared width
    // (slice_coerce_elem). The compatibility of each element, with the refusal
    // of float to int, is checked here.
    if (!check_slice_elements(checker, lit->elements, want, expr->pos)) {
        return NULL;
    }
    expr->node_type = declared;
    return declared;
}

// A slice literal: `[]T{...}`, or the Goo form `[1, 2, 3]`, which takes the
// element type from the first element.
static Type* type_check_slice_lit(TypeChecker* checker, ASTNode* expr) {
    SliceLitNode* lit = (SliceLitNode*)expr;
    if (lit->elem_type) {
        return type_check_typed_slice_lit(checker, expr);
    }
    if (!lit->elements) {
        // No element to infer from: the element type is int (int64), Go's
        // default integer type.
        Type* def = type_checker_get_builtin(checker, TYPE_INT64);
        Type* st = type_slice(def);
        expr->node_type = st;
        return st;
    }
    Type* elem_type = NULL;
    size_t i = 0;
    for (ASTNode* e = lit->elements; e; e = e->next, i++) {
        Type* et = type_check_expression(checker, e);
        if (!et) {
            return NULL;
        }
        if (!elem_type) {
            elem_type = et;
        } else {
            const int assignable = value_assignable(checker, e, et, elem_type);
            if (assignable == 0) {
                type_error(checker, e->pos,
                           "Slice literal element %zu type '%s' is not "
                           "compatible with element type '%s'",
                           i, type_to_string(et), type_to_string(elem_type));
            }
            if (assignable <= 0) { return NULL; }
        }
    }
    Type* st = type_slice(elem_type);
    expr->node_type = st;
    return st;
}

// What the walk of the elements of an array literal knows: the element type,
// the declared length, and the indexes that it saw.
typedef struct {
    Type* want;
    uint64_t length;        // a placeholder if comptime_len is set
    bool comptime_len;
    int64_t cur;            // last assigned index
    uint64_t max_idx_plus1; // highest index + 1 seen
} ArrayElements;

// The declared length of `[N]T`, or UINT32_MAX for `[...]T`: there the elements
// give the length, and codegen gives LLVM a length of 32 bits, so a larger
// index is out of bounds. False after a message.
static bool check_array_length(TypeChecker* checker, const ASTNode* expr,
                               ArrayTypeNode* at, uint64_t* length) {
    *length = UINT32_MAX;
    if (at->length != NULL && !goo_fold_const_int_ctx(checker, at->length, length)) {
        type_error(checker, expr->pos,
                   "array literal: length must be a constant expression");
        return false;
    }
    // The same rejection as in type_from_ast: a negative length that wraps to a
    // size_t hangs the compiler later.
    if ((int64_t)*length < 0) {
        type_error(checker, expr->pos,
                   "array length must be non-negative");
        return false;
    }
    return true;
}

// Checks one element, keyed (`index: value`, a sparse Go table) or bare. A keyed
// element puts its value at the constant index, and a bare one at the previous
// index + 1. Codegen fills the gaps with zero. False after a message.
static bool check_array_element(TypeChecker* checker, ASTNode* e, ArrayElements* elements) {
    ASTNode* value = e;
    if (e->type == AST_KEYED_ELEMENT) {
        KeyedElementNode* ke = (KeyedElementNode*)e;
        uint64_t k = 0;
        if (!goo_fold_const_int(ke->key, &k)) {
            type_error(checker, e->pos,
                       "array literal: element index must be a "
                       "constant integer expression");
            return false;
        }
        elements->cur = (int64_t)k;
        value = ke->value;
    } else {
        elements->cur += 1;
    }
    const int64_t cur = elements->cur;
    // A comptime length is a placeholder here, so it gives no bound.
    if (cur < 0 || (!elements->comptime_len && (uint64_t)cur >= elements->length)) {
        type_error(checker, e->pos,
                   "array literal: index %lld out of bounds for "
                   "length %llu",
                   (long long)cur, (unsigned long long)elements->length);
        return false;
    }
    if ((uint64_t)cur + 1 > elements->max_idx_plus1) {
        elements->max_idx_plus1 = (uint64_t)cur + 1;
    }

    stamp_elided_literal(value, elements->want);
    Type* et = type_check_expression(checker, value);
    if (!et) {
        return false;
    }
    // The element adaption and range check of check_slice_elements:
    // `[2]int8{300, 5}` is refused as `[]int8{300}` is.
    et = adapt_field_init_value(checker, value, elements->want, et);
    if (!et) {
        return false;
    }
    const int assignable = value_assignable(checker, value, et, elements->want);
    if (assignable == 0) {
        type_error(checker, e->pos,
                   "array literal element at index %lld: cannot use "
                   "%s as %s",
                   (long long)cur, type_to_string(et), type_to_string(elements->want));
    }
    return assignable > 0;
}

// `[N]T{e...}`: the element type comes from the declared array type, and N is
// folded. Each element must be compatible with T (codegen coerces widths).
static Type* type_check_array_lit(TypeChecker* checker, ASTNode* expr) {
    ArrayLitNode* lit = (ArrayLitNode*)expr;
    ArrayTypeNode* at = (ArrayTypeNode*)lit->array_type;
    if (!at || at->base.type != AST_ARRAY_TYPE) {
        return NULL;
    }
    ArrayElements elements = { .cur = -1 };
    elements.want = type_from_ast(checker, at->element_type);
    if (!elements.want) {
        type_error(checker, expr->pos, "array literal: unknown element type");
        return NULL;
    }
    const bool open = at->length == NULL;
    if (!check_array_length(checker, expr, at, &elements.length)) {
        return NULL;
    }
    // In the template body of a comptime function the length of `[n]int{1, 2}`
    // is a placeholder. A bound check against it refuses a length that the user
    // did not write. codegen_generate_array_lit sizes the array of each instance
    // from the real value. The element types are still checked here.
    elements.comptime_len = goo_expr_references_comptime_param(checker, at->length);
    for (ASTNode* e = lit->elements; e; e = e->next) {
        if (!check_array_element(checker, e, &elements)) {
            return NULL;
        }
    }
    uint64_t n = elements.length;
    if (open) {
        // Each later reader resolves the type node again, so the node gets the
        // length that the elements give.
        char length[24];
        snprintf(length, sizeof(length), "%llu", (unsigned long long)elements.max_idx_plus1);
        at->length = (ASTNode*)ast_literal_new(TOKEN_INT, length, at->base.pos);
        if (!at->length) {
            return NULL;
        }
        n = elements.max_idx_plus1;
    }
    Type* arr = type_array(elements.want, (size_t)n);
    // The mark goes with the Type, so that the check of a constant index also
    // waits for the instance, and no message shows the placeholder length.
    if (arr && elements.comptime_len) {
        type_array_mark_comptime(arr, at->length);
    }
    expr->node_type = arr;
    return arr;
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

// type_compatible lets each number into a float, and codegen puts the bits of the
// value into the field with no conversion: a float64 in a float32 field reads as 0.
static bool float_field_mismatch(const Type* value, const Type* field) {
    return field && type_is_float(field) && type_is_numeric(value) && value->kind != field->kind;
}

// Whether one value of a struct literal can go into its field. Reports why not.
static bool check_field_value(TypeChecker* checker, ASTNode* value, Type* value_type,
                              const char* name, Type* field_type) {
    if (field_type && field_type->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, value_type, field_type, value->pos) != 0;
    }
    const int assignable = value_assignable(checker, value, value_type, field_type);
    if (assignable < 0) { return false; }
    if (assignable == 0 || float_field_mismatch(value_type, field_type)) {
        type_error(checker, value->pos, "Cannot use %s as field '%s' of type %s",
                   type_to_string(value_type), name, type_to_string(field_type));
        return false;
    }
    return true;
}

// Composite field-init sink (task 3): adapt an untyped numeric-rooted field
// value (a bare literal, unary -/+/^, or arithmetic binop composed of those
// — see untyped_const_is_int_rooted / untyped_const_is_float_rooted's doc comments) to
// the struct field's declared type, mirroring type_check_binary_expr's
// int-int / float-float / cross-kind blocks but for a single field-value
// node rather than two binop operands. Without this, `Q{F: 2.5}` (F
// float32) reaches codegen with the literal still stamped FLOAT64 (its
// checker default) and codegen_build_struct_value only width-coerces
// INTEGER-kind field mismatches (SExt/Trunc) — a float-kind or width
// mismatch InsertValues the wrong-shaped constant, silently storing the
// double's raw bit pattern into the float32 slot (verified via
// --emit-llvm: `store %Q { double 2.5, ... }` into a `{float, double,
// i32}` %Q — the printed "double 2.5" bytes land where a 4-byte float is
// read back, producing 0; an int literal into a float64 field is worse,
// landing raw integer bits that read back as a denormal near-zero double).
//
// Returns the field's type if adaptation happened (the compat check below
// must use this instead of the pre-adaptation `vt`, same as `left_type =
// right_type` in the binop blocks), or `vt` unchanged otherwise (value
// isn't rooted — a typed variable, call, or conversion — or the field
// isn't numeric).
//
// Asymmetry preserved from #100 (float->int assignment rejection): an
// int-rooted value adapts to ANY numeric field (int or float), but a
// float-rooted value adapts ONLY to a float field — float->int is never
// adapted here, so `Q{N: 2.5}` (N int32) falls through to the existing
// type_compatible rejection below instead of silently truncating.
//
// Task 3: returns NULL (distinct from `vt`, which is never NULL when this
// is called — every call site already bailed on a NULL vt) when the
// adapter's range check rejects an out-of-range literal (e.g. `Q{N: 300}`,
// N int8) — the type_error was already emitted by the adapter. Callers must
// check for NULL and return NULL themselves.
//
// Task 3b: no longer struct-field-only — this is now the shared element
// sink for slice literals (check_slice_elements), array literals, and map
// literal values too (see the forward declaration's comment at the top of
// this file). "field_type" reads as "declared slot type" at those call
// sites; the semantics (including the #100 float->int asymmetry and the
// task-3 range check) are identical for all four.
static Type* adapt_field_init_value(TypeChecker* checker, ASTNode* v, Type* field_type, Type* vt) {
    if (vt && vt->kind == TYPE_VOID) {
        type_error(checker, v->pos, "used as value");
        return NULL;
    }
    // Fix 2 (comptime-param functions are not first-class values): this is
    // the one sink every composite-literal value routes through (struct
    // field, slice element, array element, map value — see the Task 3b note
    // above), so the "cannot store a comptime-param function in a composite"
    // rule lives here instead of four copies at the call sites. Checked
    // BEFORE the numeric early-return below — a function type is never
    // numeric, so it would otherwise sail through untouched. NULL signals
    // rejection (error already emitted), exactly like the range-check
    // rejections below; every caller already propagates NULL.
    if (!reject_comptime_function_value(checker, v, vt, v->pos,
                                        "stored in a composite literal")) {
        return NULL;
    }
    if (!field_type || !type_is_numeric(field_type)) return vt;
    if (type_is_float(field_type)) {
        return untyped_const_to_float(checker, v, vt, field_type);
    } else if (type_is_integer(field_type)) {
        // for_float_context=0: an integer target, so shifts and /,% are
        // all safe to adapt (see untyped_const_is_int_rooted's doc comment).
        if (untyped_const_is_int_rooted(checker, v, 0)) {
            if (!untyped_const_adapt_int(checker, v, field_type, 0, 1)) return NULL;
            return field_type;
        }
        // Arc 7 (n): a CONST IDENTIFIER is not a literal leaf, so ident-
        // bearing constant slot values (`S{x: a}`, `[]int8{a}`, `[2]int8{a,
        // 1}`, map values — every composite slot routes through here, Task
        // 3b) skipped the rooted adapter above and codegen's width coercion
        // truncated the store. Judge the FOLDED value via the shared core
        // (untyped_const_check_int_fits — same admission and disjointness
        // argument as the arc-5 var-decl leg: untyped_const_is_int_rooted admits
        // no identifier leaf, so literal shapes keep the per-literal
        // adapter semantics bit-for-bit). Fit (1) falls through returning
        // `vt` unchanged — the caller's value_assignable accepts it and
        // codegen's coercion is exact for a representable value. Not-
        // applicable (0) — plain variables, comptime-param-tainted — is
        // for the caller to judge.
        if (untyped_const_check_int_fits(checker, v, field_type) < 0) return NULL;
    }
    return vt;
}

// The parser reads `Table{}` and `Table{k: 3}` as struct literals, because it
// cannot know that Table is a map type (issue #525). Make the node a map literal
// IN PLACE: the parent keeps its pointer, and each later pass, the release
// analysis too, sees only the map literal that it already knows.
static Type* type_check_map_from_struct_literal(TypeChecker* checker, ASTNode* expr) {
    StructLiteralNode lit = *(StructLiteralNode*)expr;
    if (lit.field_count > 0U && !lit.field_names) {
        type_error(checker, expr->pos, "missing key in map literal");
        return NULL;
    }
    for (size_t n = 0; n < lit.field_count; n++) {
        if (!lit.field_names[n]) {
            type_error(checker, expr->pos,
                       "mixture of key: value and value elements in a map literal");
            return NULL;
        }
    }

    BasicTypeNode* named = xcalloc(1, sizeof(BasicTypeNode));
    named->base.type = AST_BASIC_TYPE;
    named->base.pos = expr->pos;
    named->name = lit.type_name;
    named->package = lit.type_package;

    // A key that is a name is a variable or a constant here, not a field.
    ASTNode* keys = NULL;
    size_t i = 0;
    for (const ASTNode* value = lit.field_values; value; value = value->next) {
        ASTNode* key = (ASTNode*)ast_identifier_new(lit.field_names[i], value->pos);
        free(lit.field_names[i]);
        i++;
        if (keys) {
            ast_add_child(keys, key);
        } else {
            keys = key;
        }
    }
    free(lit.field_names);

    static_assert(sizeof(MapLitNode) <= sizeof(StructLiteralNode),
                  "a map literal must fit in the node that it replaces");
    MapLitNode* map = (MapLitNode*)expr;
    map->base.type = AST_PAREN_EXPR;
    map->map_type = (ASTNode*)named;
    map->keys = keys;
    map->values = lit.field_values;
    return type_check_expression(checker, expr);
}

// `Point{x: 3, y: 4}` / `Point{3, 4}`. Omitted keyed fields take their
// zero value (Go semantics — matches the zero-initializing alloca that
// `var p Point` already gets in codegen); positional form must cover
// every declared field.
Type* type_check_struct_literal(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_STRUCT_LITERAL) return NULL;

    StructLiteralNode* lit = (StructLiteralNode*)expr;

    // Elided composite literal `{...}`: the type name is omitted and the target
    // type is inferred from context (the enclosing array/slice element type, or
    // — Task 4 — a map's declared value type V), which the caller pre-stamps on
    // expr->node_type before dispatching here. Resolve the target type from that
    // stamp instead of a by-name lookup. Struct element types are the common
    // table case; TYPE_SLICE is also accepted (e.g. `map[string][]int{"a": {1,
    // 2}}`) so it falls through to the "Named slice composite literal" block
    // below, the SAME machinery `type IntSlice []int; IntSlice{1, 2, 3}`
    // already uses — no new lowering path needed, just widening this gate.
    Type* named_type;
    if (lit->type_name == NULL) {
        named_type = expr->node_type;
        if (!named_type) {
            type_error(checker, expr->pos,
                       "elided composite literal '{...}' has no inferable type "
                       "in this context");
            return NULL;
        }
        if (named_type->kind != TYPE_STRUCT && named_type->kind != TYPE_SLICE) {
            type_error(checker, expr->pos,
                       "elided composite literal '{...}' requires a struct or "
                       "slice element type, got '%s'", type_to_string(named_type));
            return NULL;
        }
    } else if (lit->type_package) {
        // Task 11: `pkg.T{...}`. Resolve the pair exactly as the type
        // position `var x pkg.T` does (type_from_ast's AST_BASIC_TYPE arm),
        // so the unknown-package, unexported and value-member diagnostics
        // stay the same.
        BasicTypeNode qualified = {0};
        qualified.base.type = AST_BASIC_TYPE;
        qualified.base.pos = expr->pos;
        qualified.name = lit->type_name;
        qualified.package = lit->type_package;
        qualified.package_path = lit->package_path;
        named_type = type_from_ast(checker, (ASTNode*)&qualified);
        lit->package_path = qualified.package_path;
        if (!named_type) {
            return NULL;
        }
    } else {
        // Named types are registered in the variable scope by
        // type_check_type_decl (the Variable's type IS the named Type).
        Variable* named = type_checker_lookup_variable(checker, lit->type_name);
        if (!named || !named->type) {
            type_error(checker, expr->pos, "Unknown type '%s' in struct literal",
                       lit->type_name);
            return NULL;
        }
        if (!named->is_builtin) {
            type_error(checker, expr->pos, "'%s' is not a type", lit->type_name);
            return NULL;
        }
        named_type = named->type;
    }

    // For enum variant construction (e.g. `Circle{radius: 5}` where Circle is
    // a variant of enum Shape): resolve the variant and use its payload struct
    // for the field-checking block below. The returned/stamped type is the ENUM,
    // not the payload, so the literal is assignable to an enum-typed variable.
    // Codegen recovers the variant by searching node_type->data.enum_type.variants
    // for lit->type_name.
    Type* enum_type = NULL;
    if (named_type->kind == TYPE_ENUM) {
        EnumVariant* variant = NULL;
        for (size_t i = 0; i < named_type->data.enum_type.variant_count; i++) {
            if (strcmp(named_type->data.enum_type.variants[i].name, lit->type_name) == 0) {
                variant = &named_type->data.enum_type.variants[i];
                break;
            }
        }
        if (!variant) {
            type_error(checker, expr->pos, "'%s' is not a variant of enum '%s'",
                       lit->type_name, named_type->data.enum_type.name);
            return NULL;
        }
        // Redirect struct_type to the variant's payload so the existing
        // keyed/positional checking block runs against the payload fields.
        enum_type = named_type;
        named_type = variant->payload;
    }

    Type* struct_type = named_type;

    // Named slice composite literal: `type IntSlice []int; IntSlice{3, 1, 2}`
    // (or, Task 4, an ELIDED slice value — lit->type_name is NULL here, e.g.
    // `map[string][]int{"a": {1, 2}}` — reusing this same block; the error
    // messages below fall back to "(elided)" since there's no name to print).
    // Validates field_values as elements of the underlying element type and
    // stamps the named TYPE_SLICE as the expression's type. Codegen handles
    // lowering via the slice path (see codegen_generate_struct_lit).
    if (struct_type->kind == TYPE_SLICE) {
        // Keyed form (e.g. `IntSlice{x: 3}`) is invalid for slice types —
        // slices have no named fields.
        if (lit->is_keyed) {
            type_error(checker, expr->pos,
                       "cannot use keyed (field-name) elements with slice type '%s'",
                       lit->type_name ? lit->type_name : "(elided)");
            return NULL;
        }
        Type* want = struct_type->data.slice.element_type;
        if (!want) {
            type_error(checker, expr->pos,
                       "Named slice type '%s' missing element type",
                       lit->type_name ? lit->type_name : "(elided)");
            return NULL;
        }
        if (!check_slice_elements(checker, lit->field_values, want, expr->pos))
            return NULL;
        expr->node_type = struct_type;
        return struct_type;
    }

    if (struct_type->kind == TYPE_MAP) {
        return type_check_map_from_struct_literal(checker, expr);
    }

    // TODO(follow-up): a named array composite literal (`type A [2]int; A{1, 2}`)
    // falls through to this rejection.
    if (struct_type->kind != TYPE_STRUCT) {
        type_error(checker, expr->pos,
                   "'%s' is not a struct type, cannot use composite literal",
                   lit->type_name);
        return NULL;
    }

    size_t decl_count = struct_type->data.struct_type.field_count;
    StructField* fields = struct_type->data.struct_type.fields;

    if (lit->is_keyed) {
        size_t i = 0;
        for (ASTNode* v = lit->field_values; v; v = v->next, i++) {
            const char* name = lit->field_names[i];
            if (!name) {
                type_error(checker, v->pos,
                           "Cannot mix keyed and positional initializers in '%s' literal",
                           lit->type_name);
                return NULL;
            }
            StructField* field = NULL;
            for (size_t j = 0; j < decl_count; j++) {
                if (fields[j].name && strcmp(fields[j].name, name) == 0) {
                    field = &fields[j];
                    break;
                }
            }
            if (!field) {
                type_error(checker, v->pos, "Struct '%s' has no field '%s'",
                           lit->type_name, name);
                return NULL;
            }
            for (size_t j = 0; j < i; j++) {
                if (lit->field_names[j] && strcmp(lit->field_names[j], name) == 0) {
                    type_error(checker, v->pos,
                               "Duplicate field '%s' in '%s' literal",
                               name, lit->type_name);
                    return NULL;
                }
            }
            Type* vt = type_check_expression(checker, v);
            if (!vt) return NULL;
            // Task 3: adapt an untyped numeric-rooted value (literal or
            // rooted expression) to the field's declared type BEFORE the
            // compat check — see adapt_field_init_value's doc comment. A
            // NULL return means a range check rejected an out-of-range
            // literal (error already emitted).
            vt = adapt_field_init_value(checker, v, field->type, vt);
            if (!vt) return NULL;
            if (!check_field_value(checker, v, vt, name, field->type)) { return NULL; }
        }
    } else if (lit->field_count > 0) {
        if (lit->field_count != decl_count) {
            type_error(checker, expr->pos,
                       "Wrong number of initializers for '%s': got %zu, want %zu",
                       lit->type_name, lit->field_count, decl_count);
            return NULL;
        }
        size_t i = 0;
        for (ASTNode* v = lit->field_values; v; v = v->next, i++) {
            Type* vt = type_check_expression(checker, v);
            if (!vt) return NULL;
            // Task 3: same field-value adaptation as the keyed loop above.
            vt = adapt_field_init_value(checker, v, fields[i].type, vt);
            if (!vt) return NULL;
            if (!check_field_value(checker, v, vt, fields[i].name, fields[i].type)) { return NULL; }
        }
    }
    // Empty literal `Point{}` — all fields zero-valued, nothing to check.

    // For enum variants, stamp the ENUM type (not the payload) so the literal
    // is assignable to an enum-typed variable. Plain struct path is unchanged.
    Type* result_type = enum_type ? enum_type : struct_type;
    expr->node_type = result_type;
    return result_type;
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

// Go has no implicit conversion between two integer types, and type_compatible takes each
// pair. Without this check codegen converts the value: an int64 1000 arrives in an int8 as
// -24, and a uint8 200 in an int as -56.
int int_type_mismatch(TypeChecker* checker, ASTNode* value, const Type* type, Type* target) {
    if (!type || !target) { return 0; }
    if (target->kind == TYPE_NULLABLE) { target = target->data.nullable.base_type; }
    if (!type_is_integer(type) || !type_is_integer(target) || type->kind == target->kind) {
        return 0;
    }
    // `1 << n` and `k << n` take their type from the target (issue #582).
    int shift = untyped_const_adapt_shift(checker, value, target);
    if (shift == 0) { shift = untyped_const_adapt_named_shift(checker, value, target); }
    if (shift != 0) { return shift < 0 ? -1 : 0; }
    if (!untyped_const_is_int(checker, value)) { return 1; }
    return untyped_const_check_int_fits(checker, value, target) < 0 ? -1 : 0;
}

int value_assignable(TypeChecker* checker, ASTNode* value, const Type* type, Type* target) {
    const int mismatch = int_type_mismatch(checker, value, type, target);
    if (mismatch != 0) { return mismatch < 0 ? -1 : 0; }
    return type_compatible(type, target);
}

// The operands of `x op y` are two integers of different types, and no literal took the type
// of the other operand. Go refuses that. An untyped constant with a name or with a bitwise
// operator has no literal to retype: its value must fit, and codegen converts it. False
// after a message.
static bool agree_on_integer_type(TypeChecker* checker, ASTNode* left, ASTNode* right,
                                  Type** left_type, Type** right_type, Position pos) {
    const bool is_right_untyped = untyped_const_is_int(checker, right);
    const bool is_left_untyped = untyped_const_is_int(checker, left);
    if (is_left_untyped && is_right_untyped) {
        // The pair is an untyped constant too: the place that takes it judges its value.
        ASTNode* const pair[] = {left, right};
        *left_type = untyped_const_common_int(checker, pair, 2);
        *right_type = *left_type;
        return true;
    }
    if (is_right_untyped) {
        if (untyped_const_check_int_fits(checker, right, *left_type) < 0) { return false; }
        *right_type = *left_type;
        return true;
    }
    if (is_left_untyped) {
        if (untyped_const_check_int_fits(checker, left, *right_type) < 0) { return false; }
        *left_type = *right_type;
        return true;
    }
    type_error(checker, pos,
               "Invalid operation: mismatched types %s and %s (use an explicit conversion)",
               type_to_string(*left_type), type_to_string(*right_type));
    return false;
}

// Go rejects a CONSTANT negative shift count at compile time ("invalid
// negative shift count"); a runtime-value count panics instead (codegen's
// shneg guard). Returns 0 (and reports) iff the count folds to a constant
// that is negative when read as signed. Reading the folded uint64 as int64
// also catches counts >= 2^63 — Go rejects those too (as "shift count too
// large"); collapsing both onto this one diagnostic is deliberate v1 scope.
static int check_const_shift_count(TypeChecker* checker, ASTNode* count_expr,
                                   Position pos) {
    // `^z >> 63` for a `const z uint = 0` is 1, and the fold below reads it as -1.
    GooConstInt typed;
    if (goo_fold_typed_const_int(checker, count_expr, &typed) && typed.bits <= (uint64_t)INT64_MAX) {
        return 1;
    }
    uint64_t folded;
    if (goo_fold_const_int_ctx(checker, count_expr, &folded) &&
        (int64_t)folded < 0) {
        type_error(checker, pos, "invalid negative shift count: %lld",
                   (long long)(int64_t)folded);
        return 0;
    }
    return 1;
}

// `x op= e` also needs what `x op e` needs: an operator that the type of x has.
// `base_op` is TOKEN_UNKNOWN for a plain `=`, which has no such condition.
static bool check_compound_operator(TypeChecker* checker, TokenType base_op,
                                    Type* target_type, Type* value_type, Position pos) {
    switch (base_op) {
        case TOKEN_UNKNOWN:
            return true;
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
        case TOKEN_DIVIDE:
        case TOKEN_MODULO:
            return type_check_arithmetic_op(checker, target_type, value_type, base_op, pos) != NULL;
        default:
            return type_check_bitwise_op(checker, target_type, value_type, pos) != NULL;
    }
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

// CHANGE-TOGETHER (task 2, checker/codegen hygiene): this function is the
// SOLE place that computes a binary expression's result type, and it is the
// SOLE place that RECORDS it, on `expr->node_type`, at each of its two
// successful returns (the `_ = rhs` short-circuit just below, and the
// switch-based exit at the bottom). That establishes the invariant codegen
// now relies on: after a successful checker pass, every AST_BINARY_EXPR
// carries its result type in `node_type` — codegen (expression_codegen.c,
// codegen_generate_binary_expr) reads that recording instead of re-invoking
// this function mid-codegen. If a new successful-return path is ever added
// here, it MUST set `expr->node_type` before returning, or codegen's
// NULL-recording check trips a loud "compiler bug" error instead of a
// silent misdispatch. A failing return (NULL) is exempt — codegen never
// reaches a node the checker rejected.
Type* type_check_binary_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_BINARY_EXPR) return NULL;

    BinaryExprNode* binary = (BinaryExprNode*)expr;

    // Blank identifier `_` as a plain-assignment target (F1): `_ = rhs`
    // discards the value. The LHS `_` is not a real variable, so type-checking
    // it as an expression would wrongly report "Undefined variable '_'".
    // Skip the LHS lookup, type-check the RHS for its side effects/validity,
    // and yield the RHS type as the assignment's result.
    if (binary->operator == TOKEN_ASSIGN &&
        binary->left && binary->left->type == AST_IDENTIFIER &&
        strcmp(((IdentifierNode*)binary->left)->name, "_") == 0) {
        Type* rhs_type = type_check_expression(checker, binary->right);
        if (!rhs_type) return NULL;
        if (rhs_type->kind == TYPE_VOID) {
            type_error(checker, binary->right ? binary->right->pos : expr->pos, "used as value");
            return NULL;
        }
        expr->node_type = rhs_type;  // records — see the invariant comment above
        return rhs_type;
    }

    Type* left_type = type_check_expression(checker, binary->left);
    Type* right_type = type_check_expression(checker, binary->right);

    if (!left_type || !right_type) return NULL;

    // P2.8 T4.2 (cascade suppression): an operand bound to a previously
    // failed declaration (see register_declared_names_after_failure) must
    // not spawn a SECOND diagnostic here — propagate the poison silently,
    // before any operator-specific check below gets a chance to reject it
    // (e.g. "Arithmetic operation requires numeric operands"). Single choke
    // point: type_check_arithmetic_op has exactly one caller, right here, so
    // guarding this entry covers every binary operator uniformly.
    if (type_is_poison(left_type) || type_is_poison(right_type)) {
        Type* poison = type_is_poison(left_type) ? left_type : right_type;
        expr->node_type = poison;
        return poison;
    }

    if (left_type->kind == TYPE_VOID) {
        type_error(checker, binary->left ? binary->left->pos : expr->pos, "used as value");
        return NULL;
    }
    if (right_type->kind == TYPE_VOID) {
        type_error(checker, binary->right ? binary->right->pos : expr->pos, "used as value");
        return NULL;
    }

    // Narrow integer-literal adaptation for binary ops: if exactly one operand
    // is an untyped integer literal and the other is a differently-sized integer,
    // retype the literal to the other operand's type. LLVM binary ops
    // require both operands to share a type, and codegen emits a retyped
    // literal at that width (see codegen_generate_literal). This is what lets
    // `x + 1`, `x & m` compute in uint64 rather than mixing widths.
    //
    // A shift is not one of these ops: the count has a type of its own, and the
    // left side takes its type from the context of the shift (issue #582).
    const bool is_shift = binary->operator == TOKEN_LSHIFT || binary->operator == TOKEN_RSHIFT
                          || binary->operator == TOKEN_LSHIFT_ASSIGN || binary->operator == TOKEN_RSHIFT_ASSIGN;
    if (!is_shift && type_is_integer(left_type) && type_is_integer(right_type) &&
        left_type->kind != right_type->kind) {
        // An operand adapts if it is untyped-integer-constant-rooted: a bare int
        // literal, a shift through to one (`1<<32`), or an arithmetic binop
        // through to two (`(1+2)<<32`). for_float_context=0: this is an
        // all-integer context, so shifts and /,% are all safe to adapt (see
        // untyped_const_is_int_rooted's doc comment). Adapt it to the other, sized
        // operand's type so both compute at the same width — this is what
        // stops `1<<32` in `x >= 1<<32` from overflowing an int32 shift to 0.
        // Two untyped constants are not one of these: agree_on_integer_type gives the pair
        // its type, and the literal in `Number + 'b'` does not take the type of the constant.
        const bool is_pair = untyped_const_is_int(checker, binary->left) &&
                             untyped_const_is_int(checker, binary->right);
        const bool left_adaptable = !is_pair && untyped_const_is_int_rooted(checker, binary->left, 0);
        const bool right_adaptable = !is_pair && untyped_const_is_int_rooted(checker, binary->right, 0);
        if (right_adaptable && !left_adaptable) {
            if (!untyped_const_adapt_int(checker, binary->right, left_type, 0, 1)) return NULL;
            right_type = left_type;
        } else if (left_adaptable && !right_adaptable) {
            if (!untyped_const_adapt_int(checker, binary->left, right_type, 0, 1)) return NULL;
            left_type = right_type;
        }
    }
    // A plain assignment has its own check, with its own message.
    if (!is_shift && (binary->operator != TOKEN_ASSIGN) &&
        type_is_integer(left_type) && type_is_integer(right_type) &&
        (left_type->kind != right_type->kind) &&
        !agree_on_integer_type(checker, binary->left, binary->right, &left_type, &right_type, expr->pos)) {
        return NULL;
    }

    // An untyped constant that meets a float takes the type of the float: `g * 2.0`
    // and `g * k` with a float32 g are float32. Two untyped constants of different
    // kinds, as in `ki + 0.5`, are a float64 together. A constant shift count has a
    // type of its own, and `%` has no float form: its own check reports the mix.
    //
    // This runs BEFORE the type of the result is computed, so that the checker and
    // codegen agree on it. An int VARIABLE that meets a float stays as it is, and
    // the check below refuses the mix.
    const bool left_float = untyped_const_float_of_context(left_type) != NULL;
    const bool right_float = untyped_const_float_of_context(right_type) != NULL;
    if (!is_shift && binary->operator != TOKEN_MODULO && (left_float || right_float)) {
        const bool left_constant = untyped_const_is_for_float(checker, binary->left, left_type, right_type);
        const bool right_constant = untyped_const_is_for_float(checker, binary->right, right_type, left_type);
        if (left_constant && right_float && (!right_constant || type_is_integer(left_type))) {
            left_type = untyped_const_to_float(checker, binary->left, left_type, right_type);
        } else if (right_constant && left_float && (!left_constant || type_is_integer(right_type))) {
            right_type = untyped_const_to_float(checker, binary->right, right_type, left_type);
        }
        if (!left_type || !right_type) { return NULL; }
    }

    // Cross-kind mix that did NOT adapt above: an int VARIABLE or an int
    // constant with a type meets a float (`x + g`, `(k / 2) * g` with
    // `const k int = 5`). Go refuses it ("mismatched types"), and codegen has no
    // instruction for it (`mul i64 0, float %g`). type_check_arithmetic_op
    // reports none, and type_check_comparison_op reports a comparison. Only
    // arithmetic operators are gated here: assignment ops keep their own
    // type_check_assignment_op/type_compatible path (int->float assignment stays
    // permitted, codegen coerces), and bitwise/shift/logical ops already reject
    // non-integer/non-bool operands in their own checks.
    if ((type_is_integer(left_type) && type_is_float(right_type)) ||
        (type_is_float(left_type) && type_is_integer(right_type))) {
        switch (binary->operator) {
            case TOKEN_PLUS:
            case TOKEN_MINUS:
            case TOKEN_MULTIPLY:
            case TOKEN_DIVIDE:
            case TOKEN_MODULO:
                type_error(checker, expr->pos,
                          "Invalid operation: mismatched types %s and %s "
                          "(no implicit int/float conversion; use an explicit conversion)",
                          type_to_string(left_type), type_to_string(right_type));
                return NULL;
            default:
                break; // other operators keep their own checks below
        }
    }

    Type* result_type = NULL;
    
    switch (binary->operator) {
        // Arithmetic operators
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
            result_type = type_check_arithmetic_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
        case TOKEN_DIVIDE:
        case TOKEN_MODULO:
            if (untyped_const_is_zero(checker, binary->right)) {
                type_error(checker, expr->pos, "division by zero");
                return NULL;
            }
            result_type = type_check_arithmetic_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Comparison operators
        case TOKEN_EQ:
        case TOKEN_NE:
        case TOKEN_LT:
        case TOKEN_LE:
        case TOKEN_GT:
        case TOKEN_GE:
            result_type = type_check_comparison_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Logical operators
        case TOKEN_AND:
        case TOKEN_OR:
            result_type = type_check_logical_op(checker, left_type, right_type, binary->operator, expr->pos);
            break;
            
        // Bitwise operators
        case TOKEN_BIT_AND:
        case TOKEN_AND_NOT:   // &^  (bit-clear: a & ~b)
        case TOKEN_BIT_OR:
        case TOKEN_BIT_XOR:
            result_type = type_check_bitwise_op(checker, left_type, right_type, expr->pos);
            break;

        // Shift operators: same bitwise checks as above, plus a compile-time
        // reject on a constant-folded negative count (Go: "invalid negative
        // shift count") — scoped to ONLY these two cases, not the shared
        // bitwise body above, since `binary->right` means "shift count" here
        // but "ordinary RHS operand" for &/&^/|/^ (a negative-when-signed
        // fold there, e.g. an all-ones mask constant, is not a shift count
        // and must not be rejected as one).
        case TOKEN_LSHIFT:
        case TOKEN_RSHIFT:
            if (!check_const_shift_count(checker, binary->right, expr->pos)) {
                result_type = NULL;
                break;
            }
            result_type = type_check_bitwise_op(checker, left_type, right_type, expr->pos);
            break;
            
        // Assignment operators
        // Plain and compound assignment. A compound assign `x op= e` is checked
        // like `x = e` (target addressable, e compatible with the target's
        // type); codegen lowers it to `x = x op e`. The narrow literal
        // adaptation above already retyped an int literal RHS to the target.
        case TOKEN_ASSIGN:
        case TOKEN_PLUS_ASSIGN:
        case TOKEN_MINUS_ASSIGN:
        case TOKEN_MUL_ASSIGN:
        case TOKEN_DIV_ASSIGN:
        case TOKEN_MOD_ASSIGN:
        case TOKEN_AND_ASSIGN:
        case TOKEN_OR_ASSIGN:
        case TOKEN_XOR_ASSIGN:
        case TOKEN_LSHIFT_ASSIGN:
        case TOKEN_RSHIFT_ASSIGN:
        case TOKEN_AND_NOT_ASSIGN:
            if ((binary->operator == TOKEN_DIV_ASSIGN || binary->operator == TOKEN_MOD_ASSIGN) &&
                untyped_const_is_zero(checker, binary->right)) {
                type_error(checker, expr->pos, "division by zero");
                result_type = NULL;
                break;
            }
            if ((binary->operator == TOKEN_LSHIFT_ASSIGN || binary->operator == TOKEN_RSHIFT_ASSIGN) &&
                !check_const_shift_count(checker, binary->right, expr->pos)) {
                result_type = NULL;
                break;
            }
            // Arc 7 (n): const-IDENT-bearing constant RHS representability.
            // The pre-switch literal adaptation range-checks literal-rooted
            // RHS shapes (`v = 300` into int8 rejects there), but a const
            // identifier is not rooted, so `v = a` / `v = a + 100` /
            // `s.x = a` fell through to type_check_assignment_op, which took
            // each integer then, and codegen truncated the store. Judge the FOLDED
            // value against the assignment target via the shared core
            // (untyped_const_check_int_fits) — left_type is the field/element
            // type for selector/index targets, so those are covered by the
            // same call. Compound arithmetic assigns convert the constant
            // to the target's type first (Go semantics), so the same rule
            // applies; SHIFT-assigns are excluded — their RHS is a shift
            // COUNT (validated above), not a value converting to the
            // target's type. The rooted guard keeps literal shapes on the
            // pre-switch adapter's path (disjoint, bit-for-bit unchanged).
            if (binary->operator != TOKEN_LSHIFT_ASSIGN &&
                binary->operator != TOKEN_RSHIFT_ASSIGN &&
                !untyped_const_is_int_rooted(checker, binary->right, 0) &&
                untyped_const_check_int_fits(checker, binary->right, left_type) < 0) {
                result_type = NULL;
                break;
            }
            // The count of `x <<= n` has a type of its own, and it does not go into x.
            result_type = type_check_assignment_op(checker, binary->left, left_type,
                                                   (is_shift && type_is_integer(right_type)) ? left_type : right_type,
                                                   binary->right, expr->pos);
            if (result_type &&
                !check_compound_operator(checker, token_compound_base(binary->operator),
                                         left_type, right_type, expr->pos)) {
                result_type = NULL;
            }
            break;
            
        // Channel send operator
        case TOKEN_ARROW:  // ch <- value
            // Fix 2 (comptime-param functions are not first-class values):
            // `ch <- fill` transports fill's VALUE to a receiver with no
            // func_decl_node to check a later call against — the same alias
            // bypass as assignment. type_check_channel_send_op sees only
            // TYPES, so the expression-carrying gate lives here (the
            // select-statement send comm has its own sibling gate in
            // type_check_select_stmt).
            if (!reject_comptime_function_value(checker, binary->right, right_type,
                                                expr->pos, "sent on a channel")) {
                return NULL;
            }
            result_type = type_check_channel_send_op(checker, left_type, right_type, binary->right, expr->pos);
            break;
            
        default:
            type_error(checker, expr->pos, "Unknown binary operator");
            return NULL;
    }

    // Records — see the invariant comment at this function's top. This is
    // the exit every arithmetic/comparison/logical/bitwise/assignment/
    // channel-send case above falls through to (each sets `result_type` and
    // `break`s); `result_type` may legitimately be NULL here if the helper
    // it called already emitted a type_error, which correctly propagates as
    // an unset (NULL) node_type — codegen never reaches a rejected node.
    if (result_type) { result_type = untyped_const_settle_rune(checker, expr, result_type); }
    expr->node_type = result_type;
    return result_type;
}

Type* type_check_unary_expr(TypeChecker* checker, ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_UNARY_EXPR) return NULL;
    
    UnaryExprNode* unary = (UnaryExprNode*)expr;
    Type* operand_type = type_check_expression(checker, unary->operand);

    if (!operand_type) return NULL;

    // P2.8 FIX F1 (cascade-suppression completeness): an operand bound to a
    // previously failed declaration (see register_declared_names_after_
    // failure) must not spawn a SECOND diagnostic here — propagate the
    // poison silently, before any operator-specific check below gets a
    // chance to reject it (numeric, boolean, integer, dereference, ...).
    // Single choke point, mirroring type_check_binary_expr's guard: every
    // unary operator's operand check lives in the switch below, so guarding
    // this one entry covers all of them uniformly.
    if (type_is_poison(operand_type)) {
        expr->node_type = operand_type;
        return operand_type;
    }

    if (operand_type->kind == TYPE_VOID) {
        type_error(checker, unary->operand ? unary->operand->pos : expr->pos, "used as value");
        return NULL;
    }

    Type* result_type = NULL;

    switch (unary->operator) {
        case TOKEN_MINUS:
        case TOKEN_PLUS:
            if (!type_is_numeric(operand_type)) {
                type_error(checker, expr->pos, 
                          "Unary %s requires numeric type, got %s",
                          (unary->operator == TOKEN_MINUS) ? "-" : "+",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_NOT:
            if (operand_type->kind != TYPE_BOOL) {
                type_error(checker, expr->pos, 
                          "Logical not requires boolean type, got %s",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_BIT_NOT:   // ~x
        case TOKEN_BIT_XOR:   // ^x  (Go bitwise complement; same token as binary XOR)
            if (!type_is_integer(operand_type)) {
                type_error(checker, expr->pos,
                          "Bitwise not requires integer type, got %s",
                          type_to_string(operand_type));
                return NULL;
            }
            result_type = operand_type;
            break;
            
        case TOKEN_BIT_AND:  // & - take reference/borrow
            // Go semantics: map values are not addressable — &m[k] is illegal.
            // (The runtime slot may hold a heap box, but exposing it would
            // alias storage that overwrite replaces silently.) operand_type
            // above is the map's VALUE type (int, P, ...); re-derive the
            // INDEX EXPRESSION's base type via its already-stamped node_type
            // (type_check_expression on unary->operand, above, recursed into
            // ix->expr and stamped it) to see whether the base is a map.
            if (unary->operand->type == AST_INDEX_EXPR) {
                IndexExprNode* ix = (IndexExprNode*)unary->operand;
                if (ix->expr && ix->expr->node_type && ix->expr->node_type->kind == TYPE_MAP) {
                    type_error(checker, expr->pos,
                              "cannot take the address of a map value "
                              "(map values are not addressable)");
                    return NULL;
                }
            }
            // Go allows & on any composite literal; Goo supports only the
            // struct case (heap-allocated by codegen). Reject the other
            // literal kinds here with a specific error — without this they
            // pass typecheck (this arm makes a pointer to ANY operand) and die in
            // codegen with the unhelpful "Cannot take address of non-lvalue".
            if (unary->operand->type == AST_SLICE_EXPR ||
                unary->operand->type == AST_ARRAY_LITERAL ||
                unary->operand->type == AST_PAREN_EXPR) {
                // AST_PAREN_EXPR is the map-literal tag (grouping parens
                // parse as identity and never produce a node — ast.h:638).
                const char* kind = unary->operand->type == AST_SLICE_EXPR ? "slice"
                                 : unary->operand->type == AST_ARRAY_LITERAL ? "array"
                                 : "map";
                type_error(checker, expr->pos,
                          "cannot take the address of a %s literal (only struct literals are supported)",
                          kind);
                return NULL;
            }
            if (unary->operand->type == AST_STRUCT_LITERAL &&
                operand_type->kind != TYPE_STRUCT) {
                // A named-slice/array composite literal parses as
                // AST_STRUCT_LITERAL and resolves to its underlying kind —
                // it must not reach the struct-only codegen path.
                // type_to_string can hand back a NULL name for unnamed
                // types (e.g. an enum-variant literal) — %s on NULL is UB.
                const char* tn = type_to_string(operand_type);
                type_error(checker, expr->pos,
                          "cannot take the address of a %s composite literal (only struct literals are supported)",
                          tn ? tn : "non-struct");
                return NULL;
            }
            // Check if we can borrow this value
            if (unary->operand->type == AST_IDENTIFIER) {
                IdentifierNode* ident = (IdentifierNode*)unary->operand;
                Variable* var = type_checker_lookup_variable(checker, ident->name);
                if (var) {
                    // Check if variable is moved
                    if (var->is_moved) {
                        type_error(checker, expr->pos,
                                  "Cannot borrow moved variable '%s'", ident->name);
                        return NULL;
                    }
                    // Mark as borrowed
                    var->is_borrowed = 1;
                    var->borrow_count++;
                }
            }
            // Address-of yields a pointer. (A borrow/reference type has no LLVM
            // mapping and the codegen + deref paths reason in TYPE_POINTER, so
            // produce a pointer here to keep typecheck and codegen in agreement.)
            result_type = type_pointer(operand_type);
            break;
            
        case TOKEN_MULTIPLY:  // * - dereference
            if (operand_type->kind == TYPE_POINTER) {
                result_type = operand_type->data.pointer.pointee_type;
            } else if (operand_type->kind == TYPE_REFERENCE) {
                result_type = operand_type->data.reference.referenced_type;
            } else {
                type_error(checker, expr->pos,
                          "Cannot dereference non-pointer/reference type %s",
                          type_to_string(operand_type));
                return NULL;
            }
            break;
            
        case TOKEN_ARROW:  // <-ch (channel receive)
            result_type = type_check_channel_receive_op(checker, operand_type, expr->pos);
            break;
            
        default:
            type_error(checker, expr->pos, "Unknown unary operator");
            return NULL;
    }

    if (result_type) { result_type = untyped_const_settle_rune(checker, expr, result_type); }
    expr->node_type = result_type;
    return result_type;
}

Type* type_check_make_chan_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!checker || !call || !call->args) {
        type_error(checker, expr->pos, "make_chan requires type and capacity arguments");
        return NULL;
    }

    // First argument should be a type
    ASTNode* type_arg = call->args;
    Type* element_type = type_from_ast(checker, type_arg);
    if (!element_type) {
        type_error(checker, type_arg->pos, "Invalid type in make_chan");
        return NULL;
    }

    // Second argument is the channel capacity, and is optional as of M8:
    // make_chan(T) and make_chan(T, 0) both produce an unbuffered (rendezvous)
    // channel where send blocks until a receiver takes the value. A positive
    // capacity produces a buffered channel.
    if (type_arg->next) {
        Type* capacity_type = type_check_expression(checker, type_arg->next);
        if (!capacity_type || !type_is_integer(capacity_type)) {
            type_error(checker, type_arg->next->pos, "Channel capacity must be an integer");
            return NULL;
        }
    }

    // Create and return channel type
    Type* chan_type = type_channel(element_type, CHAN_PATTERN_BASIC);
    expr->node_type = chan_type;
    return chan_type;
}

// Builtin numeric/char type-conversion target (F2). Returns the named
// builtin Type for a conversion `T(x)`, or NULL if `name` is not a
// *supported* conversion type. Mirrors the type-name table in
// type_from_ast() but scoped to the numeric kinds a value conversion can
// produce. `string`/`bool` are deliberately NOT here — string conversions
// need byte/rune lowering (deferred) and bool has no numeric conversion in
// Go — but they ARE recognized as conversion *names* (see
// name_is_builtin_conv_name) so the call gate can reject them with a clean
// conversion-specific diagnostic instead of letting them fall through to
// ordinary identifier resolution (a misleading "Undefined variable 'string'"
// plus a follow-on cascade).
static Type* builtin_conversion_target(const TypeChecker* checker, const char* name) {
    if (!name) return NULL;
    if (strcmp(name, "int") == 0)     return type_checker_get_builtin(checker, TYPE_INT64);
    if (strcmp(name, "int8") == 0)    return type_checker_get_builtin(checker, TYPE_INT8);
    if (strcmp(name, "int16") == 0)   return type_checker_get_builtin(checker, TYPE_INT16);
    if (strcmp(name, "int32") == 0)   return type_checker_get_builtin(checker, TYPE_INT32);
    if (strcmp(name, "rune") == 0)    return type_checker_get_builtin(checker, TYPE_INT32); // Go: rune = int32
    if (strcmp(name, "int64") == 0)   return type_checker_get_builtin(checker, TYPE_INT64);
    if (strcmp(name, "uint") == 0)    return type_checker_get_builtin(checker, TYPE_UINT64);
    if (strcmp(name, "uint8") == 0)   return type_checker_get_builtin(checker, TYPE_UINT8);
    if (strcmp(name, "uint16") == 0)  return type_checker_get_builtin(checker, TYPE_UINT16);
    if (strcmp(name, "uint32") == 0)  return type_checker_get_builtin(checker, TYPE_UINT32);
    if (strcmp(name, "uint64") == 0)  return type_checker_get_builtin(checker, TYPE_UINT64);
    if (strcmp(name, "byte") == 0)    return type_checker_get_builtin(checker, TYPE_UINT8);
    if (strcmp(name, "float32") == 0) return type_checker_get_builtin(checker, TYPE_FLOAT32);
    if (strcmp(name, "float64") == 0) return type_checker_get_builtin(checker, TYPE_FLOAT64);
    return NULL;
}

// Is `name` a builtin type-conversion name `T(x)` recognizes (F2)? This is the
// FULL recognized set the plan (F2 Step 3) lists — the numeric kinds plus
// `string`/`bool`. It is a superset of builtin_conversion_target(): numeric
// names produce a value conversion; `string`/`bool` are recognized only so the
// call gate rejects them cleanly (unsupported in v1) rather than mis-resolving
// them as undefined variables. Used solely to route a call onto the conversion
// gate; the gate then asks builtin_conversion_target() what to actually do.
static int name_is_builtin_conv_name(const char* name) {
    if (!name) return 0;
    static const char* names[] = {
        "int", "int8", "int16", "int32", "int64",
        "uint", "uint8", "uint16", "uint32", "uint64",
        "byte", "rune", "float32", "float64", "string", "bool",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i]) == 0) return 1;
    }
    return 0;
}

// Shared accept rule for append(dst, s...) and copy(dst, src): src_t is
// assignable into dst_t (a SLICE type, verified by the caller) when it's a
// slice with an identical (not merely compatible) element type, or — when
// dst's element is byte — a string.
static int slice_or_string_assignable(Type* src_t, Type* dst_t) {
    int byte_dst = dst_t->data.slice.element_type->kind == TYPE_UINT8; // byte kind (Task 2)
    return (src_t->kind == TYPE_SLICE &&
            type_equals(src_t->data.slice.element_type,
                        dst_t->data.slice.element_type))
           || (byte_dst && src_t->kind == TYPE_STRING);
}

// Function generics Task 6: fully handles a call whose callee is a generic
// Variable (callee_var->is_generic), replacing the ordinary fixed-arity path
// in type_check_call_expr below for this call entirely — arity is checked
// against the generic signature's own param_count, every argument is
// type-checked here, and the substituted return type becomes the call's
// node_type. Callers must `return` this function's result directly rather
// than falling through, since the normal signature/param_types check
// has no notion of TYPE_PARAM.
//
// Inference walks each (declared param type, checked arg type) pair through
// unify_types, which structurally matches the (possibly TYPE_PARAM-bearing)
// param against the concrete arg and writes newly-inferred bindings — Tier A
// scope only recurses through TYPE_SLICE/TYPE_POINTER/TYPE_FUNCTION (see its
// doc comment in types.c). A bare TYPE_PARAM parameter already bound to a
// DIFFERENT concrete type is unify_types' most common failure mode, so it is
// special-cased here (pre-checking bindings[idx] before calling unify_types)
// to produce a "conflicting types" diagnostic naming both types, rather than
// unify_types' generic 0 return folding into the same message as an
// unrelated structural mismatch (e.g. []int against *int).
// Tier B: find the bound (constraint interface) for type-param index `idx` by
// locating a TYPE_PARAM with that index anywhere in a generic signature's
// param types. Every type param appears in a parameter (Tier A invariant), so
// this finds it. Returns the constraint Type* (a TYPE_INTERFACE), or NULL.
static Type* generic_param_constraint(Type* t, int idx) {
    if (!t) return NULL;
    switch (t->kind) {
        case TYPE_PARAM:
            return t->data.type_param.index == idx ? t->data.type_param.constraint : NULL;
        case TYPE_SLICE:   return generic_param_constraint(t->data.slice.element_type, idx);
        case TYPE_POINTER: return generic_param_constraint(t->data.pointer.pointee_type, idx);
        case TYPE_FUNCTION: {
            for (size_t i = 0; i < t->data.function.param_count; i++) {
                Type* c = generic_param_constraint(t->data.function.param_types[i], idx);
                if (c) return c;
            }
            return generic_param_constraint(t->data.function.return_type, idx);
        }
        default: return NULL;
    }
}

// Comptime value params Task 2: the VarDeclNode at parameter position `idx`
// in a FuncDeclNode's parameter list (skipping any non-VarDeclNode entries —
// none are expected today, but declare_function_signature's own param_types
// build loop applies the same guard). idx is 0-based over parameters only,
// matching func_type->data.function.param_types[idx] indexing. Returns NULL
// past the end of the list (e.g. a trailing variadic-packed argument beyond
// the fixed prefix, which has no per-argument VarDeclNode of its own).
//
// Moved above type_check_generic_call (sub-project 2): the generic-call loop
// now needs this same lookup to detect a comptime position, so it must be
// defined before its first use rather than only before the non-generic
// argument check further down.
static VarDeclNode* func_decl_param_at(FuncDeclNode* fd, size_t idx) {
    if (!fd) return NULL;
    size_t i = 0;
    for (ASTNode* p = fd->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) continue;
        if (i == idx) return (VarDeclNode*)p;
        i++;
    }
    return NULL;
}

// Comptime value params Task 3 (sub-project 2: shared across
// capture_comptime_argument AND type_check_generic_call's
// generic loop — the "3rd near-copy avoided" the composition map calls out).
// Validates that `arg` is a compile-time-constant int via the same two-tier
// fold (goo_fold_const_int_ctx, then the comptime engine) sub-project 1
// established, and appends the resolved value to call->comptime_value_args,
// growing by one. `param_vd` is the comptime parameter's own VarDeclNode
// (used only for its name, in diagnostics). Preconditions the CALLER must
// establish before invoking this (not re-checked here): this is the first check
// of `call`'s CallExprNode, and param_vd->is_comptime_param is set —
// this helper trusts both and unconditionally attempts the capture.
//
// Returns 1 with the value appended on success. On failure it emits the
// diagnostic itself AND resets call->comptime_value_args/_arg_count to the
// clean (NULL,0) state (matching the entry-reset every re-visit would
// otherwise perform, without waiting for one) before returning 0 — every
// caller must treat 0 as "a type error was already reported; propagate
// NULL/failure up the stack without emitting a second diagnostic."
static int type_check_capture_comptime_arg(TypeChecker* checker,
                                            CallExprNode* call, ASTNode* arg,
                                            VarDeclNode* param_vd) {
    // Tier 1 — the checker-aware const folder, which resolves scope-
    // registered constants (`const K = 3`, package-level consts, `comptime
    // const M int = 2+2`) via each Variable's cached const_int_value; the
    // comptime ENGINE alone (tier 2) has no view of checker-scope constants.
    // Guarded by goo_expr_references_comptime_param: inside a comptime
    // template body the folder would resolve the enclosing comptime PARAM to
    // its placeholder — such an argument skips the fold and falls to the
    // engine, which rejects it (transitive comptime forwarding is a
    // documented restriction).
    // Tier 2 — the comptime engine, for everything the folder doesn't handle
    // (e.g. comptime block results). A runtime variable fails both tiers ->
    // clean rejection.
    int64_t comptime_arg_value = 0;
    int resolved = 0;
    uint64_t folded = 0;
    if (!goo_expr_references_comptime_param(checker, arg) &&
        goo_fold_const_int_ctx(checker, arg, &folded)) {
        comptime_arg_value = (int64_t)folded;
        resolved = 1;
    }
    if (!resolved) {
        ComptimeContext* raw_ctx = checker->comptime_type_ctx
            ? checker->comptime_type_ctx->comptime_ctx : NULL;
        if (raw_ctx) { comptime_context_reset_steps(raw_ctx); }
        ComptimeResult* res = raw_ctx
            ? comptime_eval_expression(raw_ctx, arg) : NULL;
        int ok = res && res->value && !res->error &&
                 res->value->type == COMPTIME_VALUE_INT;
        if (!ok) {
            if (res) comptime_result_free(res);
            type_error(checker, arg->pos,
                "argument to comptime parameter '%s' must be a compile-time constant",
                param_vd->names[0]);
            // Error-path hygiene: drop any values captured for EARLIER
            // comptime args of this same failing call so the node leaves
            // this function in the clean (NULL,0) state at the point of
            // failure (the entry-gate free would also catch it on a
            // re-visit; this just doesn't wait for one).
            free(call->comptime_value_args);
            call->comptime_value_args = NULL;
            call->comptime_value_arg_count = 0;
            return 0;
        }
        comptime_arg_value = res->value->int_value;
        comptime_result_free(res);
    }
    // Capture the resolved int for the monomorphizer, in parameter order
    // (ast.h's field doc comment) — a compact grow-by-one.
    int64_t* grown = realloc(call->comptime_value_args,
        (call->comptime_value_arg_count + 1) * sizeof(int64_t));
    if (!grown) {
        type_error(checker, arg->pos,
            "out of memory recording comptime argument '%s'",
            param_vd->names[0]);
        // Error-path hygiene: same clean-state teardown as the rejection
        // path above (realloc failure leaves the old allocation valid —
        // free it, don't leak it).
        free(call->comptime_value_args);
        call->comptime_value_args = NULL;
        call->comptime_value_arg_count = 0;
        return 0;
    }
    call->comptime_value_args = grown;
    call->comptime_value_args[call->comptime_value_arg_count++] = comptime_arg_value;
    return 1;
}

// Give the untyped integer constant `a` the type of its type parameter `param`. False after
// a message.
static bool take_bound_type(TypeChecker* checker, ASTNode* a, const Type* param, Type* bound, Position pos) {
    const int taken = untyped_const_take_int(checker, a, bound);
    if (taken != 0) { return taken > 0; }
    const Type* type = untyped_const_to_float(checker, a, a->node_type, bound);
    if (!type) { return false; }
    if (!type_equals(bound, type)) {
        type_error(checker, pos,
                   "cannot infer %s: conflicting types %s and %s",
                   param->data.type_param.name ? param->data.type_param.name : "type parameter",
                   type_to_string(bound), type_to_string(type));
        return false;
    }
    return true;
}

// The arguments that are untyped integer constants, after the other arguments. They take the
// type that another argument gave the type parameter. If there is none, they give it their
// common type: T is a rune in `f(1, 'a')`. False after a message.
static bool bind_untyped_arguments(TypeChecker* checker, const CallExprNode* call, const Type* signature,
                                   Type** bindings, size_t binding_count, Position pos) {
    ASTNode** constants = xmalloc((signature->data.function.param_count + (size_t)1) * sizeof(ASTNode*));
    bool ok = true;
    for (size_t t = 0; ok && t < binding_count; t++) {
        const Type* param = NULL;
        size_t count = 0;
        size_t k = 0;
        for (ASTNode* a = call->args; a; a = a->next) {
            const Type* declared = signature->data.function.param_types[k];
            k++;
            if (declared && declared->kind == TYPE_PARAM && (size_t)declared->data.type_param.index == t &&
                untyped_const_is_int(checker, a)) {
                param = declared;
                constants[count++] = a;
            }
        }
        if (count > 0 && !bindings[t]) { bindings[t] = untyped_const_common_int(checker, constants, count); }
        for (size_t i = 0; ok && i < count; i++) {
            ok = take_bound_type(checker, constants[i], param, bindings[t], pos);
        }
    }
    free(constants);
    return ok;
}

// Task C (explicit generic instantiation, f[T](...)): shared core behind
// BOTH type_check_generic_call (inference-only, `f(7, 8)`) and
// type_check_generic_call_explicit (`f[int](7, 8)`) below. `preseeded_
// bindings`, when non-NULL, is a caller-allocated `n`-slot array with one or
// more slots already bound (explicit instantiation's single type argument)
// — this function takes OWNERSHIP of it exactly as it already owns a
// freshly calloc'd array on the inference-only path (frees it on every
// error return, hands it off to call->type_args on success). Passing NULL
// reproduces type_check_generic_call's pre-Task-C behavior byte-for-byte.
static Type* type_check_generic_call_core(TypeChecker* checker, ASTNode* expr,
                                           CallExprNode* call, Variable* callee_var,
                                           const char* callee_name,
                                           Type** preseeded_bindings) {
    // Comptime+generic composition (sub-project 2): honor the same
    // first-visit contract type_check_call_expr enforces before dispatching
    // here (its own reset_comptime_capture, before the callee-kind
    // dispatch that forwards to this function) — codegen re-invokes
    // type_check_call_expr on the same CallExprNode (call_codegen.c), which
    // re-dispatches here for a generic callee every time. The caller's own
    // entry-reset already runs before every dispatch into this function (so
    // call->comptime_value_args is already (NULL,0) by the time a true
    // first visit reaches here), but recomputing the flag locally keeps the
    // per-arg capture loop below self-contained: it gates the capture
    // helper call directly on this function's own local reasoning rather
    // than trusting a value computed two stack frames away.
    int comptime_first_check = (expr->node_type == NULL);
    if (comptime_first_check) {
        free(call->comptime_value_args);
        call->comptime_value_args = NULL;
        call->comptime_value_arg_count = 0;
    }

    Type* gsig = callee_var->type;
    if (!gsig || gsig->kind != TYPE_FUNCTION) {
        type_error(checker, expr->pos,
                   "%s is marked generic but has no function signature",
                   callee_name);
        // Fix round (T-C review, Finding 1): ownership of preseeded_bindings
        // (the explicit-instantiation caller's calloc'd array — see the
        // function's own doc comment) doesn't transfer to the local
        // `bindings` variable until below; an early return before that point
        // must free the caller's array itself or it leaks (e.g.
        // `first[int](1)` with a defensive-only trip of this branch).
        free(preseeded_bindings);
        return NULL;
    }
    size_t n = callee_var->type_param_count;
    size_t pc = gsig->data.function.param_count;

    size_t argc = 0;
    for (ASTNode* a = call->args; a; a = a->next) argc++;

    if (argc != pc) {
        type_error(checker, expr->pos,
                   "wrong number of arguments to %s: expected %zu, got %zu",
                   callee_name, pc, argc);
        // Fix round (T-C review, Finding 1): same pre-ownership leak as
        // above — this is the ordinarily-reachable trip, e.g.
        // `first[int](1)` where first expects 2 args.
        free(preseeded_bindings);
        return NULL;
    }

    // Task C: an explicit-instantiation caller already allocated `bindings`
    // with the bracketed type argument bound in (see the doc comment above)
    // — reuse it instead of calloc'ing a fresh all-NULL array. `explicit_
    // inst` also gates the widening-adaptation step in the per-argument
    // loop below: it must fire ONLY for a binding that came from an
    // explicit type argument, never for one an earlier argument's own
    // checked type already inferred (see that step's doc comment for why).
    int explicit_inst = (preseeded_bindings != NULL);
    Type** bindings = explicit_inst ? preseeded_bindings
                                     : calloc(n ? n : 1, sizeof(Type*));
    if (!bindings) return NULL;

    size_t k = 0;
    for (ASTNode* a = call->args; a; a = a->next, k++) {
        Type* at = type_check_expression(checker, a);
        if (!at) { free(bindings); return NULL; }

        // Fix 2 (comptime-param functions are not first-class values): a
        // generic call bypasses check_call_arguments entirely
        // (this function is its replacement for generic callees), so it needs
        // its own copy of that gate — `Apply(fill, 5)` into
        // `func Apply[T any](f func(int, int) int, x T)` captured fill's
        // VALUE into a func-typed parameter with zero diagnostics.
        if (!reject_comptime_function_value(checker, a, at, a->pos,
                                            "passed as an argument")) {
            free(bindings);
            return NULL;
        }

        Type* pt = gsig->data.function.param_types[k];

        // Comptime+generic composition (sub-project 2): a position whose
        // declared param is_comptime_param never binds a type parameter —
        // the declaration wall in declare_function_signature (`comptime n T`
        // rejected) guarantees `pt` here is always a plain concrete type for
        // a comptime position, never a bare/contained TYPE_PARAM. It
        // validates as that concrete type and captures its value via the
        // same helper capture_comptime_argument uses
        // (type_check_capture_comptime_arg), then is EXCLUDED from
        // unify_types entirely — unify_types would otherwise fall to its
        // `type_equals` default-case comparison of `pt` against `at` (the
        // argument's own static type, e.g. an untyped-literal's default
        // width), and a spurious kind/width mismatch there would surface as
        // "cannot infer type arguments", the wrong diagnostic for this
        // position; the capture helper's own "must be a compile-time
        // constant" is the correct rejection here instead. Gated on
        // comptime_first_check exactly like the non-generic check: a
        // codegen-phase re-invocation must not re-capture (or re-evaluate,
        // which can even false-fail against defer's rewritten argument
        // nodes) values already captured on the first pass.
        VarDeclNode* param_vd = (callee_var->func_decl_node &&
                callee_var->func_decl_node->type == AST_FUNC_DECL)
            ? func_decl_param_at((FuncDeclNode*)callee_var->func_decl_node, k)
            : NULL;
        if (param_vd && param_vd->is_comptime_param) {
            if (comptime_first_check &&
                !type_check_capture_comptime_arg(checker, call, a, param_vd)) {
                free(bindings);
                return NULL;
            }
            continue;
        }

        // Fix round 7 (I-r6): a comptime-length array VALUE meeting the
        // generic axis. Two cases, split by whether this parameter position
        // binds a type parameter:
        // - BINDS one (`Id(a)` with a: [n]int into `x T`, or any pt shape
        //   containing a TYPE_PARAM): reject at template time. The generic
        //   instance would otherwise be stamped against the TEMPLATE's
        //   placeholder-length Type (the recorded binding) while the call
        //   site passes the instance-real array — the mismatch failed
        //   closed, but only at the LLVM verifier ("Call parameter type
        //   does not match function signature"), violating the
        //   clean-diagnostics bar. Per-value re-binding of generic
        //   instances is the composition follow-up (design doc,
        //   Scope/YAGNI).
        // - CONCRETE array position (`g(1, a)` into `arr [4]int`): the
        //   wave-6 length deferral applies — element types must match now,
        //   unify is skipped (it compares the placeholder length), and the
        //   call codegen's argument loop enforces the instance-real length
        //   (instance-named rejection on a genuine mismatch).
        if (goo_type_contains_comptime_array(at)) {
            if (type_contains_type_param(pt)) {
                type_error(checker, a->pos,
                    "comptime-length array cannot bind a generic type parameter (not yet supported)");
                free(bindings);
                return NULL;
            }
            if (pt && pt->kind == TYPE_ARRAY && at->kind == TYPE_ARRAY &&
                type_equals(pt->data.array.element_type,
                            at->data.array.element_type)) {
                continue; // length deferred to instance time (call codegen)
            }
        }

        // A channel converts to one with a single direction here too, as in an
        // assignment. All directions have the same representation, so the code
        // generation passes the value as it is.
        if (pt && (pt->kind == TYPE_CHANNEL) && (at->kind == TYPE_CHANNEL) &&
            !type_contains_type_param(pt) && type_compatible(at, pt)) {
            continue;
        }

        at = untyped_const_to_float(checker, a, at, pt);
        if (!at) {
            free(bindings);
            return NULL;
        }

        // An argument with a type binds T first, also when it comes later: bind_untyped_arguments.
        if (pt && pt->kind == TYPE_PARAM && untyped_const_is_int(checker, a)) { continue; }

        if (pt && pt->kind == TYPE_PARAM) {
            int idx = pt->data.type_param.index;
            // `f[float32](7.5)` binds T before this loop, and the literal has its default
            // type, so it takes the type of T here. A variable or the result of a call does
            // not, and the check below refuses it (`f[int]("hello")`).
            if (explicit_inst && idx >= 0 && (size_t)idx < n && bindings[idx] &&
                !type_equals(bindings[idx], at)) {
                at = untyped_const_to_float(checker, a, at, bindings[idx]);
                if (!at) {
                    free(bindings);
                    return NULL;
                }
            }
            if (idx >= 0 && (size_t)idx < n && bindings[idx] &&
                !type_equals(bindings[idx], at)) {
                type_error(checker, expr->pos,
                           "cannot infer %s: conflicting types %s and %s",
                           pt->data.type_param.name ? pt->data.type_param.name : "type parameter",
                           type_to_string(bindings[idx]), type_to_string(at));
                free(bindings);
                return NULL;
            }
        }
        if (!unify_types(pt, at, bindings, n)) {
            type_error(checker, expr->pos,
                       "cannot infer type arguments for %s: argument %zu (%s) does not match",
                       callee_name, k + 1, type_to_string(at));
            free(bindings);
            return NULL;
        }
    }

    if (!bind_untyped_arguments(checker, call, gsig, bindings, n, expr->pos)) {
        free(bindings);
        return NULL;
    }

    for (size_t i = 0; i < n; i++) {
        if (!bindings[i]) {
            type_error(checker, expr->pos,
                       "cannot infer type parameter %zu of %s", i, callee_name);
            free(bindings);
            return NULL;
        }
    }

    // Tier B: enforce interface-constraint bounds — each inferred concrete type
    // must satisfy its type param's bound. `any` / 0-method bounds are
    // satisfied by everything, so skip them.
    for (size_t i = 0; i < n; i++) {
        Type* bound = NULL;
        for (size_t p = 0; p < pc && !bound; p++)
            bound = generic_param_constraint(gsig->data.function.param_types[p], (int)i);
        if (bound && bound->kind == TYPE_INTERFACE &&
            bound->data.interface.method_count > 0) {
            if (bindings[i] && bindings[i]->kind == TYPE_PARAM) {
                // Transitive case: the inferred binding is itself an
                // abstract type parameter (e.g. calling Inner(x) from
                // inside Outer's body, where x : Outer's own T). Check that
                // T's own constraint structurally covers `bound` instead of
                // running the concrete-only type_interface_satisfied,
                // which would always report "missing" against an abstract
                // receiver name.
                Type* have = bindings[i]->data.type_param.constraint;
                if (type_interface_missing(have, bound)) {
                    const char* pname = bindings[i]->data.type_param.name;
                    const char* hname = (have && have->kind == TYPE_INTERFACE &&
                                          have->data.interface.name)
                                             ? have->data.interface.name : "any";
                    type_error(checker, expr->pos,
                        "type parameter %s (constraint %s) does not satisfy %s",
                        pname ? pname : "T", hname,
                        bound->data.interface.name ? bound->data.interface.name : "interface");
                    free(bindings);
                    return NULL;
                }
            } else {
                const char* method = NULL; const char* reason = NULL;
                if (!type_interface_satisfied(checker, bound, bindings[i], &method, &reason)) {
                    // Fix 2: the "comptime" sentinel gets the dedicated
                    // one-place diagnostic — see
                    // report_comptime_method_not_satisfied's doc comment
                    // (every type_interface_satisfied caller does this).
                    if (reason && strcmp(reason, "comptime") == 0) {
                        report_comptime_method_not_satisfied(checker, expr->pos, method);
                        free(bindings);
                        return NULL;
                    }
                    const char* cn = type_receiver_name(bindings[i]);
                    type_error(checker, expr->pos,
                        "%s does not implement %s (%s method %s)",
                        cn ? cn : type_to_string(bindings[i]),
                        bound->data.interface.name ? bound->data.interface.name : "interface",
                        reason ? reason : "missing", method ? method : "?");
                    free(bindings);
                    return NULL;
                }
            }
        }
    }

    // Record the instantiation for the monomorphizer (Task 9). The recorder
    // gets its OWN copy of the bindings array rather than aliasing the one
    // handed to call->type_args below — the checker's instantiation list
    // (freed by type_checker_free) and this call node (freed by
    // ast_node_free) each then own an independent allocation, so neither
    // teardown path has to reason about which runs first or double-frees a
    // shared pointer.
    Type** rec_args = n ? malloc(n * sizeof(Type*)) : NULL;
    if (n && !rec_args) { free(bindings); return NULL; }
    if (rec_args) memcpy(rec_args, bindings, n * sizeof(Type*));

    // Comptime+generic composition (sub-project 2): copy this call's
    // captured comptime values (0/NULL for a generic-only function — the
    // per-arg loop above only grows call->comptime_value_arg_count for a
    // genuinely comptime position) into the same independent-copy
    // discipline rec_args uses just above, so the seed's second payload is
    // torn down by type_checker_free without ever aliasing back to this
    // CallExprNode's own comptime_value_args (ast_node_free's teardown).
    // Correct on a re-invocation too: call->comptime_value_args retains the
    // FIRST pass's captured values across a codegen re-check (the capture
    // loop above only re-runs the helper when comptime_first_check holds),
    // so this copy reads the right data whether this is a first visit or a
    // re-visit — matching call->type_args/bindings' own unconditional
    // rebuild-every-call pattern just above.
    int64_t* rec_comptime = call->comptime_value_arg_count
        ? malloc(call->comptime_value_arg_count * sizeof(int64_t)) : NULL;
    if (call->comptime_value_arg_count && !rec_comptime) {
        free(bindings);
        free(rec_args);
        return NULL;
    }
    if (rec_comptime) {
        memcpy(rec_comptime, call->comptime_value_args,
               call->comptime_value_arg_count * sizeof(int64_t));
    }
    type_check_record_instantiation(checker, callee_var, rec_args, n,
                                     rec_comptime, call->comptime_value_arg_count,
                                     expr);

    call->type_args = bindings;
    call->type_arg_count = n;

    Type* result = type_substitute(gsig->data.function.return_type, bindings, n);
    expr->node_type = result;
    return result;
}

// Function generics Task 6 (unchanged wrapper — see the shared-core doc
// comment above): ordinary inference-only call site, `f(7, 8)`. No
// pre-seeded bindings; every type parameter is inferred from the arguments.
static Type* type_check_generic_call(TypeChecker* checker, ASTNode* expr,
                                      CallExprNode* call, Variable* callee_var,
                                      const char* callee_name) {
    return type_check_generic_call_core(checker, expr, call, callee_var,
                                         callee_name, NULL);
}

// Task C: explicit instantiation `f[T](...)` — single type parameter only.
// The grammar's index_expr holds exactly one bracketed expression (`f[int,
// string](...)` does not parse — a pre-existing grammar limit, out of this
// task's scope; the caller's own gate never reaches here for it), which is
// why explicit instantiation is restricted to a generic callee declaring
// exactly one type parameter (checked below).
//
// `type_arg_node` is the bracketed AST node — resolved as a TYPE via
// type_from_ast, NOT type_check_expression, which would evaluate it as a
// VALUE and reject a bare type name like `int` with "Undefined variable
// 'int'" (the exact diagnostic this task replaces). The caller
// (type_check_call_expr) only reaches this function once its own
// disambiguation gate has already confirmed callee_var->is_generic, so a
// genuine index expression (`arr[i]()`) never routes through here — see
// that call site's doc comment for the full safety argument.
//
// Reuses every other line of type_check_generic_call_core's machinery —
// per-argument checking (including the widening adaptation gated on
// explicit_inst there), Tier-B constraint enforcement, monomorphizer
// recording, and result substitution — completely unchanged.
static Type* type_check_generic_call_explicit(TypeChecker* checker, ASTNode* expr,
                                               CallExprNode* call, Variable* callee_var,
                                               const char* callee_name,
                                               ASTNode* type_arg_node) {
    if (callee_var->type_param_count != 1) {
        type_error(checker, expr->pos,
                   "%s declares %zu type parameters; explicit instantiation "
                   "with a single bracketed type argument is only supported "
                   "for single-type-parameter generic functions",
                   callee_name, callee_var->type_param_count);
        return NULL;
    }

    Type* explicit_type = type_from_ast(checker, type_arg_node);
    if (!explicit_type) return NULL; // type_from_ast already reported the error

    Type** bindings = calloc(1, sizeof(Type*));
    if (!bindings) return NULL;
    bindings[0] = explicit_type;

    return type_check_generic_call_core(checker, expr, call, callee_var,
                                         callee_name, bindings);
}

// min(a, b, ...) / max(a, b, ...) -> the smallest/largest argument (Go
// 1.21). At least one argument required; every argument must be of an
// "ordered" type — Go restricts min/max to types supporting `<` (v1 has no
// user-defined ordered types beyond the three basic kinds, so: integer,
// float, or string). The result type follows the SAME untyped-constant
// rules as a chain of binary comparisons (type_check_binary_expr, above):
// an untyped-constant-rooted argument (bare literal, unary -/+/^ through
// to one, or a {+,-,*} subtree of those — untyped_const_is_int_rooted /
// untyped_const_is_float_rooted) adapts to the single concrete (non-rooted) type
// present among the OTHER arguments; two different concrete types is a
// hard reject ("mismatched types"), the same rule `int8var + int16var`
// gets. Reuses type_check_binary_expr's own adapters rather than inventing
// a separate constraint system, per the task design.
//
// Two passes, not a left-to-right fold: a fold only re-adapts the MOST
// RECENTLY visited node against a newly discovered concrete type, leaving
// earlier already-folded literal nodes stamped at a stale width — e.g.
// `min(1, 2, int32var)` would leave `1` stamped int64 while `2` and
// int32var end up int32, an LLVM width mismatch codegen cannot recover
// from. Pass 1 determines the target type without mutating any node; pass
// 2 adapts (or rejects) every node against that now-known-correct target.
//
// Documented deviation from full Go constant semantics (see the task
// report): Go treats an all-constant min/max call as itself a constant,
// usable anywhere a constant expression is required, with EXACT
// (arbitrary-precision) arithmetic. Goo folds the INTEGER case (see
// goo_fold_const_int/goo_fold_const_int_ctx's AST_CALL_EXPR arm in
// const_fold.c) so `[min(2,3)]int` and `var x int8 = min(1, 2)`
// both work like a genuine constant, including overflow rejection — this
// is the case the task's representability gates cover and must not
// silently diverge on. FLOAT and STRING constant-folding are NOT
// implemented (no goo_fold_const_float/string equivalent exists in this
// checker); an all-constant `min("a", "b")` or `min(1.0, 2.0)` still
// type-checks and runs correctly, just as an ordinary RUNTIME comparison
// chain rather than a compile-time constant — it cannot be used where Go
// requires a genuine constant (an array length, a case label, etc.).
static Type* type_check_minmax_call(TypeChecker* checker, ASTNode* expr,
                                     CallExprNode* call, const char* name) {
    if (!call->args) {
        type_error(checker, expr->pos, "%s expects at least one argument", name);
        return NULL;
    }

    size_t n = 0;
    for (ASTNode* a = call->args; a; a = a->next) n++;
    ASTNode** nodes = malloc(n * sizeof(ASTNode*));
    Type** types = malloc(n * sizeof(Type*));
    if (!nodes || !types) {
        free(nodes); free(types);
        type_error(checker, expr->pos, "out of memory checking %s call", name);
        return NULL;
    }

    size_t i = 0;
    for (ASTNode* a = call->args; a && i < n; a = a->next, i++) {
        Type* t = type_check_expression(checker, a);
        if (!t) { free(nodes); free(types); return NULL; }
        if (type_is_poison(t)) {
            // P2.8 cascade suppression, matching close()'s identical guard.
            free(nodes); free(types);
            expr->node_type = t;
            return t;
        }
        nodes[i] = a;
        types[i] = t;
    }
    // The check of an argument does not change the list, so each slot has a value.
    GOO_ASSERT(i == n);

    // Pass 1: classify every argument and settle on the target type,
    // WITHOUT mutating any node yet (see the fold-order bug this avoids,
    // in the doc comment above).
    int any_string = 0, any_numeric = 0, any_rooted_float = 0;
    Type* concrete_float = NULL; // the single non-rooted float type seen, if any
    Type* concrete_int = NULL;   // the single non-rooted integer type seen, if any
    for (i = 0; i < n; i++) {
        Type* t = types[i];
        if (t->kind == TYPE_STRING) { any_string = 1; continue; }
        if (type_is_float(t)) {
            any_numeric = 1;
            if (untyped_const_is_float_rooted(nodes[i])) {
                any_rooted_float = 1;
            } else if (concrete_float && concrete_float->kind != t->kind) {
                type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                           name, type_to_string(concrete_float), type_to_string(t));
                free(nodes); free(types);
                return NULL;
            } else if (!concrete_float) {
                concrete_float = t;
            }
            continue;
        }
        if (type_is_integer(t)) {
            any_numeric = 1;
            if (!untyped_const_is_int(checker, nodes[i])) {
                if (concrete_int && concrete_int->kind != t->kind) {
                    type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                               name, type_to_string(concrete_int), type_to_string(t));
                    free(nodes); free(types);
                    return NULL;
                }
                if (!concrete_int) concrete_int = t;
            }
            continue;
        }
        type_error(checker, expr->pos,
                   "%s: argument of type %s is not ordered (integer, float, or string required)",
                   name, type_to_string(t));
        free(nodes); free(types);
        return NULL;
    }

    if (any_string && any_numeric) {
        type_error(checker, expr->pos, "%s: cannot mix string and numeric arguments", name);
        free(nodes); free(types);
        return NULL;
    }

    Type* target;
    if (any_string) {
        target = checker->builtin_types[TYPE_STRING];
    } else if (concrete_float) {
        // A concrete (non-rooted) INT argument can never adapt to a float
        // target — no implicit int->float conversion for a typed value,
        // same rule type_check_binary_expr's cross-kind block enforces.
        // Caught explicitly here rather than left to pass 2, whose
        // per-node adapt only knows how to reject a ROOTED mismatch.
        if (concrete_int) {
            type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                       name, type_to_string(concrete_int), type_to_string(concrete_float));
            free(nodes); free(types);
            return NULL;
        }
        target = concrete_float;
    } else if (concrete_int) {
        target = concrete_int;
    } else {
        // Every numeric argument is untyped-constant-rooted (e.g. `min(1,
        // 2)`, `max(1.0, 2.0)`, or a mix like `min(1, 2.5)`) — Go's default
        // type for an untyped constant: float64 if ANY argument is
        // float-family (kind promotion, matching untyped_const_is_float_rooted's
        // own binop leg), else rune if any argument is a rune, else int.
        target = any_rooted_float ? checker->builtin_types[TYPE_FLOAT64]
                                   : untyped_const_common_int(checker, nodes, n);
    }

    // Pass 2: adapt every rooted node to `target` (or reject a genuine,
    // non-adaptable mismatch pass 1's classification didn't already catch
    // — e.g. a shift-rooted int meeting a float target, which is rooted
    // under untyped_const_is_int_rooted(_, 0) but NOT under the stricter
    // for_float_context=1 shape type_check_binary_expr's own cross-kind
    // block requires).
    for (i = 0; i < n; i++) {
        Type* t = types[i];
        ASTNode* node = nodes[i];
        if (t->kind == TYPE_STRING || t->kind == target->kind) continue;

        if (type_is_float(target)) {
            if (type_is_float(t) && untyped_const_is_float_rooted(node)) {
                if (!untyped_const_adapt_float(checker, node, target, 0)) {
                    free(nodes); free(types);
                    return NULL;
                }
                continue;
            }
            if (type_is_integer(t) && untyped_const_is_int(checker, node)) {
                const Type* taken = untyped_const_to_float(checker, node, t, target);
                if (!taken) { free(nodes); free(types); return NULL; }
                if (type_is_float(taken)) { continue; }
            }
        } else {
            const int taken = untyped_const_take_int(checker, node, target);
            if (taken < 0) { free(nodes); free(types); return NULL; }
            if (taken > 0) { continue; }
        }
        type_error(checker, expr->pos, "%s: mismatched types %s and %s",
                   name, type_to_string(t), type_to_string(target));
        free(nodes); free(types);
        return NULL;
    }

    free(nodes);
    free(types);
    expr->node_type = target;
    return target;
}

// Comptime value params (fix round 2's I2 guard; promoted in fix round 4):
// the comptime-param-reference walk now lives in const_fold.c as
// goo_expr_references_comptime_param — type_from_ast (type_checker.c)
// became its third consumer for comptime_length stamping. At the
// comptime-argument capture site below, it guards the const-folding fast
// path: goo_fold_const_int_ctx resolves ANY Variable with
// has_const_int_value — which inside a comptime function's TEMPLATE body
// includes the comptime param itself, bound to a PLACEHOLDER (see
// type_check_function_decl's is_comptime_param binding). Folding
// `helper(n, seed)`'s `n` there would silently record the placeholder as
// the instance value — a miscompile — where the design instead makes
// transitive comptime forwarding a documented restriction (design doc,
// Scope/YAGNI): such an argument must fall through to the comptime engine,
// which cannot resolve the param and rejects with the standard
// "must be a compile-time constant" diagnostic.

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

// The operand check of string(x). Returns the result type, or NULL after a message.
static Type* check_string_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion string() expects exactly one argument");
        return NULL;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }
    // Task 2: string(b) where b is []byte — Go copies on
    // conversion (see goo_cstr_from_bytes's doc comment in
    // runtime.h); the result never aliases the source slice.
    // A []byte source is checked FIRST, ahead of the integer/TYPE_CHAR
    // check, since a slice is neither.
    bool is_byte_slice = src->kind == TYPE_SLICE &&
                         src->data.slice.element_type->kind == TYPE_UINT8;
    // Only integer-kind sources convert (Go: rune/byte/int.../uint...
    // and the char/rune literal kind TYPE_CHAR). Floats, bool,
    // string, and non-byte-slice aggregate sources are NOT
    // integer-to-string conversions in Go and are rejected here
    // rather than reaching codegen with no lowering.
    if (!is_byte_slice && !type_is_integer(src) && src->kind != TYPE_CHAR) {
        type_error(checker, expr->pos,
                   "cannot convert %s to string (only integer-kind "
                   "conversions — rune/byte/int-family — or a "
                   "[]byte operand are supported)",
                   type_to_string(src));
        return NULL;
    }
    Type* str_type = type_checker_get_builtin(checker, TYPE_STRING);
    expr->node_type = str_type;
    return str_type;
}

// string(x) where x is ANY integer kind (Task 2, port unblocker):
// Go-conformant rune/byte->string conversion — the result is x's
// value interpreted as a Unicode code point and UTF-8-encoded (see
// goo_string_from_rune's doc comment in runtime.h for the
// invalid-code-point rule), and (Task 2, stdlib unblocker) string([]byte).
// Placed AHEAD of check_basic_conversion, which still recognizes
// "string" as a conversion NAME (so the shadowing/name-recognition
// logic doesn't need duplicating) but only ever produces NULL for it
// (builtin_conversion_target has no "string" case) and rejects with
// "cannot convert to string ... only numeric conversions". This function
// intercepts "string" first so that generic rejection never fires.
static bool check_string_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    const char* name, Type** result) {
    if (strcmp(name, "string") != 0 || name_is_user_shadowed(checker, name)) {
        return false;
    }
    *result = check_string_operand(checker, call, expr);
    return true;
}

// The check of `T(x)` for a builtin conversion name `name`. Returns the target
// type, or NULL after a message.
static Type* check_basic_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                 const char* name) {
    Type* conv_target = builtin_conversion_target(checker, name);
    // Recognized-but-unsupported conversion target (`string`/`bool`):
    // reject cleanly here with a conversion-specific diagnostic. The
    // name is no longer left to fall through to identifier resolution,
    // which emitted a misleading "Undefined variable '<name>'" plus a
    // follow-on cascade. v1 supports numeric conversions only.
    if (!conv_target) {
        type_error(checker, expr->pos,
                   "cannot convert to %s (only numeric conversions "
                   "are supported in v1)",
                   name);
        return NULL;
    }
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion %s() expects exactly one argument",
                   name);
        return NULL;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }
    // Only numeric/char sources are convertible in v1. char (rune)
    // is an integer value, so it converts like one. string/bool
    // and aggregate sources are rejected cleanly here rather than
    // miscompiling at the LLVM verifier.
    if (!type_is_numeric(src) && src->kind != TYPE_CHAR) {
        type_error(checker, expr->pos,
                   "cannot convert %s to %s (only numeric conversions "
                   "are supported in v1)",
                   type_to_string(src), name);
        return NULL;
    }
    // Task 3b: reject an out-of-range CONSTANT conversion
    // (`int8(300)`, `byte(300)`, `float32(1e40)`) — Go-conformant
    // — while a runtime-value conversion (`int8(x)`) stays legal
    // truncation. This was the task-3 report's recorded deferral;
    // wiring it required first migrating examples/conv_probe.goo's
    // two deliberately-truncating constant-conversion lines
    // (`int8(200)`, `byte(300)`) to runtime-variable form, which
    // preserves their SExt/ZExt/Trunc codegen coverage (same
    // instructions, same output) without tripping this check.
    // See const_range_check_conversion's doc comment for the
    // exact checked shapes and the `^`/binop exclusions.
    if (!const_range_check_conversion(checker, call->args, conv_target, false)
        || untyped_const_adapt_shift(checker, call->args, conv_target) < 0) {
        return NULL; // error already emitted
    }
    expr->node_type = conv_target;
    return conv_target;
}

// Builtin type conversion `T(x)` (F2): a call whose callee names a
// builtin conversion type is a conversion, not a function call. Gate on
// the name NOT being shadowed by a user variable OR function (Go
// permits shadowing predeclared identifiers), so a user `func int` /
// `var int` still calls/references through. Type names are not
// registered in scope, so an unshadowed name takes the conversion path,
// where numeric targets convert and `string`/`bool` are rejected cleanly.
static bool check_basic_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                   const char* name, Type** result) {
    if (!name_is_builtin_conv_name(name) || name_is_user_shadowed(checker, name)) {
        return false;
    }
    *result = check_basic_operand(checker, call, expr, name);
    return true;
}

// The check of `T(x)` for the named type `named`, spelled `name`. Returns
// `named`, or NULL after a message.
static Type* check_named_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                 const char* name, Type* named) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos,
                   "conversion %s() expects exactly one argument",
                   name);
        return NULL;
    }
    if ((named->kind == TYPE_SLICE || named->kind == TYPE_MAP) && is_nil_literal(call->args)) {
        call->converts_nil = true;
        expr->node_type = named;
        call->args->node_type = named;
        return named;
    }
    Type* src = type_check_expression(checker, call->args);
    if (!src) {
        return NULL;
    }

    // Go's rule, narrowed to what v1 needs: identical underlying
    // types convert, and numeric kinds convert among themselves.
    // type_equals compares slices/maps STRUCTURALLY and ignores
    // the stamped name, which is exactly the "identical underlying
    // type" test — so `IntSlice([]int)` passes and
    // `IntSlice([]string)` does not.
    int ok = type_equals(named, src) ||
             (type_is_numeric(named) &&
              (type_is_numeric(src) || src->kind == TYPE_CHAR));
    if (!ok) {
        type_error(checker, expr->pos,
                   "cannot convert %s to %s",
                   type_to_string(src), name);
        return NULL;
    }
    // A constant operand meeting a narrower numeric named type
    // gets the same range gate a builtin conversion gets, so
    // `MyInt8(300)` cannot slip through where `int8(300)` is
    // rejected.
    if (type_is_numeric(named) &&
        (!const_range_check_conversion(checker, call->args, named, false)
         || untyped_const_adapt_shift(checker, call->args, named) < 0)) {
        return NULL; // error already emitted
    }
    expr->node_type = named;
    return named;
}

// Conversion to a NAMED non-struct type: `IntSlice(xs)`, `MyInt(n)`.
//
// type_check_type_decl registers a type name as a Variable whose
// `type` IS the named Type and whose is_builtin flag marks it "not a
// real variable" (see its own comment). That flag is the whole
// discriminator here: it is what separates `IntSlice(xs)` from
// `x(3)` on an ordinary int variable, which must still be the
// "Cannot call non-function type" error.
//
// Builtin FUNCTIONS (len/append/...) also carry is_builtin, but their
// Variable's type is TYPE_FUNCTION, which is not a convertible kind.
//
// Deliberately NOT handled: a named STRUCT type. `T{...}` is the
// composite-literal form, and Go's struct-to-struct conversion between
// identical underlying types is a separate feature with no caller
// asking for it. A named INTERFACE is excluded for the same reason —
// `I(x)` is not a conversion in Go, it is an assignment to an
// interface, and admitting it here would bypass satisfaction checking.
static bool check_named_conversion(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                   const char* name, Type** result) {
    if (name_is_user_shadowed(checker, name)) {
        return false;
    }
    const Variable* tv = type_checker_lookup_variable(checker, name);
    Type* named = (tv && tv->is_builtin && tv->type) ? tv->type : NULL;
    bool convertible_kind = named &&
        (named->kind == TYPE_SLICE || named->kind == TYPE_MAP ||
         named->kind == TYPE_STRING || named->kind == TYPE_BOOL ||
         type_is_numeric(named));
    if (!convertible_kind) {
        return false;
    }
    *result = check_named_operand(checker, call, expr, name, named);
    return true;
}

// new(T) -> *T. The sole argument is a type name (e.g. `new(int)`),
// resolved as a type rather than typechecked as a value expression.
static Type* check_new_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "new expects exactly one type argument");
        return NULL;
    }
    Type* elem = type_from_ast(checker, call->args);
    if (!elem) {
        return NULL; // type_from_ast reports the error
    }
    Type* ptr = type_pointer(elem);
    expr->node_type = ptr;
    return ptr;
}

static Type* check_make_map(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                            Type* made) {
    // type_from_ast() already rejects a non-comparable or
    // not-yet-supported map key type with its own clean error
    // before returning here (the AST_MAP_TYPE gate), so `made`
    // never carries a rejected key type at this point.
    size_t hint_count = 0;
    for (const ASTNode* a = call->args->next; a; a = a->next) {
        hint_count++;
    }
    if (hint_count > 1) {
        type_error(checker, expr->pos,
                   "make(map[K]V, ...) takes at most one size hint argument");
        return NULL;
    }
    if (call->args->next) {
        // Size hint: type-checked and required to be an integer,
        // but otherwise ignored — the map runtime
        // has no notion of pre-sizing.
        Type* hint_t = type_check_expression(checker, call->args->next);
        if (!hint_t) {
            return NULL;
        }
        if (!type_is_integer(hint_t)) {
            type_error(checker, call->args->next->pos,
                       "make: size hint must be an integer, got %s",
                       type_to_string(hint_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

static void record_make_length(TypeChecker* checker, CallExprNode* call, ASTNode* len_arg,
                               const Type* len_t) {
    // A comptime parameter has only a placeholder value here, and a
    // negative length panics at run time. The fold does not wrap at
    // the width of a narrow type, so it can be wrong for one.
    uint64_t len = 0;
    if (len_t->kind == TYPE_INT64
        && !goo_expr_references_comptime_param(checker, len_arg)
        && goo_fold_const_int_ctx(checker, len_arg, &len)
        && len <= (uint64_t)INT64_MAX) {
        call->make_len_known = true;
        call->make_len = len;
    }
}

static Type* check_make_slice(TypeChecker* checker, CallExprNode* call, ASTNode* expr, Type* made) {
    // make([]T, n[, cap]): length required, capacity optional,
    // both integers. No compile-time len<=cap relation is
    // enforced (Go checks it at runtime; a runtime check here
    // is a noted follow-up — no panic-with-format infra yet).
    ASTNode* len_arg = call->args->next;
    if (!len_arg) {
        type_error(checker, expr->pos,
                   "make([]T) requires a length argument");
        return NULL;
    }
    ASTNode* cap_arg = len_arg->next;
    if (cap_arg && cap_arg->next) {
        type_error(checker, expr->pos,
                   "make([]T, len, cap) takes at most three arguments");
        return NULL;
    }
    Type* len_t = type_check_expression(checker, len_arg);
    if (!len_t) {
        return NULL;
    }
    if (!type_is_integer(len_t)) {
        type_error(checker, len_arg->pos,
                   "make: length must be an integer, got %s",
                   type_to_string(len_t));
        return NULL;
    }
    record_make_length(checker, call, len_arg, len_t);
    if (cap_arg) {
        Type* cap_t = type_check_expression(checker, cap_arg);
        if (!cap_t) {
            return NULL;
        }
        if (!type_is_integer(cap_t)) {
            type_error(checker, cap_arg->pos,
                       "make: capacity must be an integer, got %s",
                       type_to_string(cap_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

static Type* check_make_channel(TypeChecker* checker, const CallExprNode* call, ASTNode* expr,
                                Type* made) {
    // make(chan T[, capacity]): capacity optional, integer,
    // defaults to unbuffered (0) — same shape as make_chan(T[,
    // capacity])'s (type_check_make_chan_call) except
    // `made` here is already the resolved channel type (the
    // grammar's chan_type alternative on call->args produced it
    // directly via type_from_ast), so it is NOT re-wrapped in
    // another type_channel() call the way make_chan's bare
    // element-type argument is.
    ASTNode* cap_arg = call->args->next;
    if (cap_arg && cap_arg->next) {
        type_error(checker, expr->pos,
                   "make(chan T, capacity) takes at most two arguments");
        return NULL;
    }
    if (cap_arg) {
        Type* cap_t = type_check_expression(checker, cap_arg);
        if (!cap_t) {
            return NULL;
        }
        if (!type_is_integer(cap_t)) {
            type_error(checker, cap_arg->pos,
                       "make: capacity must be an integer, got %s",
                       type_to_string(cap_t));
            return NULL;
        }
    }
    expr->node_type = made;
    return made;
}

// make(map[K]V[, hint]) -> map value; make([]T, n[, cap]) -> slice
// value. arg1 is a type — either the map_type/slice_type grammar
// alternative for `make`, or an identifier naming a type — resolved via
// type_from_ast rather than typechecked as a value expression, same
// as `new`.
static Type* check_make_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args) {
        type_error(checker, expr->pos, "make() requires a map or slice type");
        return NULL;
    }
    Type* made = type_from_ast(checker, call->args);
    if (!made) {
        return NULL; // type_from_ast reports the error
    }
    if (made->kind == TYPE_MAP) {
        return check_make_map(checker, call, expr, made);
    }
    if (made->kind == TYPE_SLICE) {
        return check_make_slice(checker, call, expr, made);
    }
    if (made->kind == TYPE_CHANNEL) {
        return check_make_channel(checker, call, expr, made);
    }
    type_error(checker, expr->pos, "make() requires a map, slice, or channel type");
    return NULL;
}

// append(dst, s...) (Task 4): the second arg is a whole []E
// (identical elem, not merely compatible) or, when dst's
// element is byte, a string — instead of a bare element.
// `has_spread` (the caller's test) is set by the grammar for ANY trailing `expr...`
// call argument (Task 3); append has its own dedicated path,
// so it must read the flag itself rather than
// relying on the generic variadic-pack path Task 3 modified.
static Type* check_append_spread(TypeChecker* checker, CallExprNode* call,
                                 ASTNode* expr, Type* slice_t) {
    Type* src_t = type_check_expression(checker, call->args->next);
    if (!src_t) {
        return NULL;
    }
    int ok = slice_or_string_assignable(src_t, slice_t);
    if (!ok) {
        type_error(checker, expr->pos,
                   "append: cannot spread %s into %s",
                   type_to_string(src_t), type_to_string(slice_t));
        return NULL;
    }
    expr->node_type = slice_t;
    return slice_t;
}

// append(slice, elem) -> slice. The result type is the first arg's
// slice type (dynamic), so it can't ride the generic builtin path;
// codegen lowers it to goo_slice_append (in-place amortized grow).
static Type* check_append_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || !call->args->next || call->args->next->next) {
        type_error(checker, expr->pos, "append expects exactly two arguments (slice, element)");
        return NULL;
    }
    Type* slice_t = type_check_expression(checker, call->args);
    if (!slice_t) {
        return NULL;
    }
    if (slice_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "append: first argument must be a slice, got %s", type_to_string(slice_t));
        return NULL;
    }
    if (call->has_spread) {
        return check_append_spread(checker, call, expr, slice_t);
    }
    Type* elem_t = type_check_expression(checker, call->args->next);
    if (!elem_t) {
        return NULL;
    }
    // Fix 2 (comptime-param functions are not first-class values):
    // append is special-cased apart from check_call_arguments (it
    // returns early), so the per-argument gate there never sees its
    // element — `append(s, fill)` stored fill into a slice with zero
    // diagnostics. The slice argument (arg 1) and a spread source
    // (`append(s, s2...)`) need no gate: both must be TYPE_SLICE
    // (rejected above otherwise), and a slice ELEMENT type is built
    // by type_from_ast from a type annotation, which never carries
    // has_comptime_params — only a named function's own declared
    // signature Type does, and every way of getting one INTO a slice
    // is gated (composite literal, this element path, index-assign
    // via the assignment gate).
    if (!reject_comptime_function_value(checker, call->args->next, elem_t,
                                        call->args->next->pos,
                                        "passed as an argument")) {
        return NULL;
    }
    // The element must be assignable to the slice's element type:
    // codegen sizes the copy from the slice element type, so a
    // mismatch (e.g. append([]int, "s")) would otherwise miscompile.
    const int assignable = value_assignable(checker, call->args->next, elem_t,
                                            slice_t->data.slice.element_type);
    if (assignable == 0) {
        type_error(checker, expr->pos,
                   "append: cannot use %s as element of %s",
                   type_to_string(elem_t), type_to_string(slice_t));
    }
    if (assignable <= 0) { return NULL; }
    expr->node_type = slice_t;
    return slice_t;
}

// copy(dst, src) -> int (Go-exact: min(len(dst), len(src)) count).
// dst must be a slice; src is a slice with an identical element type,
// or (when dst's element is byte) a string — same acceptance rule
// as append(dst, s...) above. Result type is always int, unlike
// append, so this rides a fixed node_type rather than the first
// arg's dynamic type.
static Type* check_copy_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || !call->args->next || call->args->next->next) {
        type_error(checker, expr->pos, "copy expects exactly two arguments (dst, src)");
        return NULL;
    }
    Type* dst_t = type_check_expression(checker, call->args);
    if (!dst_t) {
        return NULL;
    }
    if (dst_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "copy: destination must be a slice, got %s", type_to_string(dst_t));
        return NULL;
    }
    Type* src_t = type_check_expression(checker, call->args->next);
    if (!src_t) {
        return NULL;
    }
    int ok = slice_or_string_assignable(src_t, dst_t);
    if (!ok) {
        type_error(checker, expr->pos,
                   "copy: cannot copy %s into %s", type_to_string(src_t), type_to_string(dst_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: copy -> int (64-bit)
    return expr->node_type;
}

// len(slice|string|map) -> int. Codegen dispatches on the arg's
// TypeKind (map routes through goo_map_len_sv; slice/string extract
// the header's length field) — gate the accepted kinds here so an
// unsupported argument (e.g. an array) is a clean error instead of
// reaching codegen's ExtractValue path, which assumes an aggregate
// and segfaults on anything else.
static Type* check_len_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "len expects exactly one argument");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    if (arg_t->kind != TYPE_SLICE && arg_t->kind != TYPE_STRING &&
        arg_t->kind != TYPE_MAP && arg_t->kind != TYPE_ARRAY) {
        type_error(checker, expr->pos,
                   "len() requires an array, slice, string, or map argument");
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: len -> int (64-bit)
    return checker->builtin_types[TYPE_INT64];
}

// cap(slice) -> int. The slice's capacity (header field 2). TYPE_MAP
// falls into the `!= TYPE_SLICE` branch below, which already rejects
// it cleanly — maps lower to an opaque i8* with no capacity field,
// so codegen's ExtractValue would segfault if this let one through.
static Type* check_cap_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "cap expects exactly one argument");
        return NULL;
    }
    Type* slice_t = type_check_expression(checker, call->args);
    if (!slice_t) {
        return NULL;
    }
    if (slice_t->kind == TYPE_MAP) {
        type_error(checker, expr->pos, "cap() is not defined for maps");
        return NULL;
    }
    if (slice_t->kind != TYPE_SLICE && slice_t->kind != TYPE_ARRAY) {
        type_error(checker, expr->pos,
                   "cap: argument must be a slice or array, got %s", type_to_string(slice_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_INT64]; // Go: cap -> int (64-bit)
    return checker->builtin_types[TYPE_INT64];
}

// close(ch) -> void (P3.1). Statement-only builtin (no result value,
// like delete/panic); codegen lowers it to goo_chan_close.
// Exactly one argument, which must be a channel — anything else
// would hand codegen a non-pointer value to pass to goo_chan_close,
// which unconditionally dereferences it.
static Type* check_close_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "close expects exactly one argument (channel)");
        return NULL;
    }
    Type* chan_t = type_check_expression(checker, call->args);
    if (!chan_t) {
        return NULL;
    }
    // P2.8 cascade suppression: a poisoned argument already carries
    // its diagnostic; don't stringify it into a second one here.
    if (type_is_poison(chan_t)) {
        return chan_t;
    }
    if (chan_t->kind != TYPE_CHANNEL) {
        type_error(checker, expr->pos,
                   "close: argument must be a channel, got %s", type_to_string(chan_t));
        return NULL;
    }
    if (!type_check_can_send(checker, chan_t, "close", expr->pos)) {
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// recover() — rejected in v1 (P3.5, user decision 2026-07-10:
// minimum scope). The builtin is registered in scope purely so the
// call reaches THIS message instead of "Undefined variable
// 'recover'". Returning NULL routes `r := recover()` through the
// failed-declaration path, which poisons r (P2.8) — no cascade.
static Type* check_recover_call(TypeChecker* checker, const ASTNode* expr) {
    type_error(checker, expr->pos,
               "recover() is not supported in v1; panics terminate the program "
               "(use !T error unions for recoverable errors)");
    return NULL;
}

// Interface-typed key (Task 2): accept any concrete implementer,
// mirroring type_check_index_expr's TYPE_MAP arm.
static bool check_delete_key(TypeChecker* checker, CallExprNode* call, const ASTNode* expr,
                             Type* map_t) {
    Type* key_t = type_check_expression(checker, call->args->next);
    if (!key_t) {
        return false;
    }
    if (map_t->data.map.key_type->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, key_t, map_t->data.map.key_type, expr->pos);
    }
    // Arc 9 (i): constant keys gate against the declared key
    // width, same as the index-key choke point — an ungated
    // `delete(m, 300)` on map[int8]int passed the raw folded
    // i64 to the runtime and silently no-opped forever.
    Type* want_key = map_t->data.map.key_type;
    if (type_is_integer(want_key)) {
        if (untyped_const_is_int_rooted(checker, call->args->next, 0)) {
            if (!untyped_const_adapt_int(checker, call->args->next,
                                         want_key, 0, 1)) {
                return false;
            }
            key_t = want_key;
        } else if (untyped_const_check_int_fits(checker, call->args->next, want_key) < 0) {
            return false;
        }
    }
    const int assignable = value_assignable(checker, call->args->next, key_t, want_key);
    if (assignable == 0) {
        type_error(checker, expr->pos,
                   "delete: cannot use %s as key of %s",
                   type_to_string(key_t), type_to_string(map_t));
    }
    return assignable > 0;
}

// delete(m, k) -> void. Removes key k from map m (no-op if absent).
// Exactly two args: the first must be a map, the second assignable
// to its key type (any admitted key kind — see the AST_MAP_TYPE
// comparability gate). Codegen lowers to goo_map_delete_sv, passing
// the key packed into its i64 slot like every other map-op site.
static Type* check_delete_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || !call->args->next || call->args->next->next) {
        type_error(checker, expr->pos, "delete expects exactly two arguments (map, key)");
        return NULL;
    }
    Type* map_t = type_check_expression(checker, call->args);
    if (!map_t) {
        return NULL;
    }
    if (map_t->kind != TYPE_MAP) {
        type_error(checker, expr->pos,
                   "delete() requires a map as its first argument");
        return NULL;
    }
    if (!check_delete_key(checker, call, expr, map_t)) {
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// clear(m) / clear(s) -> void (Go 1.21). Map: removes every entry
// (equivalent to deleting every key, but codegen lowers it to one
// dedicated goo_map_clear_sv pass instead of an entry-by-entry
// delete loop). Slice: zeroes every element up to len — len and
// cap are UNCHANGED (this is not a truncation; codegen memsets the
// backing store, it never touches the header). Exactly one
// argument, which must be a map or slice — anything else would
// hand codegen a value with neither a GooMapSV* nor a {ptr,len,cap}
// header to clear.
static Type* check_clear_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "clear expects exactly one argument (map or slice)");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    // P2.8 cascade suppression, matching close()'s identical guard.
    if (type_is_poison(arg_t)) {
        return arg_t;
    }
    if (arg_t->kind != TYPE_MAP && arg_t->kind != TYPE_SLICE) {
        type_error(checker, expr->pos,
                   "clear: argument must be a map or slice, got %s", type_to_string(arg_t));
        return NULL;
    }
    expr->node_type = checker->builtin_types[TYPE_VOID];
    return checker->builtin_types[TYPE_VOID];
}

// min(a, b, ...) / max(a, b, ...) -> the smallest/largest argument
// (Go 1.21). Real checking (arity, ordered-type gate, untyped-
// constant adaptation) lives in the shared type_check_minmax_call
// helper (name-parameterized — the two builtins differ only
// in which comparison codegen emits, never in their TYPE rule).
static Type* check_min_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    return type_check_minmax_call(checker, expr, call, "min");
}

static Type* check_max_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    return type_check_minmax_call(checker, expr, call, "max");
}

// One builtin that is called by its name. `can_be_shadowed`: a declaration of the
// user with that name takes the call in place of the builtin.
typedef struct {
    const char* name;
    bool can_be_shadowed;
    Type* (*check)(TypeChecker* checker, CallExprNode* call, ASTNode* expr);
} BuiltinCall;

static const BuiltinCall builtin_calls[] = {
    {"new", false, check_new_call},
    {"make", false, check_make_call},
    {"append", true, check_append_call},
    {"copy", true, check_copy_call},
    {"len", true, check_len_call},
    {"cap", true, check_cap_call},
    {"close", true, check_close_call},
    {"delete", true, check_delete_call},
    {"clear", true, check_clear_call},
    {"min", true, check_min_call},
    {"max", true, check_max_call},
};

// The checks of a call of the builtin `error`. Returns the result type, or NULL
// after a message.
static Type* check_error_operand(TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    if (!call->args || call->args->next) {
        type_error(checker, expr->pos, "error expects exactly one string argument");
        return NULL;
    }
    Type* arg_t = type_check_expression(checker, call->args);
    if (!arg_t) {
        return NULL;
    }
    if (arg_t->kind != TYPE_STRING) {
        type_error(checker, expr->pos,
                   "error: argument must be a string, got %s",
                   type_to_string(arg_t));
        return NULL;
    }
    Type* ret = checker->current_return_type;
    if (!ret || !type_is_error_union(ret)) {
        type_error(checker, expr->pos,
                   "error() can only be used inside a function returning !T");
        return NULL;
    }
    expr->node_type = ret;
    return ret;
}

// error(msg) -> !T. Constructs the error case of the enclosing function's
// return type. The argument must be a string; the call is only valid inside
// a function whose return type is an error union (!T).
//
// Gate on the predeclared `error` builtin actually resolving in scope (it
// is registered in type_checker.c alongside len/cap/append). This makes the
// registration load-bearing and keeps `error` Go-faithfully shadowable: a
// user-declared local `error` (is_builtin == 0, or absent from scope) falls
// through to ordinary identifier resolution instead of being hijacked here.
static bool check_error_constructor(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    const char* name, Type** result) {
    const Variable* error_builtin = scope_lookup_variable(checker->current_scope, "error");
    if (strcmp(name, "error") != 0 || !error_builtin || !error_builtin->is_builtin) {
        return false;
    }
    *result = check_error_operand(checker, call, expr);
    return true;
}

// A call whose callee is an identifier that names a conversion or a builtin.
// The order of the forms is fixed.
static bool check_builtin_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                               Type** result) {
    if (!call->function || call->function->type != AST_IDENTIFIER) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    // Special handling for make_chan
    if (strcmp(name, "make_chan") == 0) {
        *result = type_check_make_chan_call(checker, call, expr);
        return true;
    }
    if (check_string_conversion(checker, call, expr, name, result) ||
        check_basic_conversion(checker, call, expr, name, result) ||
        check_named_conversion(checker, call, expr, name, result)) {
        return true;
    }
    // Not in the table: every form of the call is rejected, so it reads neither
    // the call nor writes the node.
    if (strcmp(name, "recover") == 0) {
        *result = check_recover_call(checker, expr);
        return true;
    }
    for (size_t i = 0; i < sizeof(builtin_calls) / sizeof(builtin_calls[0]); i++) {
        const BuiltinCall* builtin = &builtin_calls[i];
        if (strcmp(name, builtin->name) != 0) {
            continue;
        }
        if (builtin->can_be_shadowed && name_is_user_shadowed(checker, name)) {
            break;
        }
        *result = builtin->check(checker, call, expr);
        return true;
    }
    return check_error_constructor(checker, call, expr, name, result);
}

// Task C: explicit generic instantiation `f[T](...)` parses as
// CallExpr(IndexExpr(f, T), args) — Go's own grammar shape (no parser work;
// see the goo-grammar tripwire). Recognize it BEFORE check_callee, whose
// type_check_expression(checker, call->function) would otherwise recurse into
// type_check_index_expr and type-check the bracketed TYPE as a VALUE
// expression — a bare type name like `int` has no Variable binding, so that
// path failed with "Undefined variable 'int'" (the manifest-documented gap
// this task closes).
//
// Disambiguation safety: this fires only when the index base identifier
// resolves to a Variable that is a FUNCTION — an ordinary index expression
// `arr[i]()` (calling an element of a function-slice) can never satisfy that,
// since `arr` there is a TYPE_SLICE/TYPE_ARRAY/TYPE_MAP Variable, not
// TYPE_FUNCTION — so this is a purely syntactic dispatch with zero risk of
// misclassifying real indexing. type_from_ast (inside
// type_check_generic_call_explicit) is only ever invoked once this gate has
// already confirmed the base names a function, so a genuine index expression
// never reaches it and never risks a spurious "Unknown type" diagnostic on its
// index operand.
static bool check_explicit_instance(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    Type** result) {
    if (!call->function || call->function->type != AST_INDEX_EXPR) {
        return false;
    }
    IndexExprNode* idx_expr = (IndexExprNode*)call->function;
    if (!idx_expr->expr || idx_expr->expr->type != AST_IDENTIFIER) {
        return false;
    }
    const IdentifierNode* base_ident = (const IdentifierNode*)idx_expr->expr;
    Variable* base_var = type_checker_lookup_variable(checker, base_ident->name);
    if (base_var && base_var->is_generic) {
        init_order_use(checker, base_var);
        *result = type_check_generic_call_explicit(checker, expr, call, base_var, base_ident->name,
                                                   idx_expr->index);
        return true;
    }
    // A NON-generic function indexed (`notGeneric[int](...)`): Go's own
    // grammar shape again, but there is no generic instantiation to perform.
    // Reject cleanly here, with a single diagnostic regardless of what the
    // bracketed content happens to be — rather than falling through to the
    // ordinary index-expr path, which gives an inconsistent diagnostic
    // depending on the bracket's content (a bare type name like `int` fails as
    // "Undefined variable"; a real in-scope value fails later as "Cannot index
    // type function(...)").
    if (base_var && base_var->type && base_var->type->kind == TYPE_FUNCTION) {
        type_error(checker, expr->pos,
                   "%s is not generic; it cannot be explicitly "
                   "instantiated with a type argument",
                   base_ident->name);
        *result = NULL;
        return true;
    }
    return false;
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

// The type that an expression names, or NULL when it names no type. The nodes of a type
// name get their types here, because no other check visits them.
static Type* named_type_of(const TypeChecker* checker, ASTNode* e) {
    Scope* scope = checker->current_scope;
    const char* name = NULL;
    if (e->type == AST_IDENTIFIER) {
        name = ((const IdentifierNode*)e)->name;
    } else if (e->type == AST_SELECTOR_EXPR && ((const SelectorExprNode*)e)->expr->type == AST_IDENTIFIER) {
        const SelectorExprNode* selector = (const SelectorExprNode*)e;
        const Variable* package = scope_lookup_variable(
            scope, ((const IdentifierNode*)selector->expr)->name);
        if (!package || !package->package) {
            return NULL;
        }
        selector->expr->node_type = package->type;
        scope = package->package->exports;
        name = selector->selector;
    } else {
        return NULL;
    }
    const Variable* named = scope_lookup_variable(scope, name);
    Type* type = NULL;
    if (named) {
        const bool is_type = named->is_builtin && named->type && !named->package &&
                             (named->type->kind != TYPE_FUNCTION);
        type = is_type ? named->type : NULL;
    } else if (scope == checker->current_scope) {
        type = builtin_conversion_target(checker, name);
    } else {
        // The package does not export the name, and the check of the callee reports it.
    }
    e->node_type = type;
    return type;
}

// `(*T)(nil)`. False when the call has another form, for example a call through a
// pointer to a function.
static bool check_nil_pointer_conversion(const TypeChecker* checker, CallExprNode* call, ASTNode* expr) {
    ASTNode* callee = call->function;
    if (callee->type != AST_UNARY_EXPR || !is_nil_literal(call->args) || call->args->next) {
        return false;
    }
    const UnaryExprNode* star = (const UnaryExprNode*)callee;
    if (star->operator != TOKEN_MULTIPLY) {
        return false;
    }
    ASTNode* type_name = star->operand;
    Type* pointee = named_type_of(checker, type_name);
    if (!pointee) {
        return false;
    }
    call->converts_nil = true;
    expr->node_type = type_pointer(pointee);
    callee->node_type = expr->node_type;
    call->args->node_type = expr->node_type;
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

Type* type_check_assignment_op(TypeChecker* checker, ASTNode* target, Type* target_type, Type* value_type, ASTNode* value_expr, Position pos) {
    if (!checker || !target || !target_type || !value_type) return NULL;

    if (value_type->kind == TYPE_VOID) {
        type_error(checker, value_expr ? value_expr->pos : pos, "used as value");
        return NULL;
    }

    // Fix 2 (comptime-param functions are not first-class values): `f = fill`
    // (f a func-typed variable) would rebind f to a Variable with no
    // func_decl_node — the SAME silent bypass untyped_const_adapt_initializer's
    // sibling check guards against for `var f ... = fill`. Checked before the
    // ordinary compatibility logic below since a function type is never
    // numeric/interface and would otherwise just fall through the
    // type_compatible check unremarked.
    if (!reject_comptime_function_value(checker, value_expr, value_type, pos,
                                        "used as a value")) {
        return NULL;
    }

    // The grammar accepts any expression as an assignment LHS; enforce
    // addressability here. Lvalues are identifiers, index, selector, and deref
    // (`*p`, parsed as AST_UNARY_EXPR with TOKEN_MULTIPLY).
    if (target->type != AST_IDENTIFIER && target->type != AST_INDEX_EXPR &&
        target->type != AST_SELECTOR_EXPR &&
        !(target->type == AST_UNARY_EXPR &&
          ((UnaryExprNode*)target)->operator == TOKEN_MULTIPLY)) {
        type_error(checker, pos, "cannot assign to a non-addressable expression");
        return NULL;
    }

    // An interface-typed target accepts a concrete implementer and an interface
    // that has its methods (check_interface_assign emits its own diagnostic).
    // Mirrors the var-decl init path so `s = Sq{}` / `t = s` behave like
    // `var s Shape = …`.
    if (target_type->kind == TYPE_INTERFACE) {
        if (!check_interface_assign(checker, value_type, target_type, pos)) {
            return NULL;
        }
        return target_type;
    }

    const int assignable = value_assignable(checker, value_expr, value_type, target_type);
    if (assignable < 0) { return NULL; }
    if (assignable == 0) {
        // Fix round 5 (M-r4): whole-array assignment where EITHER side is a
        // comptime-length array (`b = a` with a: [n]int, or a2 = b) — the
        // template-time length here is the placeholder, so the length
        // comparison is meaningless until instance time; `[1]int64 vs
        // [4]int64` falsely rejected a valid program. Defer exactly the
        // LENGTH: element types must still match now (type_equals — Go's
        // array-assignment rule), and codegen's assignment path enforces
        // the real per-instance lengths (instance-named rejection on a
        // genuine mismatch — see codegen_generate_assignment's array arm).
        // Ordinary array assignments (no comptime_length on either side)
        // reject here exactly as before.
        int comptime_len_deferred =
            value_type && target_type &&
            value_type->kind == TYPE_ARRAY && target_type->kind == TYPE_ARRAY &&
            (value_type->data.array.comptime_length ||
             target_type->data.array.comptime_length) &&
            type_equals(value_type->data.array.element_type,
                        target_type->data.array.element_type);
        if (!comptime_len_deferred) {
            type_error(checker, pos, "Cannot assign %s to %s",
                      type_to_string(value_type), type_to_string(target_type));
            return NULL;
        }
    }
    
    // TODO: Check that target is assignable (lvalue)
    
    return target_type;
}
