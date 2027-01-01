// Checks a function declaration: its signature, its labels and its body.
#include "init_order.h"
#include "types.h"
#include "comptime.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"

// Register one function's signature (its Type and a scope Variable) WITHOUT
// checking its body. Factored out of type_check_function_decl so the hoist
// pre-pass (hoist_function_signatures) can register every top-level plain
// function up front — letting bodies forward-reference functions declared later
// in the file or in a later file of the same package (Go's package-scope
// visibility: declaration order is irrelevant). A method is registered under
// its mangled name "T__m" so selector resolution (p.m) and the call site find
// it via a plain variable lookup; the receiver is params[0] (spliced by the
// parser), so func_type already carries it. Returns 1 on success, 0 on a
// duplicate definition in the current scope.
// Function generics Task 4: records into `seen[]` (indexed by type-param
// index) whether each type param appears anywhere in `t`. Used to enforce the
// Tier A "every type param must be inferable from a parameter type" rule —
// walked over every parameter's Type after the signature's param_types are
// built. Mirrors the union field names actually declared on Type (types.h):
// array.element_type, slice.element_type, map.key_type/value_type,
// pointer.pointee_type, function.param_types/param_count/return_type.
static void mark_type_params_used(const Type* t, int* seen, size_t n) {
    if (!t) return;
    switch (t->kind) {
        case TYPE_PARAM:
            if (t->data.type_param.index >= 0 &&
                (size_t)t->data.type_param.index < n)
                seen[t->data.type_param.index] = 1;
            return;
        case TYPE_SLICE:   mark_type_params_used(t->data.slice.element_type, seen, n); return;
        case TYPE_POINTER: mark_type_params_used(t->data.pointer.pointee_type, seen, n); return;
        case TYPE_ARRAY:   mark_type_params_used(t->data.array.element_type, seen, n); return;
        case TYPE_MAP:
            mark_type_params_used(t->data.map.key_type, seen, n);
            mark_type_params_used(t->data.map.value_type, seen, n);
            return;
        case TYPE_FUNCTION:
            for (size_t i = 0; i < t->data.function.param_count; i++)
                mark_type_params_used(t->data.function.param_types[i], seen, n);
            mark_type_params_used(t->data.function.return_type, seen, n);
            return;
        default: return;
    }
}

// Go parity (fix/builtin-shadow-seeding): the nine call-builtins task 7/8
// make shadowable at the CALL site (expression_checker.c's
// name_is_user_shadowed gate) must also be shadowable at DECLARATION —
// otherwise a top-level `func len(...)` never gets far enough to exercise
// that gate at all. Must name exactly the strcmp set gated there
// (append/copy/len/cap/close/delete/clear/min/max); new/make/make_chan/
// recover/error/panic/print/println are deliberately absent (this arc's
// scope guard — those keep colliding with "already declared", unchanged).
static int name_is_shadowable_call_builtin(const char* name) {
    static const char* const kNames[] = {
        "append", "copy", "len", "cap", "close", "delete", "clear", "min", "max"
    };
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); i++) {
        if (strcmp(name, kNames[i]) == 0) return 1;
    }
    return 0;
}

void type_checker_evict_builtin(TypeChecker* checker, const char* name) {
    if (!name_is_shadowable_call_builtin(name)) {
        return;
    }
    Variable* prev = NULL;
    for (Variable* v = checker->current_scope->variables; v; v = v->next) {
        if (v->is_builtin && strcmp(v->name, name) == 0) {
            if (prev) {
                prev->next = v->next;
            } else {
                checker->current_scope->variables = v->next;
            }
            variable_free(v);
            break;
        }
        prev = v;
    }
}

