// Checks a call: the callee and its signature, the arguments, and the parameter
// list.
#include "types.h"
#include "extern_check.h"
#include "src/types/untyped_const.h"
#include "shim_signatures.h"  // P4.1: declarative stdlib-shim call signatures
#include "src/types/expression_checker_internal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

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
Type* type_check_call(TypeChecker* checker, ASTNode* expr) {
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
    // The copy comes first: in the other order the GCC analyser reports a leak of it.
    char* qualifier = xstrdup(pkg->import_path);
    SelectorExprNode* selector = (SelectorExprNode*)xmalloc(sizeof(SelectorExprNode));
    *selector = (SelectorExprNode){
        .base = {.type = AST_SELECTOR_EXPR, .pos = ident->base.pos}, .expr = (ASTNode*)ident, .selector = ident->name};
    ident->name = qualifier;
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
//
// Returns true when the call ends here, with its type in `*result`: a generic function.
static bool resolve_package_callee(TypeChecker* checker, ASTNode* expr, SelectorExprNode* sel,
                                   const Type* func_type, CalleeSignature* sig, Type** result) {
    Package* package = type_checker_selector_package(checker, sel);
    if (!package) {
        return false;
    }
    Variable* exp = scope_lookup_variable(package->exports, sel->selector);
    if (exp && exp->is_generic) {
        *result = type_check_generic_call(checker, expr, (CallExprNode*)expr, exp, sel->selector);
        return true;
    }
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
    return false;
}

// A callee that is a selector: a method, an interface method or a package
// function. Returns as resolve_package_callee.
static bool resolve_selector_callee(TypeChecker* checker, ASTNode* expr, const Type* func_type,
                                    CalleeSignature* sig, Type** result) {
    SelectorExprNode* sel = (SelectorExprNode*)((CallExprNode*)expr)->function;
    Type* st = sel->expr ? sel->expr->node_type : NULL;
    if (!st) {
        return false;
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
        return resolve_package_callee(checker, expr, sel, func_type, sig, result);
    }
    return false;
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
        return resolve_selector_callee(checker, expr, func_type, sig, result);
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
