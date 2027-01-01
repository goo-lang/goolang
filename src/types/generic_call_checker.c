// Checks a call of a generic function: inference, explicit type arguments,
// comptime arguments and the record of each instance.
#include "init_order.h"
#include "types.h"
#include "src/types/const_fold.h"
#include "src/types/untyped_const.h"
#include "comptime.h"  // comptime_eval_expression and the comptime context
#include "src/types/expression_checker_internal.h"
#include "src/types/type_set.h"
#include <stdlib.h>
#include <string.h>

// Comptime value params (fix round 4): goo_expr_references_comptime_param
// now lives in const_fold.c, declared in const_fold.h.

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
        case TYPE_ARRAY:   return generic_param_constraint(t->data.array.element_type, idx);
        case TYPE_CHANNEL: return generic_param_constraint(t->data.channel.element_type, idx);
        case TYPE_MAP: {
            Type* key = generic_param_constraint(t->data.map.key_type, idx);
            return key ? key : generic_param_constraint(t->data.map.value_type, idx);
        }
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
VarDeclNode* func_decl_param_at(FuncDeclNode* fd, size_t idx) {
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
int type_check_capture_comptime_arg(TypeChecker* checker,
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

// The type that argument `index` of the call has in the signature. Each value for a variadic
// parameter has the type of its elements, and `xs...` has the type of the parameter.
static Type* generic_argument_type(const CallExprNode* call, const Type* signature, size_t index) {
    const size_t last = signature->data.function.param_count - 1U;
    const bool is_element =
        signature->data.function.is_variadic && !call->has_spread && (index >= last);
    Type* type = signature->data.function.param_types[is_element ? last : index];
    return is_element ? type->data.slice.element_type : type;
}

// Has the call as many arguments as the signature takes? False after a message. After it,
// generic_argument_type has an answer for each argument.
static bool check_generic_arity(TypeChecker* checker, const CallExprNode* call, const Type* signature,
                                size_t argc, const char* name, Position pos) {
    const size_t declared = signature->data.function.param_count;
    const bool is_variadic = signature->data.function.is_variadic;
    if (call->has_spread && !is_variadic) {
        type_error(checker, pos, "spread argument requires a variadic function");
        return false;
    }
    if (is_variadic && !call->has_spread) {
        if (argc + 1U < declared) {
            type_error(checker, pos,
                       "wrong number of arguments to %s: expected at least %zu, got %zu", name,
                       declared - 1U, argc);
            return false;
        }
        return true;
    }
    if (argc != declared) {
        type_error(checker, pos, "wrong number of arguments to %s: expected %zu, got %zu", name,
                   declared, argc);
        return false;
    }
    return true;
}

// Is the type argument in the type set of its constraint? False after a message.
static bool check_type_set(TypeChecker* checker, const Type* constraint, const Type* arg, Position pos) {
    if (type_set_contains(checker, constraint, arg)) {
        return true;
    }
    type_error(checker, pos, "%s does not satisfy %s%s", type_to_string(arg),
               type_to_string(constraint),
               type_set_awaits(constraint, arg) ? " (not supported yet)" : "");
    return false;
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
    size_t argc = 0;
    for (const ASTNode* a = call->args; a; a = a->next) { argc++; }
    ASTNode** constants = xmalloc((argc + (size_t)1) * sizeof(ASTNode*));
    bool ok = true;
    for (size_t t = 0; ok && t < binding_count; t++) {
        const Type* param = NULL;
        size_t count = 0;
        size_t k = 0;
        for (ASTNode* a = call->args; a; a = a->next) {
            const Type* declared = generic_argument_type(call, signature, k);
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

    if (!check_generic_arity(checker, call, gsig, argc, callee_name, expr->pos)) {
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

        Type* pt = generic_argument_type(call, gsig, k);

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
        if (!check_type_set(checker, bound, bindings[i], expr->pos)) {
            free(bindings);
            return NULL;
        }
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
Type* type_check_generic_call(TypeChecker* checker, ASTNode* expr,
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

// The function of `pkg.F[T](...)` comes from the exports of the package. NULL for each other
// base, a field of a struct for example.
static Variable* instantiated_function(TypeChecker* checker, ASTNode* base, const char** name) {
    if (base->type == AST_IDENTIFIER) {
        *name = ((const IdentifierNode*)base)->name;
        return type_checker_lookup_variable(checker, *name);
    }
    if (base->type != AST_SELECTOR_EXPR) {
        return NULL;
    }
    SelectorExprNode* selector = (SelectorExprNode*)base;
    const Package* package = type_checker_selector_package(checker, selector);
    *name = selector->selector;
    Scope* exports = package ? package->exports : NULL;
    Variable* function = exports ? scope_lookup_variable(exports, selector->selector) : NULL;
    if (function && function->is_generic) {
        // The caller does not check this selector as an expression, so it gets its types here.
        type_check_expression(checker, selector->expr);
        base->node_type = function->type;
    }
    return function;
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
bool check_explicit_instance(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                                    Type** result) {
    if (!call->function || call->function->type != AST_INDEX_EXPR) {
        return false;
    }
    IndexExprNode* idx_expr = (IndexExprNode*)call->function;
    if (!idx_expr->expr) {
        return false;
    }
    const char* base_name = NULL;
    Variable* base_var = instantiated_function(checker, idx_expr->expr, &base_name);
    if (base_var && base_var->is_generic) {
        init_order_use(checker, base_var);
        *result = type_check_generic_call_explicit(checker, expr, call, base_var, base_name,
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
                   base_name);
        *result = NULL;
        return true;
    }
    return false;
}