int declare_function_signature(TypeChecker* checker, FuncDeclNode* func) {
    size_t param_count = 0;
    for (ASTNode* p = func->params; p; p = p->next) {
        if (p->type == AST_VAR_DECL) param_count++;
    }

    // Function generics Task 3: push this function's type params BEFORE any
    // type_from_ast call below (param types, return type) so a bare `T` in
    // the signature (including inside `[]T`) resolves instead of erroring
    // "Unknown type 'T'". Popped on every return path of this function —
    // see the matching type_checker_pop_type_params before each `return`.
    size_t saved_tp = checker->tc_fctx.active_type_param_count;
    if (func->type_params) {
        int idx = 0;
        for (ASTNode* tp = func->type_params; tp; tp = tp->next) {
            VarDeclNode* g = (VarDeclNode*)tp;
            // Tier B: resolve the bound (constraint) once per group. It must be
            // an interface — a named interface, or `any` (the 0-method
            // interface). A non-interface bound is rejected here.
            Type* bound = g->type ? constraint_from_ast(checker, g->type) : NULL;
            if (!bound || bound->kind != TYPE_INTERFACE) {
                type_error(checker, func->base.pos,
                           "type constraint must be an interface");
                type_checker_pop_type_params(checker, saved_tp);
                return 0;
            }
            for (size_t i = 0; i < g->name_count; i++)
                type_checker_push_type_param(checker,
                    type_param(g->names[i], idx++, bound));
        }
    }

    // Comptime+generic composition (sub-project 2): the blanket "comptime
    // parameters are not yet supported together with type parameters" wall
    // that used to live here is LIFTED — a function may now declare BOTH
    // `[T]` type params and `comptime` value params (design doc, "Surface &
    // semantics"); `type_check_generic_call` (expression_checker.c) captures
    // the comptime axis at composed call sites, closing the exact gap this
    // wall used to guard against (a generic callee's comptime param falling
    // through as an ordinary runtime int with no compile-time-constant
    // requirement). What remains narrower: a comptime parameter's own
    // DECLARED type must be a plain concrete type — `comptime n T` (typed BY
    // a type parameter, or containing one, e.g. `comptime n []T`) is
    // rejected, because a value whose comptime evaluation depends on the
    // type axis is out of scope for this composition (design doc, decision
    // 1/5). Type params were already pushed above, so a bare `T` here
    // resolves to its TYPE_PARAM Type instead of "Unknown type '<name>'";
    // type_contains_type_param (expression_checker.c, exposed non-static for
    // this reuse) walks the resolved shape structurally rather than the
    // AST, so `comptime n []T` and `comptime n *T` are caught the same way.
    if (func->type_params) {
        for (ASTNode* p = func->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            if (!pd->is_comptime_param || !pd->type) continue;
            Type* pt = type_from_ast(checker, pd->type);
            if (pt && type_contains_type_param(pt)) {
                type_error(checker, p->pos,
                    "comptime parameter type cannot be a type parameter (not yet supported)");
                type_checker_pop_type_params(checker, saved_tp);
                return 0;
            }
        }
    }

    // Comptime value params Task 3 (fix round 1): comptime parameters are
    // rejected on METHOD declarations too, same shape as the generics
    // rejection just above. The monomorphization machinery (codegen.c's
    // skip-guard, monomorphize.c's worklist, call_codegen.c's rewiring) is
    // deliberately scoped to PLAIN functions for now — a comptime-param
    // method would instead take the ordinary single-emission path, where
    // the template body-check's placeholder binding (see the
    // is_comptime_param block in type_check_function_decl below) is baked
    // into any `[n]int` type PERMANENTLY: `func (s S) Fill(comptime n int)`
    // with `var buf [n]int` compiled clean and then panicked at runtime
    // with a 1-element array. Rejecting beats miscompiling. NOTE: this
    // deliberately supersedes the earlier Task 2-era behavior where a
    // comptime-param method's direct call "worked" (with n as a plain
    // runtime parameter) — method specialization is a documented follow-up
    // (reviewed controller decision, Task 3 fix round 1).
    if (func->receiver) {
        for (ASTNode* p = func->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            if (pd->is_comptime_param) {
                type_error(checker, p->pos,
                    "comptime parameters are not yet supported on methods");
                type_checker_pop_type_params(checker, saved_tp);
                return 0;
            }
        }
    }

    // P6 M1 (comptime-wall lift): comptime parameters on a package function
    // ARE now supported (the DECLARATION wall that used to reject them here is
    // gone): (a) a `pkg.Fill(4, ...)` selector call from importing
    // code resolves to the function's EXPORT COPY, which package_export_filter
    // stamps with `func_decl_node` (the template) and `owner_pkg`, so
    // comptime_instantiate (monomorphize.c) gives the instance the symbol
    // `goo_pkg__<path>__<base>__n<v>` and the scope of its own package; (b) a
    // SAME-package INTERNAL comptime call is still rejected, at the recording
    // site (expression_checker.c, gated on the callee's NULL owner_pkg).
    // The runtime-arg-across-packages wall (`must be a compile-time constant`)
    // is unchanged: it fires at the call site (type_check_capture_comptime_arg),
    // not here.

    // Task 2: a variadic parameter (`name ...T`) must be the LAST parameter
    // (Go: "can only use ... with final parameter in list"). Check this
    // BEFORE building param_types below — an earlier variadic param there
    // would otherwise just get its element type silently instead of []T,
    // producing a confusing downstream error instead of a clean rejection.
    {
        size_t idx = 0, last_idx = param_count - 1;
        for (ASTNode* p = func->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            if (pd->is_variadic_param && idx != last_idx) {
                type_error(checker, p->pos,
                           "variadic parameter must be the final parameter");
                type_checker_pop_type_params(checker, saved_tp);
                return 0;
            }
            idx++;
        }
    }

    Type** param_types = NULL;
    int is_variadic = 0;
    // Fix 2: does ANY parameter carry `comptime`? Walked alongside
    // param_types below (methods included — the receiver is never a
    // AST_VAR_DECL param here, so it can't itself be comptime) and stamped
    // onto func_type once built, below.
    int has_comptime_params = 0;
    if (param_count > 0) {
        param_types = xcalloc(param_count, sizeof(Type*));
        size_t idx = 0;
        for (ASTNode* p = func->params; p; p = p->next) {
            if (p->type != AST_VAR_DECL) continue;
            VarDeclNode* pd = (VarDeclNode*)p;
            Type* pt = pd->type ? type_from_ast(checker, pd->type)
                                : type_checker_get_builtin(checker, TYPE_INT32);
            // The BODY sees a variadic param as a slice of the element type
            // (Go's slice-sugar model — NOT C varargs); wrap it here so the
            // signature's param_types[last] is TYPE_SLICE of T. Call sites
            // key off func_type->data.function.is_variadic (set below) to
            // pack trailing args into that slice.
            if (pd->is_variadic_param && pt) {
                pt = type_slice(pt);
                is_variadic = 1;
            }
            if (pd->is_comptime_param) has_comptime_params = 1;
            param_types[idx++] = pt;
        }
    }

    // Function generics Task 4: enforce the Tier A generic-declaration
    // invariants once the signature's param_types are built (and the type
    // params are still pushed onto checker->tc_fctx.active_type_params from above).
    size_t tpn = 0;
    if (func->type_params) {
        tpn = checker->tc_fctx.active_type_param_count - saved_tp;
        // Every type param must appear in a parameter type (inference-only rule).
        int used[32] = {0};
        for (size_t i = 0; i < param_count; i++)
            mark_type_params_used(param_types[i], used, tpn);
        // recover the param-group names for the diagnostic
        {
            int idx = 0;
            for (ASTNode* tp = func->type_params; tp; tp = tp->next) {
                VarDeclNode* g = (VarDeclNode*)tp;
                for (size_t i = 0; i < g->name_count; i++, idx++) {
                    if (!used[idx]) {
                        type_error(checker, func->base.pos,
                            "type parameter %s is never used in a parameter; cannot be inferred",
                            g->names[i]);
                        type_checker_pop_type_params(checker, saved_tp);
                        return 0;
                    }
                }
            }
        }
    }

    Type* return_type = func->return_type
        ? type_from_ast(checker, func->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);
    // Fix round 6 (M-r5c): a declared return type that fails to resolve
    // (type_from_ast has already printed the positioned diagnostic — e.g.
    // "array length must be a constant expression" for `[n]int` in return
    // position, which is signature-scoped and cannot see the body's
    // comptime-param binding) is a pass-1 failure HERE, not a
    // register-with-NULL-return-and-continue: previously the function was
    // registered anyway and pass 2's body check re-resolved the same bad
    // node, printing the identical diagnostic a second time.
    if (func->return_type && !return_type) {
        type_checker_pop_type_params(checker, saved_tp);
        return 0;
    }

    Type* func_type = type_function(param_types, param_count, return_type);
    if (func_type) {
        func_type->data.function.is_variadic = is_variadic;
        func_type->data.function.has_comptime_params = has_comptime_params;
    }
    char* mangled = NULL;
    const char* reg_name = func->name;
    if (func->receiver) {
        VarDeclNode* recv = (VarDeclNode*)func->receiver;
        Type* recv_type = recv->type ? type_from_ast(checker, recv->type) : NULL;
        const char* tn = type_receiver_name(recv_type);
        if (tn) {
            mangled = type_method_mangled_name(tn, func->name);
            if (mangled) reg_name = mangled;
        }
    }
    // type_checker_add_builtin_functions seeds len/cap/append/... into
    // checker->current_scope unconditionally, BEFORE this per-declaration
    // walk runs (type_checker_init_builtins precedes type_check_program's
    // declaration loop) — so a top-level `func len(...)` collides with that
    // builtin Variable in the SAME scope and scope_add_variable below fails
    // before name_is_user_shadowed's call-site gate is ever reached. Evict
    // the seeded builtin here so the user's declaration can take its place.
    // Methods are excluded (mangled names never collide with a bare builtin
    // identifier; name_is_user_shadowed excludes them for the same reason).
    if (!func->receiver && func->name) {
        type_checker_evict_builtin(checker, func->name);
    }
    Variable* func_var = variable_new(reg_name, func_type, func->base.pos);
    free(mangled);  // variable_new copied the name
    if (func_var) {
        func_var->is_initialized = 1;
        // Comptime value params Task 2: back-reference to this FuncDeclNode
        // for EVERY function/method (unlike generic_decl below, which stays
        // NULL for non-generic functions) — the call-argument checker needs
        // it to find each parameter's is_comptime_param flag.
        func_var->func_decl_node = (struct ASTNode*)func;
        // Function generics Task 4: mark this Variable as a generic template
        // so codegen (predeclare AND the declaration loop) can skip it — a
        // template is only ever emitted per concrete instantiation by the
        // monomorphizer (M3), never directly.
        if (func->type_params) {
            func_var->is_generic = 1;
            func_var->generic_decl = (struct ASTNode*)func;
            func_var->type_param_count = tpn;
            func_var->generic_home = checker->current_package;
        }
        if (!scope_add_variable(checker->current_scope, func_var)) {
            type_error(checker, func->base.pos, "Function '%s' already declared", func->name);
            variable_free(func_var);
            type_checker_pop_type_params(checker, saved_tp);
            return 0;
        }
    }
    type_checker_pop_type_params(checker, saved_tp);
    return 1;
}

