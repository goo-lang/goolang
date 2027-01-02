#include "codegen.h"
#include "src/codegen/generic_instance.h"
#include "src/codegen/instance_names.h"
#include "src/codegen/package_values.h"
#include "src/codegen/symbols.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Task 9: stamp one concrete instantiation. See the doc comment at the
// declaration (include/codegen.h) for the two-substitution contract; the
// non-LLVM stub build has neither `active_subst`/`symbol_override` on
// CodeGenerator nor a real codegen_generate_function_decl to reuse, so it
// just reports failure (mirrors codegen_generate_function_decl's own
// !LLVM_AVAILABLE stub branch, function_codegen.c).
//
// Comptime+generic composition (sub-project 2), decision 4: `comptime_values`/
// `comptime_value_n` are this SAME generator's second, independently
// save/restored axis — see the declaration's doc comment (codegen.h) for the
// full rationale on why 0/NULL is exactly today's generic-only behavior.
int codegen_generate_function_instance(CodeGenerator* codegen, TypeChecker* checker,
                                       FuncDeclNode* tmpl, const char* sym,
                                       Type** args, size_t n,
                                       const int64_t* comptime_values, size_t comptime_value_n) {
#if !LLVM_AVAILABLE
    (void)tmpl; (void)sym; (void)args; (void)n; (void)comptime_values; (void)comptime_value_n;
    codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !tmpl || !sym) return 0;

    // Requirement 1 (checker side): push tmpl's type-param names onto the
    // checker's active-type-param stack, index-matched exactly like
    // declare_function_signature's own push (src/types/type_checker.c) — the
    // SAME construction, `type_param(name, idx++, bound)` per name across
    // every type-param group, `bound` re-resolved from the group's AST
    // constraint node exactly as declare_function_signature does. This does
    // NOT bind a concrete type; it lets a raw AST type node inside the
    // template that calls type_from_ast(checker, ...) on a bare param name
    // (e.g. the return-type node re-resolved at function_codegen.c's
    // codegen_generate_function_decl, independently of the Variable's
    // already-typed signature) resolve to a TYPE_PARAM instead of erroring
    // "Unknown type 'T'".
    //
    // Function generics Tier B: the bound MUST be carried here (not NULL) —
    // codegen re-invokes type_check_* on template body expressions during
    // this instance's codegen (e.g. call_codegen.c's method-call block
    // needs a bounded-T method call's type to compute the call's return
    // ValueInfo), and type_check_selector_expr's TYPE_PARAM branch only
    // resolves a method against the bound's interface method set — a NULL
    // bound sends it to the "Selector on non-struct" rejection instead,
    // which starves the return value of its Type and crashes downstream
    // codegen (LLVMTypeOf on a NULL value). Popped unconditionally before
    // returning, on every path, so a failed instantiation can't leak type
    // params into whatever the worklist stamps next.
    size_t saved_tp = checker->tc_fctx.active_type_param_count;
    {
        int idx = 0;
        for (ASTNode* tp = tmpl->type_params; tp; tp = tp->next) {
            VarDeclNode* g = (VarDeclNode*)tp;
            Type* bound = g->type ? constraint_from_ast(checker, g->type) : NULL;
            for (size_t i = 0; i < g->name_count; i++)
                type_checker_push_type_param(checker,
                    type_param(g->names[i], idx++, bound));
        }
    }

    // Requirement 1 (codegen side): the VALUE binding. codegen_type_to_llvm's
    // TYPE_PARAM case (Task 8) resolves a TYPE_PARAM's index through
    // active_subst to the concrete arg — this is what actually lowers `T` to
    // e.g. `i64` for the signature/body the checker-side push above merely
    // allowed to be looked up as a TYPE_PARAM in the first place.
    Type** saved_subst = codegen->active_subst;
    size_t saved_subst_n = codegen->active_subst_n;
    const char* saved_override = codegen->symbol_override;
    codegen->active_subst = args;
    codegen->active_subst_n = n;
    // Requirement — the rename: forces the emitted LLVM symbol to `sym`
    // (e.g. `Id__int64`) instead of the template's bare name, so the same
    // FuncDeclNode can be lowered more than once under distinct symbols.
    codegen->symbol_override = sym;

    // Comptime+generic composition (sub-project 2), decision 4: install the
    // comptime axis alongside active_subst/symbol_override above — SAME
    // save/restore discipline, unconditional (installed even when
    // comptime_value_n == 0, which is exactly the ambient NULL/0 these
    // fields already carry between top-level instantiations, since this
    // generator and codegen_generate_comptime_function_instance never run
    // reentrantly/overlapping — see mono_instantiate's children-before-
    // parent ordering). This is what lets a composed instance's `[n]T`
    // re-derivation (function_codegen.c, composite_codegen.c) and the
    // comptime-param mirror-scope rebinding (function_codegen.c) — both
    // gated purely on active_comptime_value_n > 0 — see THIS instance's
    // values, verified not reimplemented: neither of those call sites is
    // touched by this task.
    const int64_t* saved_comptime_values = codegen->active_comptime_values;
    size_t saved_comptime_value_n = codegen->active_comptime_value_n;
    codegen->active_comptime_values = comptime_values;
    codegen->active_comptime_value_n = comptime_value_n;

    // codegen_generate_function_decl is called DIRECTLY here (not through
    // codegen_generate_declaration), so the Task 4 "skip generic template"
    // guard — `if (((FuncDeclNode*)decl)->type_params) return 1;` in
    // codegen_generate_declaration (codegen.c) — is never reached; that
    // guard exists precisely to stop the ordinary declaration loop from
    // emitting the template directly, not to block this deliberate
    // per-instance call.
    int ok = codegen_generate_function_decl(codegen, checker, (ASTNode*)tmpl);

    codegen->active_comptime_values = saved_comptime_values;
    codegen->active_comptime_value_n = saved_comptime_value_n;
    codegen->symbol_override = saved_override;
    codegen->active_subst = saved_subst;
    codegen->active_subst_n = saved_subst_n;
    type_checker_pop_type_params(checker, saved_tp);

    return ok;
