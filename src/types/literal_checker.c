// Checks the literals that build a value: function, slice, array, map and struct
// literals, and the adaptation of each element or field to its declared type.
#include "types.h"
#include "src/types/const_fold.h"
#include "src/types/untyped_const.h"
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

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
Type* type_check_func_lit(TypeChecker* checker, ASTNode* expr) {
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
Type* type_check_map_lit(TypeChecker* checker, ASTNode* expr) {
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
Type* type_check_slice_lit(TypeChecker* checker, ASTNode* expr) {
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
Type* type_check_array_lit(TypeChecker* checker, ASTNode* expr) {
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