// gofmt-syntax-b Task 2 (P1.6): structural-only pre-pass that records the
// name of every AST_LABEL_STMT reachable from `stmt` via statement-position
// children ONLY — it never follows an expression field, so it naturally
// never descends into a func-literal body (a closure can only be reached
// from a statement via an expression, e.g. a var-decl initializer or an
// expr-stmt), giving each function/literal its own independent label
// namespace for free, with no explicit boundary check needed. Populates
// checker->tc_fctx.goto_label_names (capped at 64, silently — T1's own label_count
// pass already reports "too many labels" for real overflows) so `goto`,
// checked later in the SAME normal walk this pre-pass runs ahead of, can
// see labels that are declared textually AFTER the goto (forward
// references, legal in Go). Deliberately does not report duplicate-label
// errors or do any type checking — that is unchanged, existing work done
// by the main walk's own AST_LABEL_STMT case (T1) at declaration order.
void type_check_collect_goto_labels(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt) return;
    switch (stmt->type) {
        case AST_BLOCK_STMT: {
            BlockStmtNode* block = (BlockStmtNode*)stmt;
            for (ASTNode* s = block->statements; s; s = s->next) {
                type_check_collect_goto_labels(checker, s);
            }
            return;
        }
        case AST_IF_STMT: {
            IfStmtNode* iff = (IfStmtNode*)stmt;
            type_check_collect_goto_labels(checker, iff->then_stmt);
            type_check_collect_goto_labels(checker, iff->else_stmt);
            return;
        }
        case AST_IF_LET_STMT: {
            IfLetStmtNode* il = (IfLetStmtNode*)stmt;
            type_check_collect_goto_labels(checker, il->then_stmt);
            type_check_collect_goto_labels(checker, il->else_stmt);
            return;
        }
        case AST_FOR_STMT: {
            ForStmtNode* f = (ForStmtNode*)stmt;
            type_check_collect_goto_labels(checker, f->body);
            return;
        }
        case AST_SWITCH_STMT: {
            SwitchStmtNode* sw = (SwitchStmtNode*)stmt;
            for (ASTNode* c = sw->cases; c; c = c->next) {
                CaseClauseNode* clause = (CaseClauseNode*)c;
                for (ASTNode* s = clause->body; s; s = s->next) {
                    type_check_collect_goto_labels(checker, s);
                }
            }
            return;
        }
        case AST_TYPE_SWITCH: {
            TypeSwitchNode* ts = (TypeSwitchNode*)stmt;
            for (ASTNode* c = ts->cases; c; c = c->next) {
                TypeCaseNode* clause = (TypeCaseNode*)c;
                for (ASTNode* s = clause->body; s; s = s->next) {
                    type_check_collect_goto_labels(checker, s);
                }
            }
            return;
        }
        case AST_SELECT_STMT: {
            SelectStmtNode* sel = (SelectStmtNode*)stmt;
            for (ASTNode* c = sel->cases; c; c = c->next) {
                SelectCaseNode* clause = (SelectCaseNode*)c;
                for (ASTNode* s = clause->body; s; s = s->next) {
                    type_check_collect_goto_labels(checker, s);
                }
            }
            return;
        }
        case AST_UNSAFE_STMT: {
            UnsafeStmtNode* u = (UnsafeStmtNode*)stmt;
            type_check_collect_goto_labels(checker, u->body);
            return;
        }
        case AST_ARENA_BLOCK: {
            // arena-goto fix: push this block onto the shared arena_chain
            // scratch stack (types.h doc comment) for the duration of the
            // body walk, so any AST_LABEL_STMT reached inside records this
            // block (and its ancestors) as part of its arena-nesting path.
            ArenaBlockNode* a = (ArenaBlockNode*)stmt;
            int pushed = checker->tc_fctx.arena_chain_depth < 16;
            if (pushed) {
                checker->tc_fctx.arena_chain[checker->tc_fctx.arena_chain_depth] = a;
                checker->tc_fctx.arena_chain_depth++;
            }
            type_check_collect_goto_labels(checker, a->body);
            if (pushed) checker->tc_fctx.arena_chain_depth--;
            return;
        }
        case AST_COMPTIME_BLOCK: {
            ComptimeBlockNode* c = (ComptimeBlockNode*)stmt;
            type_check_collect_goto_labels(checker, c->body);
            return;
        }
        case AST_LABEL_STMT: {
            LabelStmtNode* label = (LabelStmtNode*)stmt;
            int already = 0;
            for (size_t i = 0; i < checker->tc_fctx.goto_label_count; i++) {
                if (checker->tc_fctx.goto_label_names[i] && label->name &&
                    strcmp(checker->tc_fctx.goto_label_names[i], label->name) == 0) {
                    already = 1;
                    break;
                }
            }
            if (!already && checker->tc_fctx.goto_label_count < 64) {
                // arena-goto fix: snapshot the CURRENT arena_chain (this
                // label's arena-nesting path) alongside its name — see
                // types.h's goto_label_arena_chain doc comment. Same index
                // as the name just below, so goto_label_arena_depth[i]/
                // goto_label_arena_chain[i] always correspond to
                // goto_label_names[i].
                size_t idx = checker->tc_fctx.goto_label_count;
                size_t depth = checker->tc_fctx.arena_chain_depth;
                if (depth > 16) depth = 16;  // defensive; cannot happen (push caps at 16)
                for (size_t k = 0; k < depth; k++) {
                    checker->tc_fctx.goto_label_arena_chain[idx][k] = checker->tc_fctx.arena_chain[k];
                }
                checker->tc_fctx.goto_label_arena_depth[idx] = depth;
                checker->tc_fctx.goto_label_names[checker->tc_fctx.goto_label_count++] = label->name;
            }
            type_check_collect_goto_labels(checker, label->stmt);
            return;
        }
        default:
            return;  // no statement-position children to walk
    }
}