#endif
}

// Comptime value params Task 3: stamp one concrete comptime instantiation.
// See the doc comment at the declaration (codegen.h) for the substitution
// contract. Mirrors codegen_generate_function_instance above (Task 9's
// type-arg axis) but installs codegen->active_comptime_values(_n) instead of
// active_subst — a comptime-param function is never generic (Task 2 rejects
// `comptime` on a type-param'd function), so `tmpl->type_params` is always
// NULL and there is no active-type-param stack push to mirror here. The
// non-LLVM stub build has neither field on CodeGenerator nor a real
// codegen_generate_function_decl to reuse, so it just reports failure
// (mirrors codegen_generate_function_instance's own !LLVM_AVAILABLE stub
// branch above).
int codegen_generate_comptime_function_instance(CodeGenerator* codegen, TypeChecker* checker,
                                                 FuncDeclNode* tmpl, const char* sym,
                                                 const int64_t* values, size_t n) {
#if !LLVM_AVAILABLE
    (void)tmpl; (void)sym; (void)values; (void)n;
    codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !tmpl || !sym) return 0;

    const int64_t* saved_values = codegen->active_comptime_values;
    size_t saved_n = codegen->active_comptime_value_n;
    const char* saved_override = codegen->symbol_override;
    codegen->active_comptime_values = values;
    codegen->active_comptime_value_n = n;
    // Forces the emitted LLVM symbol to `sym` (e.g. `fill__n4`) instead of
    // the template's bare name — see codegen_generate_function_instance's
    // identical use just above for the full rationale.
    codegen->symbol_override = sym;

    // Called DIRECTLY (not through codegen_generate_declaration) for the
    // same reason codegen_generate_function_instance is: the Task 4 /
    // comptime "skip bare emission" guards living in
    // codegen_generate_declaration exist to stop the ORDINARY declaration
    // loop from emitting the template directly, not to block this
    // deliberate per-instance call.
    int ok = codegen_generate_function_decl(codegen, checker, (ASTNode*)tmpl);

    codegen->symbol_override = saved_override;
    codegen->active_comptime_values = saved_values;
    codegen->active_comptime_value_n = saved_n;

    return ok;
#endif
}

// Task 10 (Part A — transitivity): does any of args[0..n) still contain an
// unbound TYPE_PARAM anywhere in its structure? Two uses below: (1) filter checker->instantiations down to only the
// CONCRETE seeds at worklist start — a symbolic entry (e.g. `Id`'s call
// recorded from inside `Twice`'s still-uninstantiated body, bound to
// `Twice`'s own TYPE_PARAM rather than a real type) would hand
// codegen_generate_function_instance an unbound TYPE_PARAM, which
// codegen_type_to_llvm treats as an internal error (Task 8) — such entries
// are instead rediscovered CONCRETELY once their enclosing template is
// itself dequeued (see the nested-call walk below); (2) verify a nested
// call's just-substituted args are fully concrete before enqueuing it.
static int args_contain_typeparam(Type* const* args, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (type_contains_type_param(args[i])) {
            return 1;
        }
    }
    return 0;
}

// One discovered call site (an AST_CALL_EXPR with type_arg_count > 0) inside
// a generic template body, collected by collect_generic_calls below. A
// throwaway singly-linked list, freed by mono_free_calls right after each
// dequeued worklist item's nested-call discovery pass.
typedef struct MonoCallRef {
    CallExprNode* call;
    struct MonoCallRef* next;
} MonoCallRef;

static void mono_push_call(MonoCallRef** head, CallExprNode* call) {
    MonoCallRef* n = xmalloc(sizeof(MonoCallRef));
    if (!n) return; // best-effort: OOM here just misses this call site, not a crash
    n->call = call;
    n->next = *head;
    *head = n;
}

// The function that a collected call names, or NULL.
static Variable* nested_callee(TypeChecker* checker, const CallExprNode* call) {
    if (call->type_arg_count > 0U) {
        return codegen_generic_callee(checker, call);
    }
    ASTNode* function = call->function;
    const IdentifierNode* callee = codegen_call_ident_callee(function);
    return callee ? type_checker_lookup_variable(checker, callee->name) : NULL;
}

static void mono_free_calls(MonoCallRef* head) {
    while (head) {
        MonoCallRef* next = head->next;
        free(head);
        head = next;
    }
}

// Task 10 (Part A): a minimal recursive AST walker collecting every
// AST_CALL_EXPR with type_arg_count > 0 reachable from `node` (a single node
// or a next-chained statement/expression list). No shared project-wide AST
// visitor exists to reuse (grepped the tree before writing this). Descends
// every statement/expression kind a Tier-A generic body can plausibly
// contain; an unhandled kind (type nodes, GPU/WASM/contract-only nodes,
// etc.) is a silent no-descend rather than an error — missing a nested
// generic call there only means it is not pre-stamped, which surfaces as a
// NULL callee at Part B's call-rewiring site (call_codegen.c), not a silent
// miscompile.
static void collect_generic_calls(ASTNode* node, MonoCallRef** out) {
    for (ASTNode* n = node; n; n = n->next) {
        switch (n->type) {
            case AST_BLOCK_STMT:
                collect_generic_calls(((BlockStmtNode*)n)->statements, out);
                break;
            case AST_EXPR_STMT:
                collect_generic_calls(((ExprStmtNode*)n)->expr, out);
                break;
            case AST_IF_STMT: {
                IfStmtNode* s = (IfStmtNode*)n;
                collect_generic_calls(s->condition, out);
                collect_generic_calls(s->then_stmt, out);
                collect_generic_calls(s->else_stmt, out);
                break;
            }
            case AST_IF_LET_STMT: {
                IfLetStmtNode* s = (IfLetStmtNode*)n;
                collect_generic_calls(s->nullable_expr, out);
                collect_generic_calls(s->then_stmt, out);
                collect_generic_calls(s->else_stmt, out);
                break;
            }
            case AST_FOR_STMT: {
                ForStmtNode* s = (ForStmtNode*)n;
                collect_generic_calls(s->init, out);
                collect_generic_calls(s->condition, out);
                collect_generic_calls(s->post, out);
                collect_generic_calls(s->range_expr, out);
                collect_generic_calls(s->body, out);
                break;
            }
            case AST_RETURN_STMT:
                collect_generic_calls(((ReturnStmtNode*)n)->values, out);
                break;
            case AST_DEFER_STMT:
                collect_generic_calls(((DeferStmtNode*)n)->call, out);
                break;
            case AST_GO_STMT:
                collect_generic_calls(((GoStmtNode*)n)->call, out);
                break;
            case AST_SELECT_STMT:
                collect_generic_calls(((SelectStmtNode*)n)->cases, out);
                break;
            case AST_SELECT_CASE: {
                SelectCaseNode* s = (SelectCaseNode*)n;
                collect_generic_calls(s->comm, out);
                collect_generic_calls(s->body, out);
                break;
            }
            case AST_SWITCH_STMT: {
                SwitchStmtNode* s = (SwitchStmtNode*)n;
                collect_generic_calls(s->tag, out);
                collect_generic_calls(s->cases, out);
                break;
            }
            case AST_CASE_CLAUSE: {
                CaseClauseNode* s = (CaseClauseNode*)n;
                collect_generic_calls(s->exprs, out);
                collect_generic_calls(s->body, out);
                break;
            }
            case AST_TYPE_SWITCH: {
                TypeSwitchNode* s = (TypeSwitchNode*)n;
                collect_generic_calls(s->expr, out);
                collect_generic_calls(s->cases, out);
                break;
            }
            case AST_TYPE_CASE:
                collect_generic_calls(((TypeCaseNode*)n)->body, out);
                break;
            case AST_UNSAFE_STMT:
                collect_generic_calls(((UnsafeStmtNode*)n)->body, out);
                break;
            case AST_COMPTIME_BLOCK:
                collect_generic_calls(((ComptimeBlockNode*)n)->body, out);
                break;
            case AST_VAR_DECL:
                collect_generic_calls(((VarDeclNode*)n)->values, out);
                break;
            case AST_CONST_DECL:
                collect_generic_calls(((ConstDeclNode*)n)->values, out);
                break;
            case AST_MULTI_ASSIGN:
                collect_generic_calls(((MultiAssignNode*)n)->values, out);
                break;
            case AST_CALL_EXPR: {
                CallExprNode* c = (CallExprNode*)n;
                // Comptime value params Task 3 (fix round 1): comptime call
                // sites (comptime_value_arg_count > 0) are collected
                // alongside generic ones — both consumers (mono_instantiate
                // and comptime_instantiate below) filter for the axis they
                // handle, and each recurses into the OTHER axis's helper for
                // a nested cross-axis call. Reading comptime_value_arg_count
                // here is safe: this walker only ever runs over the body of
                // a successfully type-checked template, so every call node
                // reachable from it has had its first type_check_call_expr
                // visit (which establishes the field — see ast.h).
                if (c->type_arg_count > 0 || c->comptime_value_arg_count > 0)
                    mono_push_call(out, c);
                collect_generic_calls(c->function, out);
                collect_generic_calls(c->args, out);
                break;
            }
            case AST_INDEX_EXPR: {
                IndexExprNode* e = (IndexExprNode*)n;
                collect_generic_calls(e->expr, out);
                collect_generic_calls(e->index, out);
                break;
            }
            case AST_SLICE_INDEX_EXPR: {
                SliceIndexExprNode* e = (SliceIndexExprNode*)n;
                collect_generic_calls(e->expr, out);
                collect_generic_calls(e->low, out);
                collect_generic_calls(e->high, out);
                break;
            }
            case AST_SELECTOR_EXPR:
                collect_generic_calls(((SelectorExprNode*)n)->expr, out);
                break;
            case AST_BINARY_EXPR: {
                BinaryExprNode* e = (BinaryExprNode*)n;
                collect_generic_calls(e->left, out);
                collect_generic_calls(e->right, out);
                break;
            }
            case AST_UNARY_EXPR:
                collect_generic_calls(((UnaryExprNode*)n)->operand, out);
                break;
            case AST_POSTFIX_EXPR:
                collect_generic_calls(((PostfixExprNode*)n)->operand, out);
                break;
            case AST_TRY_EXPR:
                collect_generic_calls(((TryExprNode*)n)->expr, out);
                break;
            case AST_CATCH_EXPR: {
                CatchExprNode* e = (CatchExprNode*)n;
                collect_generic_calls(e->expr, out);
                collect_generic_calls(e->catch_body, out);
                break;
            }
            case AST_ADDR_OF:
                collect_generic_calls(((AddrOfNode*)n)->operand, out);
                break;
            case AST_PTR_DEREF:
                collect_generic_calls(((PtrDerefNode*)n)->pointer, out);
                break;
            case AST_TYPE_ASSERT_EXPR:
            case AST_TYPE_ASSERT:
                collect_generic_calls(((TypeAssertNode*)n)->expr, out);
                break;
            case AST_PAREN_EXPR: { // map literal — see MapLitNode's doc comment, ast.h
                MapLitNode* m = (MapLitNode*)n;
                collect_generic_calls(m->keys, out);
                collect_generic_calls(m->values, out);
                break;
            }
            case AST_SLICE_EXPR: // slice literal — see SliceLitNode's doc comment, ast.h
                collect_generic_calls(((SliceLitNode*)n)->elements, out);
                break;
            case AST_ARRAY_LITERAL:
                collect_generic_calls(((ArrayLitNode*)n)->elements, out);
                break;
            case AST_KEYED_ELEMENT: {
                KeyedElementNode* e = (KeyedElementNode*)n;
                collect_generic_calls(e->key, out);
                collect_generic_calls(e->value, out);
                break;
            }
            case AST_STRUCT_LITERAL:
                collect_generic_calls(((StructLiteralNode*)n)->field_values, out);
                break;
            case AST_FUNC_LIT:
                collect_generic_calls(((FuncLitNode*)n)->body, out);
                break;
            case AST_SLICE_CONVERSION:
                collect_generic_calls(((SliceConvNode*)n)->operand, out);
                break;
            default:
                break; // identifiers/literals/type nodes: no children to descend
        }
    }
}