int type_check_function_decl(TypeChecker* checker, ASTNode* decl) {
    if (!checker || !decl || decl->type != AST_FUNC_DECL) return 0;

    FuncDeclNode* func = (FuncDeclNode*)decl;

    // Function generics Task 3: push this function's type params before the
    // return-type lookup just below (may reference `T`) and before the body
    // is checked. Symmetric with declare_function_signature's push; popped
    // right before this function's own `return result` below.
    size_t saved_tp = checker->tc_fctx.active_type_param_count;
    if (func->type_params) {
        int idx = 0;
        for (ASTNode* tp = func->type_params; tp; tp = tp->next) {
            VarDeclNode* g = (VarDeclNode*)tp;
            // Tier B: resolve the bound so the body-check pass sees the same
            // constraint declare_function_signature already validated (and
            // pushed for the signature pass). The signature pass already
            // rejected a non-interface bound before the body is ever checked,
            // so resolving it again here cannot fail.
            Type* bound = g->type ? constraint_from_ast(checker, g->type) : NULL;
            for (size_t i = 0; i < g->name_count; i++)
                type_checker_push_type_param(checker,
                    type_param(g->names[i], idx++, bound));
        }
    }

    // Body-checking pass only. The function's signature (its scope Variable, and
    // for a method its receiver mangling) was already registered by pass 1 of
    // the declaration walk (declare_function_signature) — re-registering here
    // would report a forward-referenceable function as a duplicate of its own
    // entry. We only need the return type for the body's return context.
    Type* return_type = func->return_type
        ? type_from_ast(checker, func->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);

    // Create new scope for function
    scope_push(checker);
    // Closures Task 2: mark this as a function-boundary scope so a nested
    // func literal's identifier resolution (type_check_identifier,
    // expression_checker.c) can detect crossing OUT of it as a capture.
    checker->current_scope->is_function_boundary = 1;

    // Track the return type so context-sensitive builtins (e.g. error()) can
    // look it up without walking the AST upward.
    Type* saved_return_type = checker->current_return_type;
    checker->current_return_type = return_type;

    // Add function parameters to the function scope
    if (func->params) {
        ASTNode* param = func->params;
        while (param) {
            if (param->type == AST_VAR_DECL) {
                VarDeclNode* param_decl = (VarDeclNode*)param;
                
                // Get parameter type
                Type* param_type = NULL;
                if (param_decl->type) {
                    param_type = type_from_signature(checker, param_decl->type);
                } else {
                    param_type = type_checker_get_builtin(checker, TYPE_INT32); // Default type
                }
                // Task 2: the body sees a variadic param as []T, matching the
                // signature built by declare_function_signature above.
                if (param_decl->is_variadic_param && param_type) {
                    param_type = type_slice(param_type);
                }

                if (param_type) {
                    for (size_t i = 0; i < param_decl->name_count; i++) {
                        // The parser names an unnamed receiver `_`. The body
                        // cannot read that name.
                        if (strcmp(param_decl->names[i], "_") == 0) { continue; }
                        Variable* param_var = variable_new(param_decl->names[i], param_type, param_decl->base.pos);
                        if (param_var) {
                            param_var->is_initialized = 1; // Parameters are always initialized
                            // Closures Task 2: backref to the declaring
                            // VarDeclNode so a capture of this param can
                            // stamp is_captured for codegen's promotion pass.
                            param_var->decl_node = (struct ASTNode*)param_decl;

                            // Comptime value params Task 3: bind the SAME
                            // fields `comptime const` sets (type_check_const_decl,
                            // above) so goo_fold_const_int_ctx resolves this
                            // param inside the body — e.g. `var buf [n]int`'s
                            // length, or any other compile-time-constant use.
                            // This is the TEMPLATE body-check pass (run once,
                            // before any call site is known): a placeholder
                            // value is all that's needed here for type
                            // validity. The monomorphizer
                            // (codegen_generate_comptime_function_instance,
                            // monomorphize.c) rebinds this same field set to
                            // the REAL per-instance value on its own copy of
                            // this Variable during codegen, which is what
                            // the emitted array length/constant actually
                            // uses — this placeholder never reaches codegen.
                            if (param_decl->is_comptime_param) {
                                param_var->has_const_int_value = 1;
                                param_var->const_int_value = 1;
                                param_var->const_int_sign = GOO_CONST_NONNEG;
                                param_var->comptime_value = comptime_value_new(COMPTIME_VALUE_INT);
                                if (param_var->comptime_value) {
                                    param_var->comptime_value->int_value = 1;
                                }
                            }

                            scope_add_variable(checker->current_scope, param_var);
                        }
                    }
                }
            }
            param = param->next;
        }
    }

    // Named return parameters (P3-5): register each named result as a
    // zero-initialized in-scope local so the body can assign to it
    // (`x = ...`) and a bare `return` is valid. The parser encodes named
    // results as an inline StructTypeNode whose fields carry the user
    // names; anonymous tuple results use synthetic `_N` names (skipped).
    for (ASTNode* f = result_list_fields(func->return_type); f; f = f->next) {
        if (f->type != AST_VAR_DECL) continue;
        VarDeclNode* fd = (VarDeclNode*)f;
        if (fd->name_count == 0 || !fd->names) continue;
        if (is_synthetic_result_name(fd->names[0])) continue;
        Type* ft = fd->type ? type_from_signature(checker, fd->type) : NULL;
        if (!ft) continue;
        Variable* rv = variable_new(fd->names[0], ft, fd->base.pos);
        if (rv) {
            rv->is_initialized = 1;  // zero-initialized per Go semantics
            // Closures Task 2: backref for capture stamping (see the
            // param loop above).
            rv->decl_node = (struct ASTNode*)fd;
            scope_add_variable(checker->current_scope, rv);
        }
    }

    // Codegen-hardening R1-TC: labels/goto-labels are function-scoped —
    // start this function's body with empty registries (save/restore, not a
    // bare reset, so a func-literal body-check nested INSIDE another
    // function's body-check — reachable only via mutual recursion through
    // the AST, not in practice today, but symmetric with
    // current_return_type's own save/restore just above) can never leak
    // into or out of this function. tc_fctx_save snapshots the WHOLE
    // per-function scratch struct in one assignment (active_type_params is
    // ALREADY pushed above and untouched by tc_fctx_reset, so restoring it
    // here is a no-op — the real unwind is type_checker_pop_type_params
    // below); tc_fctx_reset zeroes label_count/goto_label_count only (see
    // its own doc comment, types.h) — arena_chain_depth needs no explicit
    // reset here, unlike at a func-literal boundary, since it is already 0
    // between sibling top-level functions.
    TcFunctionContext saved_tcfctx;
    tc_fctx_save(&saved_tcfctx, &checker->tc_fctx);
    tc_fctx_reset(&checker->tc_fctx);
    if (func->body) {
        type_check_collect_goto_labels(checker, func->body);
    }

    // gofmt-syntax-b Task 3: a function body starts OUTSIDE any switch/
    // select clause, regardless of what construct (if any) lexically
    // encloses this function declaration — save/restore mirrors
    // label_count's own independent-namespace convention directly above.
    FallthroughContext saved_fallthrough_ctx = checker->fallthrough_ctx;
    checker->fallthrough_ctx = FALLTHROUGH_CTX_NONE;

    // Type check function body
    int result = 1;
    if (func->body) {
        const ASTNode* saved_user = init_order_enter(checker, decl);
        result = type_check_statement(checker, func->body);
        (void)init_order_enter(checker, saved_user);
    }

    // P2.4: missing-return analysis. Only a value-returning function needs
    // its body to end in a terminating statement (Go: a void function may
    // always fall off the end) — checked only once the body itself passed
    // ordinary type-checking, so a genuine type error inside the body is
    // reported instead of being masked by this diagnostic. Positioned at
    // func->body's own pos, which get_current_position() (parser_actions.c)
    // stamps at the `LBRACE statement_list RBRACE` reduction — i.e. at (or
    // immediately after) the function's closing brace. This makes codegen's
    // ret-zero fallback (function_codegen.c, "Add return if missing")
    // unreachable for well-typed user code — that fallback itself is
    // intentionally left in place (load-bearing for the terminator-blind
    // LLVM plumbing), not removed by this task.
    if (result && func->body && return_type && return_type->kind != TYPE_VOID) {
        if (!stmt_is_terminating(func->body)) {
            type_error(checker, func->body->pos, "missing return");
            result = 0;
        }
    }

    checker->fallthrough_ctx = saved_fallthrough_ctx;
    tc_fctx_restore(&checker->tc_fctx, &saved_tcfctx);
    checker->current_return_type = saved_return_type;
    scope_pop(checker);
    type_checker_pop_type_params(checker, saved_tp);
    return result;
}