// Every mangled symbol this monomorphization run has either fully stamped OR
// started stamping (see mono_instantiate: added BEFORE recursing into a
// template's own nested dependencies). Doubles as both the dedup set (skip a
// repeated {fn,args} record) and the cycle guard (a self- or mutually-
// recursive generic instantiation is found already-in-flight here and
// treated as a no-op rather than recursing forever — see mono_instantiate's
// doc comment for why that is safe).
typedef struct MonoSeen {
    char* sym;
    struct MonoSeen* next;
} MonoSeen;

static int mono_seen_has(MonoSeen* seen, const char* sym) {
    for (; seen; seen = seen->next) {
        if (strcmp(seen->sym, sym) == 0) return 1;
    }
    return 0;
}

// Defensive bound on the number of DISTINCT {template,args} instantiations a
// single compile may produce, guarding against pathological/runaway generic
// recursion (e.g. a mutual-generic chain that keeps minting new concrete
// type instantiations). Not expected to bind on any real Tier-A program.
#define MONO_INSTANTIATION_CAP 4096

// Comptime value params Task 3 (fix round 1): forward declaration — the two
// instantiators recurse into each other for nested CROSS-axis calls (a
// generic instance body calling `fill(4, x)`, or a comptime instance body
// calling `Id[int](x)`), so mono_instantiate below needs to see this before
// its own definition. Defined after mono_instantiate.
static int comptime_instantiate(CodeGenerator* codegen, TypeChecker* checker,
                                MonoSeen** seen, size_t* stamped_count,
                                Variable* fn_var, const int64_t* values, size_t n);

// Task 10 (Part A): recursively ensure `tmpl_var` is instantiated under
// `args`/`n`, instantiating every nested generic-calls-generic dependency
// FIRST — children before parents — so each nested instance's LLVM symbol
// already exists by the time this template's OWN body (which calls it by
// name) is actually emitted by the codegen_generate_function_instance call
// at the bottom. This ordering is why recursion (not a FIFO worklist) is
// used: a breadth-first queue that discovers-then-enqueues a nested item and
// only stamps it on a LATER iteration would stamp the OUTER template first,
// leaving its nested callee's symbol missing when the outer body is
// emitted — Part B's call-rewiring (call_codegen.c) would then find no
// matching LLVMGetNamedFunction and silently fall through to the ordinary
// bare-name lookup, which fails ("Undefined identifier") since the generic
// template itself is never emitted under its bare name (Task 4). Discovery
// itself (the AST walk + type_substitute below) never touches the LLVM
// builder, so recursing into it before this item's own stamp call is always
// safe regardless of builder position.
//
// `owns_args` distinguishes a SEEDED call (args borrowed from a
// checker->instantiations record, owned by the TypeChecker — must NOT be
// freed here) from a nested-discovery call (args freshly malloc'd by the
// type_substitute loop below — owned by this call, freed before returning).
//
// `seen` is marked for this {tmpl_var,args} BEFORE recursing into nested
// discovery: a self-recursive generic call (`Fact(n-1)` inside `Fact[T]`,
// same T) resolves to the SAME {tmpl_var,args} tuple currently being
// processed, is found already-in-flight, and is skipped as a no-op here —
// which is correct, not a miss, because codegen_generate_function_instance /
// codegen_generate_function_decl declare the LLVM function value (via
// symbol_override) BEFORE emitting its body, exactly like any other
// recursive function; the self-call resolves once that body is actually
// emitted, by the same Part B lookup every other call site uses.
//
// Comptime+generic composition (sub-project 2), decision 7: `comptime_values`/
// `comptime_value_n` extend this SAME recursive instantiator (rather than a
// parallel combined copy) to cover a composed {template, type-args,
// comptime-values} tuple — 0/NULL (every pre-existing call site) is exactly
// today's generic-only tuple, so this is additive: the mangling switches to
// the combined form only when comptime_value_n > 0 (codegen_mangle_instance
// byte-for-byte otherwise), and the final stamp call below forwards the pair
// straight through to codegen_generate_function_instance's own extended
// payload. `comptime_values` is always BORROWED here (owned by a
// checker->instantiations record or a nested call node's
// comptime_value_args — see GenericInstantiation/CallExprNode's own doc
// comments) and never freed by this function, mirroring comptime_instantiate
// below one axis over.
static int mono_instantiate(CodeGenerator* codegen, TypeChecker* checker,
                             MonoSeen** seen, size_t* stamped_count,
                             Variable* tmpl_var, Type** args, size_t n,
                             int owns_args,
                             const int64_t* comptime_values, size_t comptime_value_n) {
    char* sym = codegen_generic_symbol(tmpl_var, args, n, comptime_values, comptime_value_n);
    if (LLVMGetNamedFunction(codegen->module, sym) || mono_seen_has(*seen, sym)) {
        free(sym);
        if (owns_args) free(args);
        return 1; // already stamped, or already in flight (cycle guard) — no-op
    }
    if (*stamped_count >= MONO_INSTANTIATION_CAP) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                      "monomorphization exceeded instantiation cap (possible runaway generic recursion)");
        free(sym);
        if (owns_args) free(args);
        return 0;
    }
    (*stamped_count)++;

    MonoSeen* sn = xmalloc(sizeof(MonoSeen));
    if (!sn) {
        free(sym);
        if (owns_args) free(args);
        return 0;
    }
    sn->sym = sym; // ownership moves to the seen list; freed once by the top-level driver
    sn->next = *seen;
    *seen = sn;

    FuncDeclNode* tmpl = (FuncDeclNode*)tmpl_var->generic_decl;

    // The body names the declarations of the package of the function, and so do the nested calls.
    Package* home = tmpl_var->generic_home;
    const bool enters_home = home && (home != checker->current_package);
    PackageOuter outer = {0};
    if (enters_home) {
        outer = codegen_enter_package(codegen, checker, home);
    }

    MonoCallRef* calls = NULL;
    collect_generic_calls(tmpl->body, &calls);
    int ok = 1;
    for (MonoCallRef* nc = calls; nc && ok; nc = nc->next) {
        CallExprNode* ncall = nc->call;
        Variable* nested_var = nested_callee(checker, ncall);

        // Comptime+generic composition (sub-project 2), decision 7: a nested
        // COMBINED call (`kernel(4, x)` from inside another template's body,
        // where `kernel` itself declares both axes) — checked BEFORE the
        // pure-comptime branch below, since that branch's own guard
        // (`comptime_value_arg_count > 0`) would otherwise also match a
        // combined call and misroute it through comptime_instantiate under
        // the WRONG (comptime-only) mangled symbol. Type args are
        // substituted under the enclosing env exactly like the pure-generic
        // case below (same `type_substitute` + `args_contain_typeparam`
        // concreteness check); comptime values are always literal by
        // construction (transitive forwarding through a non-comptime-const
        // expression is rejected at type-check, upstream of this pass) and
        // are borrowed straight off the call node — no substitution needed
        // for that axis.
        if (ncall->type_arg_count > 0 && ncall->comptime_value_arg_count > 0) {
            if (nested_var && nested_var->is_generic && nested_var->generic_decl) {
                size_t nn = ncall->type_arg_count;
                Type** resolved = nn ? malloc(sizeof(Type*) * nn) : NULL;
                if (nn && !resolved) { ok = 0; break; }
                int concrete = 1;
                for (size_t i = 0; i < nn; i++) {
                    resolved[i] = type_substitute(ncall->type_args[i], args, n);
                    if (!resolved[i]) { concrete = 0; break; }
                }
                if (concrete) concrete = !args_contain_typeparam(resolved, nn);
                if (!concrete) { free(resolved); continue; }

                if (!mono_instantiate(codegen, checker, seen, stamped_count,
                                      nested_var, resolved, nn, 1,
                                      ncall->comptime_value_args,
                                      ncall->comptime_value_arg_count)) {
                    ok = 0;
                }
            }
            continue;
        }

        // Comptime value params Task 3 (fix round 1): a nested COMPTIME call
        // inside this generic template's body (`fill(4, x)` from inside
        // `Twice[T]`) — its instance must exist before this template's own
        // body is emitted, same children-first reasoning as the generic
        // recursion below. The recorded values are always concrete literals
        // (a comptime argument referencing an outer binding that the
        // comptime engine can't resolve was already rejected at type-check),
        // so no substitution step is needed — recurse directly. Checked
        // before the is_generic filter: a comptime-param function is never
        // generic, so the two branches are disjoint by construction (the
        // combined case above is carved out first, so by this point a
        // comptime-arg-bearing call is a PLAIN comptime-only callee).
        if (ncall->comptime_value_arg_count > 0) {
            if (nested_var && nested_var->func_decl_node &&
                nested_var->func_decl_node->type == AST_FUNC_DECL) {
                if (!comptime_instantiate(codegen, checker, seen, stamped_count,
                                          nested_var, ncall->comptime_value_args,
                                          ncall->comptime_value_arg_count)) {
                    ok = 0;
                }
            }
            continue;
        }

        if (!nested_var || !nested_var->is_generic || !nested_var->generic_decl) continue;

        size_t nn = ncall->type_arg_count;
        Type** resolved = nn ? malloc(sizeof(Type*) * nn) : NULL;
        if (nn && !resolved) { ok = 0; break; }
        int concrete = 1;
        for (size_t i = 0; i < nn; i++) {
            // Maps the OUTER template's TYPE_PARAMs (args, indexed exactly
            // like tmpl_var's own type params) onto this nested call's
            // recorded type args — this is exactly how a symbolic entry
            // (e.g. `Id` called with `Twice`'s own T) becomes concrete once
            // `Twice` itself is instantiated.
            resolved[i] = type_substitute(ncall->type_args[i], args, n);
            if (!resolved[i]) { concrete = 0; break; }
        }
        if (concrete) concrete = !args_contain_typeparam(resolved, nn);
        if (!concrete) { free(resolved); continue; }

        if (!mono_instantiate(codegen, checker, seen, stamped_count,
                              nested_var, resolved, nn, 1, NULL, 0)) {
            ok = 0;
        }
    }
    mono_free_calls(calls);

    if (ok) {
        ok = codegen_generate_function_instance(codegen, checker, tmpl, sym, args, n,
                                                comptime_values, comptime_value_n);
    }
    if (enters_home) {
        codegen_leave_package(codegen, checker, outer);
    }
    if (owns_args) free(args);
    return ok;
}

// Comptime value params Task 3 (fix round 1): recursively ensure `fn_var` is
// instantiated under comptime `values`/`n`, instantiating every nested
// dependency FIRST — children before parents — mirroring mono_instantiate
// above, one axis over, for the identical reason: `outer(comptime n)` whose
// body calls `helper(4, seed)` needs `helper__n4` already present in the
// module by the time outer's own body is emitted, or Part B's call rewiring
// (call_codegen.c) falls through to the bare-name lookup, which fails
// ("Undefined identifier") since a comptime-param function's template is
// never emitted under its bare name. The linear worklist order alone can't
// guarantee this (checker->comptime_instantiations is head-prepended, so
// main's `outer(4, ...)` seed sits AHEAD of the earlier-recorded nested
// `helper(4, ...)` seed).
//
// Two structural simplifications vs mono_instantiate, both consequences of
// comptime values being plain int64_t literals rather than Types:
// - No substitution step and no owns_args protocol: nested calls' recorded
//   values are always concrete (a comptime argument the engine couldn't
//   fully evaluate at template-check time was rejected there), and `values`
//   is always BORROWED — from a checker->comptime_instantiations record
//   (checker-owned) or from a nested call node's comptime_value_args
//   (AST-owned) — never freed here.
// - No symbolic-seed filtering: every recorded seed is concrete by
//   construction.
//
// `seen` is marked before the nested walk, exactly like mono_instantiate —
// so a self-recursive comptime call (same function, same values) is found
// in-flight and skipped, which is correct for the same
// prototype-declared-before-body reason documented there. Cross-axis: a
// nested GENERIC call inside this comptime body (`Id[int](x)`) recurses
// into mono_instantiate; its type_args are concrete since a comptime-param
// function has no type params of its own for them to reference.
static int comptime_instantiate(CodeGenerator* codegen, TypeChecker* checker,
                                MonoSeen** seen, size_t* stamped_count,
                                Variable* fn_var, const int64_t* values, size_t n) {
    ASTNode* decl_node = fn_var->func_decl_node;
    if (!decl_node || decl_node->type != AST_FUNC_DECL) return 1; // defensive; always set (declare_function_signature)
    FuncDeclNode* tmpl = (FuncDeclNode*)decl_node;

    // P6 M1 (comptime-wall lift): package-qualify the instance base for a
    // package-owned comptime function (fn_var is the surviving export copy,
    // owner_pkg set by package_export_filter). `goo_pkg__cpkg__Fill` then
    // `__n<v>` -> `goo_pkg__cpkg__Fill__n4`, so a user `func Fill` (bare
    // `Fill__n4`) and `cpkg.Fill` can never share an instance
    // (struct-interning-hazard discipline, applied to function symbols). The
    // call site (codegen_generate_pkg_selector_call, call_codegen.c) rebuilds
    // the identical string from the same import path + selector + values. A
    // local (non-package) comptime function has owner_pkg == NULL and keeps its
    // bare `<name>__n<v>` mangling, byte-identical to before this task.
    char* pkg_base = NULL;
    if (fn_var->owner_pkg) {
        pkg_base = codegen_pkg_mangled_symbol(fn_var->owner_pkg->import_path, fn_var->name);
        if (!pkg_base) return 0;
    }
    char* sym = codegen_mangle_comptime_instance(pkg_base ? pkg_base : fn_var->name,
                                                 values, n);
    free(pkg_base);
    if (!sym) return 0;
    if (LLVMGetNamedFunction(codegen->module, sym) || mono_seen_has(*seen, sym)) {
        free(sym);
        return 1; // already stamped, or already in flight (cycle guard) — no-op
    }
    if (*stamped_count >= MONO_INSTANTIATION_CAP) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                      "monomorphization exceeded instantiation cap (possible runaway comptime recursion)");
        free(sym);
        return 0;
    }
    (*stamped_count)++;

    MonoSeen* sn = xmalloc(sizeof(MonoSeen));
    if (!sn) { free(sym); return 0; }
    sn->sym = sym; // ownership moves to the seen list; freed once by the top-level driver
    sn->next = *seen;
    *seen = sn;

    // The body names the declarations of its own package, and main can have the same names. The
    // nested calls below are names in that body too.
    Package* const home = fn_var->owner_pkg;
    PackageOuter outer = {0};
    if (home) {
        outer = codegen_enter_package(codegen, checker, home);
    }

    MonoCallRef* calls = NULL;
    collect_generic_calls(tmpl->body, &calls);
    int ok = 1;
    for (MonoCallRef* nc = calls; nc && ok; nc = nc->next) {
        CallExprNode* ncall = nc->call;
        Variable* nested_var = nested_callee(checker, ncall);
        if (!nested_var) continue;

        // Comptime+generic composition (sub-project 2), decision 7: nested
        // comptime->COMBINED (cross-axis) — a plain comptime-only template's
        // body calling a function that itself declares both axes
        // (`kernel(4, x)` where `kernel[T any](comptime n int, data T)`).
        // Checked before the pure-comptime branch below for the identical
        // misrouting reason documented in mono_instantiate's own combined
        // branch: the pure-comptime guard alone would otherwise match this
        // call too and stamp it under the wrong (comptime-only) mangled
        // symbol. `ncall->type_args` are already concrete here (a
        // comptime-only enclosing template has no type params of its own for
        // them to be symbolic against), so no substitution — mirrors the
        // existing nested comptime->generic branch below, one axis added.
        if (ncall->type_arg_count > 0 && ncall->comptime_value_arg_count > 0) {
            if (nested_var->is_generic && nested_var->generic_decl &&
                !args_contain_typeparam(ncall->type_args, ncall->type_arg_count)) {
                if (!mono_instantiate(codegen, checker, seen, stamped_count,
                                      nested_var, ncall->type_args,
                                      ncall->type_arg_count, 0,
                                      ncall->comptime_value_args,
                                      ncall->comptime_value_arg_count)) {
                    ok = 0;
                }
            }
            continue;
        }

        if (ncall->comptime_value_arg_count > 0) {
            // Nested comptime->comptime: children first, same axis. (The
            // combined case is carved out above, so by this point a
            // comptime-arg-bearing call is a PLAIN comptime-only callee.)
            if (nested_var->func_decl_node &&
                nested_var->func_decl_node->type == AST_FUNC_DECL) {
                if (!comptime_instantiate(codegen, checker, seen, stamped_count,
                                          nested_var, ncall->comptime_value_args,
                                          ncall->comptime_value_arg_count)) {
                    ok = 0;
                }
            }
            continue;
        }

        // Nested comptime->generic (cross-axis): the recorded type_args are
        // concrete (no enclosing type params to be symbolic against), so no
        // substitution — but keep the defensive concreteness check
        // mono_instantiate's own seeding applies. Borrowed args
        // (owns_args=0): they belong to the call node.
        if (ncall->type_arg_count > 0 &&
            nested_var->is_generic && nested_var->generic_decl &&
            !args_contain_typeparam(ncall->type_args, ncall->type_arg_count)) {
            if (!mono_instantiate(codegen, checker, seen, stamped_count,
                                  nested_var, ncall->type_args,
                                  ncall->type_arg_count, 0, NULL, 0)) {
                ok = 0;
            }
        }
    }
    mono_free_calls(calls);

    if (ok) {
        ok = codegen_generate_comptime_function_instance(codegen, checker, tmpl, sym, values, n);
    }
    if (home) {
        codegen_leave_package(codegen, checker, outer);
    }
    return ok;
}

// Task 9/10: the monomorphization driver. See the doc comment at the
// declaration (include/codegen.h) for the dedup/no-op contract. Task 10
// replaces Task 9's single linear pass over checker->instantiations with
// mono_instantiate's recursive discovery: seed with only the CONCRETE
// instantiations (args_contain_typeparam filters out the symbolic ones
// recorded from inside a not-yet-instantiated generic body — those are
// rediscovered concretely, transitively, by mono_instantiate's own nested-
// call walk once their enclosing template is itself seeded here).
int codegen_monomorphize(CodeGenerator* codegen, TypeChecker* checker) {
    if (!codegen || !checker) return 0;
#if LLVM_AVAILABLE
    MonoSeen* seen = NULL;
    size_t stamped_count = 0;
    int ok = 1;

    for (GenericInstantiation* it = checker->instantiations; it && ok; it = it->next) {
        if (args_contain_typeparam(it->args, it->n)) continue; // symbolic seed — rediscovered concretely below
        // Comptime+generic composition (sub-project 2), decision 7: a seed
        // with comptime_value_n > 0 is a composed {template, type-args,
        // comptime-values} tuple (Task 1's capture — see GenericInstantiation's
        // doc comment, types.h) — thread it straight into the SAME
        // mono_instantiate, SAME seen/stamped_count pair as every other
        // generic seed; 0/NULL for a generic-only seed takes exactly the
        // pre-existing path (mono_instantiate's own 0/NULL contract).
        if (!mono_instantiate(codegen, checker, &seen, &stamped_count,
                              it->fn, it->args, it->n, 0,
                              it->comptime_values, it->comptime_value_n)) {
            ok = 0;
        }
    }

    // Comptime value params Task 3: a second worklist over
    // checker->comptime_instantiations — the comptime-value axis alongside
    // the type-arg axis just above. Fix round 1: seeds are now routed
    // through comptime_instantiate's RECURSIVE children-first discovery
    // (mirroring mono_instantiate) instead of a flat linear stamp — the
    // head-prepended seed list puts main's `outer(4, ...)` seed AHEAD of
    // the earlier-recorded nested `helper(4, ...)` seed, so a linear pass
    // emitted outer's body before helper__n4 existed and the call rewiring
    // fell through to a failing bare-name lookup. Shares `seen`/
    // `stamped_count` with the generic worklist above: a mangled comptime
    // symbol (`fill__n4`) and a mangled generic symbol (`Id__int64`) live
    // in the same LLVM module namespace, so one dedup set and one
    // instantiation cap correctly cover both — and the two instantiators
    // recurse into each other for nested cross-axis calls.
    for (ComptimeInstantiation* it = checker->comptime_instantiations; it && ok; it = it->next) {
        if (!comptime_instantiate(codegen, checker, &seen, &stamped_count,
                                  it->fn, it->values, it->n)) {
            ok = 0;
        }
    }

    while (seen) {
        MonoSeen* s = seen;
        seen = s->next;
        free(s->sym);
        free(s);
    }

    if (!ok) return 0;
#endif
    return codegen->error_count == 0;
}
