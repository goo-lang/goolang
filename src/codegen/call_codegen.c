#include "codegen.h"
#include "embedding.h"
#include "goo_assert.h"
#include "runtime.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Call-expression lowering: user function calls, the make_chan
// builtin, stdlib package calls (os.Exit, math.Sqrt, ...), and the
// type-dispatched variadic fmt.Println / fmt.Print family.
// Split from expression_codegen.c (refactor, no behavior change).

static ValueInfo* codegen_generate_stdlib_call(CodeGenerator* codegen, TypeChecker* checker,
                                               ASTNode* expr, const char* runtime_symbol,
                                               TypeKind return_kind, int unused_extra);
// Defined below, next to its doc comment. Forward-declared because the
// vendored-package call path (codegen_generate_pkg_selector_call) sits above
// it and is the fourth loop to route through it.
static int codegen_emit_fixed_call_arg(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* arg, Type* param_type,
                                       LLVMTypeRef param_llvm, LLVMValueRef* out);
static ValueInfo* codegen_emit_variadic_pack(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* first_trailing, int has_spread,
                                             Type* variadic_param_type, Position pos);
static ValueInfo* codegen_generate_printf_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_sprintf_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_fmt_sprint_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_fmt_sprintln_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_errorf_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* generate_call_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_os_write_file(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr);
static ValueInfo* codegen_generate_atoi_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);
static ValueInfo* codegen_generate_string_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, const char* runtime_symbol,
                                                       ASTNode* path_arg);
// far.Listen/Dial (!int) and far.RecvF64 (!float64), M2-B1 — see the
// definition (below codegen_generate_string_result_call) for the full
// contract. Forward-declared here (like the helpers above) because the
// package dispatch if-chain that calls it runs well before its definition
// in this file.
typedef enum { FAR_RESULT_I64, FAR_RESULT_F64 } FarResultKind;
static ValueInfo* codegen_generate_far_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                    ASTNode* expr, const char* runtime_symbol,
                                                    FarResultKind kind, ASTNode* arg,
                                                    int arg_is_string);

#if LLVM_AVAILABLE
// Given a loaded `error` value {i1 has_value, i8* handle}, produce the goo_string
// to display: "<nil>" when nil, else goo_error_message(handle). Shared by
// fmt.Println's error case and the %v verb (defined below, near fmt_emit_segments).
static LLVMValueRef codegen_error_display_string(CodeGenerator* codegen, LLVMValueRef err_loaded, Position pos);

// fmt.Println value formatter (struct/pointer-to-struct formatting task):
// recursive per-value dispatch, extracted from the Println arg loop so
// TYPE_STRUCT and pointer-to-struct can recurse into it. See its definition
// (near codegen_generate_println_call) for the full contract.
static int codegen_emit_fmt_value(CodeGenerator* codegen, TypeChecker* checker,
                                   LLVMValueRef val, Type* ty, int depth, Position pos,
                                   int stringer_ok);

// The formatters walk the types at compile time, and a type can contain itself.
#define FMT_MAX_DEPTH 6

// Go's fmt can call a method on a struct field only when the field is exported,
// because it reaches the value through reflection. An embedded field takes the
// exported-ness of its type name.
static int fmt_field_exported(const char* name) {
    return name != NULL && name[0] >= 'A' && name[0] <= 'Z';
}

// fmt.Sprintf %v value formatter: the string-building counterpart to
// codegen_emit_fmt_value above. Same recursive dispatch/shape (struct,
// pointer-to-struct, depth cap) but CONCATENATES into a goo_string
// accumulator (via goo_string_concat) instead of calling goo_print. See its
// definition (right after codegen_emit_fmt_value) for the full contract.
static LLVMValueRef codegen_build_fmt_value_string(CodeGenerator* codegen, TypeChecker* checker,
                                                    LLVMValueRef acc, LLVMValueRef val,
                                                    Type* ty, int depth, Position pos,
                                                    int stringer_ok);
#endif

// Defined in expression_codegen.c: storage address of an addressable
// expression (no load). Used here for pointer-receiver auto-address-of (P2-3).
ValueInfo* codegen_emit_lvalue_address(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

#if LLVM_AVAILABLE
// P4.7 (packages-B, B3): lower a sync.Mutex / sync.WaitGroup method call
// directly to the goo_sync_* runtime wrappers (src/runtime/sync_shim.c) —
// see its definition (below codegen_generate_call_expr) for the full
// rationale.
static ValueInfo* codegen_generate_sync_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type);

// P4.6 (packages-C, C1): lower a time.Time method call (UnixNano is the only
// one) directly to a field extract — see its definition (below
// codegen_generate_sync_method_call) for the full rationale.
static ValueInfo* codegen_generate_time_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type);
// Defined far below (near the fmt helpers); forward-declared because the
// testing intercept above needs it.
static LLVMValueRef fmt_sprintf_lit(CodeGenerator* codegen, LLVMTypeRef string_llvm,
                                    const char* text);

// `goo test`: lower a *testing.T method call (Error/Log/Fail) to the
// goo_testing_* runtime — see its definition below for the receiver contract.
static ValueInfo* codegen_generate_testing_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, CallExprNode* call,
                                                       SelectorExprNode* msel, Type* recv_type);
#endif

// Branch to a cold block that calls a no-argument noreturn runtime panic when
// `bad` is true, and continue in a fresh block otherwise. Returns 0 on a
// codegen error (already reported), 1 on success.
static int make_emit_panic_branch(CodeGenerator* codegen, LLVMValueRef bad, const char* panic_name,
                                  const char* bad_label, const char* ok_label, Position pos) {
    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, panic_name);
    if (!panic_fn) {
        codegen_error(codegen, pos, "make: runtime panic function unavailable");
        return 0;
    }
    LLVMBasicBlockRef bad_bb = codegen_create_block(codegen, bad_label);
    LLVMBasicBlockRef ok_bb = codegen_create_block(codegen, ok_label);
    LLVMBuildCondBr(codegen->builder, bad, bad_bb, ok_bb);
    codegen_set_insert_point(codegen, bad_bb);
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn, NULL, 0, "");
    LLVMBuildUnreachable(codegen->builder);
    codegen_set_insert_point(codegen, ok_bb);
    return 1;
}

#if LLVM_AVAILABLE
// Split a Goo string value into the (pointer, length) pair that a runtime
// shim takes. A substring shares the buffer of its parent and no NUL byte
// ends it, so a bare char* names bytes that are not in the string (issue
// #529): the runtime reads exactly `length` bytes, and copies when a C call
// needs a NUL-terminated name (goo_os_name_copy).
static void codegen_string_parts(CodeGenerator* codegen, LLVMValueRef str_val,
                                 LLVMValueRef* ptr, LLVMValueRef* len) {
    *ptr = LLVMBuildExtractValue(codegen->builder, str_val, 0, "str_ptr");
    *len = LLVMBuildExtractValue(codegen->builder, str_val, 1, "str_len");
}

// Evaluate a string-typed call argument and give its (pointer, length) pair:
// load through any lvalue, then split. Returns 0 on failure (error reported
// when the argument is not a string, NULL expression otherwise), 1 on success.
static int codegen_arg_as_ptr_len(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg,
                                  LLVMValueRef* ptr, LLVMValueRef* len) {
    ValueInfo* v = codegen_generate_expression(codegen, checker, arg);
    if (!v) {
        return 0;
    }
    LLVMValueRef val = v->llvm_value;
    if (v->is_lvalue && v->goo_type) {
        LLVMTypeRef at = codegen_type_to_llvm(codegen, v->goo_type);
        if (at) {
            val = LLVMBuildLoad2(codegen->builder, at, val, "argval");
        }
    }
    // Read the kind before the free: v owns nothing that outlives it.
    const TypeKind arg_kind = (v->goo_type != NULL) ? v->goo_type->kind : TYPE_VOID;
    value_info_free(v);
    if (arg_kind != TYPE_STRING) {
        codegen_error(codegen, arg->pos, "internal: a string argument was expected");
        return 0;
    }
    codegen_string_parts(codegen, val, ptr, len);
    return 1;
}

// stdlib Phase 0 (Task 5): lower a call into a source-compiled package, e.g.
// `mypkg.Double(21)`. A package's exported functions are emitted into this
// module under the mangled symbol goo_pkg__<pkg>__<name> (see
// codegen_package_symbol_name). If that symbol exists this is a real package
// call: evaluate the args and emit a direct call. If it does NOT exist we are
// not a source-package selector — `*handled` stays 0 so the caller falls
// through to the hardcoded stdlib shim arms (fmt/os/math/...), which remain the
// per-symbol FALLBACK. `*handled` becomes 1 once we own the call (whether the
// emit succeeds or errors, in which case NULL is returned).
static ValueInfo* codegen_generate_pkg_selector_call(CodeGenerator* codegen,
                                                     TypeChecker* checker,
                                                     ASTNode* expr,
                                                     const char* pkg_name,
                                                     const char* sel_name,
                                                     int* handled) {
    *handled = 0;
    CallExprNode* call = (CallExprNode*)expr;
    size_t n = strlen("goo_pkg__") + strlen(pkg_name) + strlen("__")
             + strlen(sel_name) + 1;
    char* sym = malloc(n);
    if (!sym) return NULL;
    snprintf(sym, n, "goo_pkg__%s__%s", pkg_name, sel_name);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, sym);
    free(sym);

    // P6 M1 (comptime-wall lift): a comptime-param package function has NO
    // bare `goo_pkg__<pkg>__<sel>` body in the module — the template is never
    // emitted directly (codegen.c skips it), only per-value monomorphized
    // INSTANCES are, under `goo_pkg__<pkg>__<sel>__n<v>...`
    // (comptime_instantiate, monomorphize.c). Rewire `cpkg.Fill(4, 10)` to its
    // instance symbol here — the SAME construction the emitter used, so the two
    // sites always agree. The comptime parameter stays a real ABI argument on
    // the instance (see fill__n4's (i64,i64) signature), so the arg loop below
    // passes every actual unchanged; only the callee SYMBOL differs. Runs
    // before main's body is emitted since codegen_monomorphize completes at the
    // top of the main-pass codegen_generate_program (codegen.c).
    if (!fn && call->comptime_value_arg_count > 0) {
        char* base = codegen_pkg_mangled_symbol(pkg_name, sel_name);
        char* inst_sym = base
            ? codegen_mangle_comptime_instance(base, call->comptime_value_args,
                                               call->comptime_value_arg_count)
            : NULL;
        free(base);
        if (inst_sym) {
            fn = LLVMGetNamedFunction(codegen->module, inst_sym);
            free(inst_sym);
        }
    }
    if (!fn) return NULL;  // not a real package symbol → shim fallback

    *handled = 1;

    // The DECLARED Goo signature of the callee. Needed, not optional: interface
    // boxing and the nullable auto-wrap are driven by the parameter's Goo kind,
    // which the LLVM type cannot express (an interface parameter is just
    // { ptr, ptr }). Re-entering the checker here is the same move the result
    // type below already makes.
    Type* fnty = type_check_expression(checker, call->function);
    size_t sig_params = (fnty && fnty->kind == TYPE_FUNCTION)
                        ? fnty->data.function.param_count : 0;
    int pkg_is_variadic = fnty && fnty->kind == TYPE_FUNCTION
                          && fnty->data.function.is_variadic
                          && fnty->data.function.param_types
                          && sig_params > 0;

    // Variadic: one argument per FIXED parameter plus exactly ONE packed
    // slice, never a 1:1 mapping with the actual argument count. Driving argc
    // off the SIGNATURE is what makes filepath.Join("a", "b") pass a single
    // []string instead of two separate strings — the same correction the
    // method loop needed in PR #224.
    size_t argc = 0;
    if (pkg_is_variadic) {
        argc = sig_params;
    } else {
        for (ASTNode* a = call->args; a; a = a->next) argc++;
    }
    size_t pkg_fixed_end = pkg_is_variadic ? sig_params - 1 : (size_t)-1;
    LLVMValueRef* args = argc ? malloc(sizeof(LLVMValueRef) * argc) : NULL;
    if (argc && !args) return NULL;

    // The REAL LLVM parameter types off the resolved callee, for width
    // coercion — the same source the method loop uses, and more accurate than
    // lowering the declared type a second time.
    LLVMTypeRef fn_ty = LLVMGlobalGetValueType(fn);
    unsigned fn_params = LLVMCountParamTypes(fn_ty);
    LLVMTypeRef* param_tys = fn_params
        ? malloc(sizeof(LLVMTypeRef) * fn_params) : NULL;
    if (param_tys) LLVMGetParamTypes(fn_ty, param_tys);

    size_t i = 0;
    ASTNode* a = call->args;
    for (; a; a = a->next, i++) {
        // Stop at the first trailing actual once the fixed params are filled —
        // everything from here packs into one slice below. Leaves `a` pointing
        // at that first trailing node (or NULL if none were given), exactly as
        // the other three loops do.
        if (pkg_is_variadic && i >= pkg_fixed_end) break;
        // All five per-argument steps live in codegen_emit_fixed_call_arg,
        // shared with the plain-call, method-call and interface-dispatch loops.
        //
        // This loop used to evaluate the argument and pass the raw llvm_value,
        // on the stated assumption that "codegen_generate_expression loads
        // scalar lvalues to a value, so the raw llvm_value already matches the
        // callee's parameter type". That holds for a scalar and fails for
        // everything else: a slice-element expression yields the GEP ADDRESS
        // (element type { ptr, i64 } is not scalar), and a concrete passed to
        // an interface parameter arrives unboxed. Both failed module
        // verification — see examples/pkg_arg_shapes_probe.goo.
        Type* param_type = (i < sig_params && fnty->data.function.param_types)
                           ? fnty->data.function.param_types[i] : NULL;
        if (!codegen_emit_fixed_call_arg(codegen, checker, a, param_type,
                (param_tys && i < fn_params) ? param_tys[i] : NULL,
                &args[i])) {
            free(param_tys);
            free(args);
            return NULL;
        }
    }
    free(param_tys);

    // Pack every remaining trailing actual into the variadic parameter's
    // slice. `a` points at the first trailing node, or NULL when none were
    // given (filepath.Join() — the empty-slice case the helper handles).
    // Shared with the plain-call, method and dispatch loops.
    if (pkg_is_variadic) {
        ValueInfo* packed = codegen_emit_variadic_pack(
            codegen, checker, a, call->has_spread,
            fnty->data.function.param_types[sig_params - 1], expr->pos);
        if (!packed) { free(args); return NULL; }
        args[sig_params - 1] = packed->llvm_value;
        value_info_free(packed);
    }

    LLVMValueRef result = LLVMBuildCall2(codegen->builder,
        fn_ty, fn, args, (unsigned)argc, "");
    free(args);
    return value_info_new(NULL, result, type_check_call_expr(checker, expr));
}

// Builtin numeric type-conversion name (F2): mirrors
// builtin_conversion_target() in the type checker — the names that produce an
// actual value conversion. This set is intentionally numeric-only: the checker
// recognizes `string`/`bool` as conversion names too (full set in
// name_is_builtin_conv_name) but REJECTS them as unsupported in v1, so a
// `string(x)`/`bool(x)` program fails type-check and never reaches codegen.
// Codegen therefore only ever needs the names it can actually lower.
// Change-together: this set is mirrored in function_codegen.c's
// global_init_is_conversion_call (static there too, so duplicated rather than
// shared) — update both when the kind list changes.
static int is_builtin_conv_name(const char* name) {
    if (!name) return 0;
    static const char* kinds[] = {
        "int", "int8", "int16", "int32", "int64",
        "uint", "uint8", "uint16", "uint32", "uint64",
        "byte", "rune", "float32", "float64",
    };
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (strcmp(name, kinds[i]) == 0) return 1;
    }
    return 0;
}

// fix/builtin-shadow-seeding (task 8 contingency): mirror of
// expression_checker.c's name_is_user_shadowed, scoped to what codegen
// actually needs. type_checker_lookup_variable is a bare
// scope_lookup_variable wrapper — it does NOT exclude is_builtin entries.
// len/cap/append/copy/close/delete/clear/min/max are seeded ONCE into the
// persisted global scope as is_builtin Variables (type_checker_add_
// builtin_functions) and stay there for every name this arc does NOT make
// user-declarable at that identifier — so a bare type_checker_lookup_variable
// hit is not proof of shadowing, only of "a Variable with this name exists in
// scope," which is true for the builtin's OWN registration too. Without this
// exclusion an ordinary (unshadowed) `append(...)` call's guard would read
// "shadowed" from finding append's own builtin entry, skip the builtin arm,
// and fail codegen with "Undefined identifier 'append'" — this is the
// literal failure this contingency was written to catch.
//
// No comptime-registry fallback is needed here (unlike name_is_user_shadowed
// at check time): codegen runs only after type-checking's two-pass
// declaration walk has FULLY completed for the whole program, so every
// top-level function's Variable — builtin-evicted-and-replaced or not — is
// already resolvable via the persisted scope alone, regardless of source
// order (see the "string" conversion arm's identical assumption below).
//
// Change-together: used by every codegen call-dispatch arm that must agree
// with the checker's shadowing decision (the eight builtins gated in task 8,
// PLUS the pre-existing string/numeric-conversion arms below) so the two
// families of guards can't drift apart.
static int call_codegen_name_is_user_shadowed(TypeChecker* checker, const char* name) {
    Variable* v = type_checker_lookup_variable(checker, name);
    return v && !v->is_builtin;
}

bool codegen_call_is_conversion(TypeChecker* checker, const CallExprNode* call) {
    if (!call->function || (call->function->type != AST_IDENTIFIER)) {
        return false;
    }
    const char* name = ((const IdentifierNode*)call->function)->name;
    if (call_codegen_name_is_user_shadowed(checker, name)) {
        return false;
    }
    const Variable* named = type_checker_lookup_variable(checker, name);
    const bool is_type = named && named->type && (named->type->kind != TYPE_FUNCTION);
    return is_type || is_builtin_conv_name(name) || (strcmp(name, "string") == 0);
}

bool codegen_call_boxes_args(TypeChecker* checker, const CallExprNode* call) {
    if (call->function->type == AST_IDENTIFIER) {
        const char* name = ((const IdentifierNode*)call->function)->name;
        return (strcmp(name, "print") == 0) || (strcmp(name, "println") == 0);
    }
    if (call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const ASTNode* base = ((const SelectorExprNode*)call->function)->expr;
    if (base->type == AST_IDENTIFIER) {
        const char* name = ((const IdentifierNode*)base)->name;
        if (strcmp(type_checker_pkg_dispatch_name(checker, name), "fmt") == 0) {
            return true;
        }
    }
    const Package* owner = type_receiver_owner_package(base->node_type);
    return owner && owner->import_path && (strcmp(owner->import_path, "testing") == 0);
}

// Emit a numeric value conversion `T(x)` (F2). Picks the LLVM cast from the
// source/target LLVM kinds and the SOURCE signedness (so int(byte(200)) is
// 200, not -56): widen with SExt for signed sources, ZExt for unsigned;
// narrow with Trunc; int<->float via {S,U}IToFP / FPTo{S,U}I; float<->float
// via FPExt/FPTrunc. `from`/`to` are the Goo types; `to_l` the target LLVM type.
static LLVMValueRef codegen_numeric_convert(CodeGenerator* codegen, LLVMValueRef v,
                                            Type* from, Type* to, LLVMTypeRef to_l) {
    LLVMTypeRef from_l = LLVMTypeOf(v);
    if (from_l == to_l) return v;
    LLVMTypeKind fk = LLVMGetTypeKind(from_l), tk = LLVMGetTypeKind(to_l);
    int from_signed = type_is_signed(from);
    int to_signed = type_is_signed(to);

    if (fk == LLVMIntegerTypeKind && tk == LLVMIntegerTypeKind) {
        unsigned fb = LLVMGetIntTypeWidth(from_l), tb = LLVMGetIntTypeWidth(to_l);
        if (fb < tb) {
            return from_signed
                ? LLVMBuildSExt(codegen->builder, v, to_l, "conv_sext")
                : LLVMBuildZExt(codegen->builder, v, to_l, "conv_zext");
        }
        if (fb > tb) return LLVMBuildTrunc(codegen->builder, v, to_l, "conv_trunc");
        return v;  // same width: signedness is not represented in LLVM ints
    }
    if (fk == LLVMIntegerTypeKind && (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
        return from_signed
            ? LLVMBuildSIToFP(codegen->builder, v, to_l, "conv_sitofp")
            : LLVMBuildUIToFP(codegen->builder, v, to_l, "conv_uitofp");
    }
    if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) && tk == LLVMIntegerTypeKind) {
        return to_signed
            ? LLVMBuildFPToSI(codegen->builder, v, to_l, "conv_fptosi")
            : LLVMBuildFPToUI(codegen->builder, v, to_l, "conv_fptoui");
    }
    if ((fk == LLVMFloatTypeKind || fk == LLVMDoubleTypeKind) &&
        (tk == LLVMFloatTypeKind || tk == LLVMDoubleTypeKind)) {
        if (fk == LLVMFloatTypeKind && tk == LLVMDoubleTypeKind)
            return LLVMBuildFPExt(codegen->builder, v, to_l, "conv_fpext");
        if (fk == LLVMDoubleTypeKind && tk == LLVMFloatTypeKind)
            return LLVMBuildFPTrunc(codegen->builder, v, to_l, "conv_fptrunc");
        return v;
    }
    return v;
}
#endif

// Resolve a call/go-statement's CALLEE expression. A bare identifier NOT
// shadowed by a local variable/parameter (i.e. it names a package-level
// function) resolves to the BARE LLVM global function value — the
// direct-call fast path, UNCONDITIONALLY UNCHANGED from before the universal
// fat-pointer migration (see docs/superpowers/specs/2026-07-03-closures-
// design.md "Representation": "Direct calls to named functions are
// untouched — still bare `call @F(args...)`"). Any other callee expression
// (a local variable/parameter holding a function value, a struct field, a
// slice element, or a chained call's return value) evaluates through the
// ordinary expression path and yields the universal `{ fn_ptr, env_ptr }`
// pair — callers must extract and indirect-call it (see
// codegen_generate_call_expr's direct-vs-indirect gate below).
//
// Used by BOTH codegen_generate_call_expr (this file) and
// codegen_generate_go_stmt (statement_codegen.c). The go-statement use is
// what keeps `go f(...)`'s arg-boxing path from EVER seeing a function
// VALUE: a go target is, by construction, only ever a bare unshadowed
// identifier (the go statement's own LLVMIsAFunction check already rejects
// anything else), so routing its callee resolution through here — instead
// of calling codegen_generate_expression directly, which would hit
// codegen_generate_identifier's thunk-wrapping fallback for ANY bare
// function name — is required, not optional, for that non-negotiable to
// hold. (statement_codegen.c is outside this task's file allowlist; the
// one-line call-site swap there is flagged in the task report.)
ValueInfo* codegen_resolve_callee(CodeGenerator* codegen, TypeChecker* checker, ASTNode* callee_expr) {
#if !LLVM_AVAILABLE
    (void)checker;
    codegen_error(codegen, callee_expr ? callee_expr->pos : (Position){0, 0, 0, NULL},
                  "LLVM support not available");
    return NULL;
#else
    if (callee_expr && callee_expr->type == AST_IDENTIFIER) {
        IdentifierNode* id = (IdentifierNode*)callee_expr;
        if (!codegen_lookup_value(codegen, id->name)) {
            LLVMValueRef func_val = codegen_lookup_global_function(codegen, checker, id->name);
            if (func_val) {
                Variable* func_var = type_checker_lookup_variable(checker, id->name);
                Type* func_type = func_var ? func_var->type : NULL;
                return value_info_new(id->name, func_val, func_type);
            }
        }
    }
    return codegen_generate_expression(codegen, checker, callee_expr);
#endif
}

#if LLVM_AVAILABLE
// Task 3: a nil function value (`var f func(int) int`; never assigned)
// zero-values to the fat pointer { NULL, NULL } — calling it jumps to a
// NULL instruction pointer (raw SIGSEGV, no message). Go panics cleanly
// ("invalid memory address or nil pointer dereference"); mirror that with
// the SAME runtime-abort mechanism the divzero/bounds checks use
// (codegen_emit_divzero_check, expression_codegen.c: icmp against null,
// conditional branch to a panic block that calls goo_panic(message) and
// terminates with `unreachable`, else fall through). Fires ONLY on this
// INDIRECT call site — a direct named-function call (LLVMIsAFunction
// branch above) can never be nil, so it stays unconditional and unchanged.
static void codegen_emit_funcnil_check(CodeGenerator* codegen, LLVMValueRef fn_ptr,
                                        ASTNode* expr) {
    (void)expr;
    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
    if (!panic_fn) return;  // no panic symbol: emit the call unguarded

    LLVMValueRef null_ptr = LLVMConstNull(LLVMTypeOf(fn_ptr));
    LLVMValueRef isnil = LLVMBuildICmp(codegen->builder, LLVMIntEQ, fn_ptr, null_ptr, "funcnil");
    LLVMBasicBlockRef panic_bb = codegen_create_block(codegen, "funcnil.panic");
    LLVMBasicBlockRef cont_bb = codegen_create_block(codegen, "funcnil.cont");
    LLVMBuildCondBr(codegen->builder, isnil, panic_bb, cont_bb);

    codegen_set_insert_point(codegen, panic_bb);
    LLVMValueRef msg = LLVMBuildGlobalStringPtr(codegen->builder,
                                                "call of nil function", "funcnil_msg");
    LLVMValueRef args[1] = { msg };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn, args, 1, "");
    LLVMBuildUnreachable(codegen->builder);

    codegen_set_insert_point(codegen, cont_bb);
}
#endif

#if LLVM_AVAILABLE
// P4.7 (packages-B, B3): compute the "slot" argument (void**, bitcast) a
// goo_sync_* wrapper expects — the ADDRESS of the receiver's single opaque-
// pointer field, which for a one-field struct at offset 0 is simply the
// struct's own address. Every sync method has a pointer receiver (Go
// convention: all sync primitives mutate shared state), so this always
// either auto-addresses a value receiver or passes a pointer value through,
// mirroring the general ptr_recv logic a few hundred lines below but
// specialized (no embedding/promotion possible — Mutex/WaitGroup have no
// fields a user program can see, let alone embed).
static LLVMValueRef codegen_sync_receiver_slot(CodeGenerator* codegen, TypeChecker* checker,
                                                ASTNode* recv_expr, Type* recv_type, Position pos) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    int recv_is_ptr_value = recv_type && recv_type->kind == TYPE_POINTER;

    if (!recv_is_ptr_value) {
        // Auto-address-of: `mu.Lock()` on an addressable `sync.Mutex` value
        // is `(&mu).Lock()`, same as any other pointer-receiver call.
        ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, recv_expr);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, pos,
                          "cannot call sync method on non-addressable value");
            return NULL;
        }
        return LLVMBuildBitCast(codegen->builder, addr->llvm_value, void_ptr_type, "sync.slot");
    }

    // Receiver expression is already *Mutex/*WaitGroup-typed: an identifier
    // auto-loads to the pointer value; a selector/index lvalue yields the
    // field's storage ADDRESS and needs one load to reach the pointer
    // itself (same rule codegen_generate_channel_send applies to a
    // struct-field channel operand — see lowlevel_codegen.c).
    ValueInfo* pv = codegen_generate_expression(codegen, checker, recv_expr);
    if (!pv) return NULL;
    LLVMValueRef ptr = pv->llvm_value;
    if (pv->is_lvalue && pv->goo_type) {
        LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
        if (pt) ptr = LLVMBuildLoad2(codegen->builder, pt, ptr, "sync.recv_load");
    }
    value_info_free(pv);
    return LLVMBuildBitCast(codegen->builder, ptr, void_ptr_type, "sync.slot");
}

static ValueInfo* codegen_generate_sync_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type) {
    const char* tn = type_receiver_name(recv_type);
    if (!tn) {
        codegen_error(codegen, expr->pos, "internal: cannot resolve sync receiver type name");
        return NULL;
    }

    const char* runtime_fn = NULL;
    int has_delta = 0;
    if (strcmp(tn, "Mutex") == 0) {
        if (strcmp(msel->selector, "Lock") == 0) runtime_fn = "goo_sync_mutex_lock";
        else if (strcmp(msel->selector, "Unlock") == 0) runtime_fn = "goo_sync_mutex_unlock";
    } else if (strcmp(tn, "WaitGroup") == 0) {
        if (strcmp(msel->selector, "Add") == 0) { runtime_fn = "goo_sync_wg_add"; has_delta = 1; }
        else if (strcmp(msel->selector, "Done") == 0) runtime_fn = "goo_sync_wg_done";
        else if (strcmp(msel->selector, "Wait") == 0) runtime_fn = "goo_sync_wg_wait";
    }
    if (!runtime_fn) {
        codegen_error(codegen, expr->pos, "internal: unknown sync method '%s' on %s",
                      msel->selector, tn);
        return NULL;
    }

    LLVMValueRef slot = codegen_sync_receiver_slot(codegen, checker, msel->expr, recv_type, expr->pos);
    if (!slot) return NULL;

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef void_type = LLVMVoidTypeInContext(ctx);

    LLVMTypeRef param_types[2];
    unsigned param_count = 1;
    param_types[0] = void_ptr_type;  // void** slot, passed as an opaque i8*
    if (has_delta) {
        param_types[1] = LLVMInt64TypeInContext(ctx);
        param_count = 2;
    }
    LLVMTypeRef fn_type = LLVMFunctionType(void_type, param_types, param_count, 0);

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_fn);
    if (!fn) fn = LLVMAddFunction(codegen->module, runtime_fn, fn_type);

    LLVMValueRef args[2];
    args[0] = slot;
    if (has_delta) {
        if (!call->args) {
            codegen_error(codegen, expr->pos, "internal: WaitGroup.Add missing delta argument");
            return NULL;
        }
        ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
        if (!dv) return NULL;
        LLVMValueRef delta = dv->llvm_value;
        if (dv->is_lvalue && dv->goo_type) {
            LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
            if (dt) delta = LLVMBuildLoad2(codegen->builder, dt, delta, "wg.delta_load");
        }
        int src_signed = dv->goo_type ? type_is_signed(dv->goo_type) : 1;
        delta = codegen_coerce_to_type(codegen, delta, src_signed, LLVMInt64TypeInContext(ctx));
        args[1] = delta;
        value_info_free(dv);
    }

    LLVMBuildCall2(codegen->builder, fn_type, fn, args, param_count, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

// `goo test`: lower a *testing.T method call to the goo_testing_* runtime.
//
// RECEIVER CONTRACT, and it differs from sync's. sync.Mutex's runtime wrappers
// take the ADDRESS OF the struct's one opaque field, because the field is where
// the pthread handle lives. testing.T is the other way round: goo_testing_run
// hands the test function `&t` — a GooTest* — and the Goo side receives that as
// its `*testing.T` parameter, so the RECEIVER POINTER ITSELF is the handle.
// There is no field to address; passing a slot here would hand the runtime a
// pointer to the wrong thing.
//
// Arguments are formatted by codegen_generate_fmt_sprintln_call, reusing the
// exact machinery fmt.Sprintln uses. That function reads only call->args and
// never inspects call->function, so it works verbatim on a t.Error(...) node.
// Go's t.Error is defined as t.log(fmt.Sprintln(args...)), so this is the same
// space-joining rule, and the runtime trims the trailing newline Sprintln adds.
//
// The call site's file and line are passed down explicitly: the runtime has no
// other way to produce Go's "file:line: message" log prefix.
static ValueInfo* codegen_generate_testing_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, CallExprNode* call,
                                                       SelectorExprNode* msel, Type* recv_type) {
    const char* sel = msel->selector;
    int is_error  = strcmp(sel, "Error") == 0;
    int is_log    = strcmp(sel, "Log") == 0;
    int is_fail   = strcmp(sel, "Fail") == 0;
    int is_errorf = strcmp(sel, "Errorf") == 0;
    int is_logf   = strcmp(sel, "Logf") == 0;
    // Fatal* and FailNow are Error*/Fail plus a stop; the stop is a separate
    // runtime call emitted last, after any message has been logged, so the
    // message is not lost to the jump.
    int is_fatal   = strcmp(sel, "Fatal") == 0;
    int is_fatalf  = strcmp(sel, "Fatalf") == 0;
    int is_failnow = strcmp(sel, "FailNow") == 0;
    if (!is_error && !is_log && !is_fail && !is_errorf && !is_logf &&
        !is_fatal && !is_fatalf && !is_failnow) {
        codegen_error(codegen, expr->pos, "internal: unknown testing.T method '%s'", sel);
        return NULL;
    }

    // The receiver VALUE is the handle (see contract above).
    ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!rv) return NULL;
    LLVMValueRef recv = rv->llvm_value;
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) recv = LLVMBuildLoad2(codegen->builder, rt, recv, "t.recv");
    }
    value_info_free(rv);
    (void)recv_type;

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_type = LLVMVoidTypeInContext(ctx);
    LLVMTypeRef ptr_type  = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_type  = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    // Error marks the test failed BEFORE logging, so a Fatal-shaped extension
    // (Task 4) can reuse this ordering unchanged.
    if (is_error || is_errorf || is_fail || is_fatal || is_fatalf || is_failnow) {
        LLVMTypeRef fail_ty = LLVMFunctionType(void_type, &ptr_type, 1, 0);
        LLVMValueRef fail_fn = LLVMGetNamedFunction(codegen->module, "goo_testing_fail");
        if (!fail_fn) fail_fn = LLVMAddFunction(codegen->module, "goo_testing_fail", fail_ty);
        LLVMValueRef fargs[] = { recv };
        LLVMBuildCall2(codegen->builder, fail_ty, fail_fn, fargs, 1, "");
    }

    if (is_error || is_log || is_errorf || is_logf || is_fatal || is_fatalf) {
        // The -f variants hand the WHOLE call node to fmt.Sprintf's own
        // lowering. That function reads the format from call->args's first
        // element and requires it to be a literal — which holds here, because a
        // test file writes the format inline. Reusing it is the point: one
        // implementation of %-verb semantics, not two.
        //
        // The non-f variants use Sprintln's lowering, matching Go's definition
        // of t.Error as t.log(fmt.Sprintln(args...)); the runtime trims the
        // trailing newline that adds.
        ValueInfo* msg = (is_errorf || is_logf || is_fatalf)
            ? codegen_generate_sprintf_call(codegen, checker, expr)
            : codegen_generate_fmt_sprintln_call(codegen, checker, expr);
        if (!msg) return NULL;

        const char* file = expr->pos.filename ? expr->pos.filename : "?";
        LLVMValueRef file_str = fmt_sprintf_lit(codegen, string_llvm, file);
        LLVMValueRef line_val = LLVMConstInt(i64_type, (unsigned long long)expr->pos.line, 0);

        LLVMTypeRef log_params[] = { ptr_type, string_llvm, i64_type, string_llvm };
        LLVMTypeRef log_ty = LLVMFunctionType(void_type, log_params, 4, 0);
        LLVMValueRef log_fn = LLVMGetNamedFunction(codegen->module, "goo_testing_log");
        if (!log_fn) log_fn = LLVMAddFunction(codegen->module, "goo_testing_log", log_ty);

        LLVMValueRef largs[] = { recv, file_str, line_val, msg->llvm_value };
        LLVMBuildCall2(codegen->builder, log_ty, log_fn, largs, 4, "");
        value_info_free(msg);
    }

    // Emitted LAST: goo_testing_failnow does not return (it longjmps back into
    // goo_testing_run's frame), so anything after it would be unreachable — the
    // message above has to be logged first.
    if (is_fatal || is_fatalf || is_failnow) {
        LLVMTypeRef fn_ty = LLVMFunctionType(void_type, &ptr_type, 1, 0);
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_testing_failnow");
        if (!fn) fn = LLVMAddFunction(codegen->module, "goo_testing_failnow", fn_ty);
        LLVMValueRef a[] = { recv };
        LLVMBuildCall2(codegen->builder, fn_ty, fn, a, 1, "");
    }

    (void)call;
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

// P4.6 (packages-C, C1): time.Time's only method. UnixNano is a VALUE
// receiver (Go: `func (t Time) UnixNano() int64`) — unlike every sync
// method (always a pointer receiver mutating shared state), Time is an
// immutable value type, so this is a plain field EXTRACT: no runtime call,
// no addressability requirement (a call-result rvalue like
// `time.Now().UnixNano()` works with no address to take).
static ValueInfo* codegen_generate_time_method_call(CodeGenerator* codegen, TypeChecker* checker,
                                                     ASTNode* expr, CallExprNode* call,
                                                     SelectorExprNode* msel, Type* recv_type) {
    (void)call;
    const char* tn = type_receiver_name(recv_type);
    if (!tn || strcmp(tn, "Time") != 0 || strcmp(msel->selector, "UnixNano") != 0) {
        codegen_error(codegen, expr->pos, "internal: unknown time method '%s' on %s",
                      msel->selector, tn ? tn : "?");
        return NULL;
    }

    ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
    if (!rv) {
        return NULL;
    }
    LLVMValueRef recv_val = rv->llvm_value;
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) recv_val = LLVMBuildLoad2(codegen->builder, rt, recv_val, "time.recv");
    }
    value_info_free(rv);

    LLVMValueRef nanos = LLVMBuildExtractValue(codegen->builder, recv_val, 0, "time.unixnano");
    return value_info_new(NULL, nanos, type_checker_get_builtin(checker, TYPE_INT64));
}
#endif

// Task C (explicit generic instantiation, f[T](...)): every generic/comptime
// call-rewiring branch below extracts an IdentifierNode from call->function
// to mangle the monomorphized instance symbol — historically always a bare
// AST_IDENTIFIER (`f(...)`). An explicitly instantiated call's function is
// instead an AST_INDEX_EXPR wrapping that same identifier (`f[int](...)`
// parses as CallExpr(IndexExpr(f, int), args) — Go's own grammar shape, see
// the checker-side dispatch in expression_checker.c for the full design).
// This helper recognizes BOTH shapes so every mangling site below stays a
// single mirrored guard change rather than a duplicated branch per shape.
// Returns NULL for anything else (a genuine index expression, e.g. `arr[i]
// ()` calling a function-slice element) — safe to call unconditionally:
// `arr` there is never `is_generic`/never routed through call->type_arg_
// count > 0 by the checker, so these call sites never even reach this
// helper for that shape (each guard below is additionally conditioned on
// call->type_arg_count > 0 or call->comptime_value_arg_count > 0).
static IdentifierNode* codegen_call_ident_callee(ASTNode* func_node) {
    if (!func_node) return NULL;
    if (func_node->type == AST_IDENTIFIER) return (IdentifierNode*)func_node;
    if (func_node->type == AST_INDEX_EXPR) {
        ASTNode* base = ((IndexExprNode*)func_node)->expr;
        if (base && base->type == AST_IDENTIFIER) return (IdentifierNode*)base;
    }
    return NULL;
}

// Coerce an ALREADY-EVALUATED argument to its declared parameter type:
// nullable auto-wrap (`?T`) followed by interface boxing. Both arms need the
// parameter's GOO `Type*`, not just its LLVM lowering — `{i1, T}` and
// `{ptr, ptr}` cannot be reconstructed from the lowered parameter type alone
// — and both load an lvalue argument internally before wrapping. The general
// lvalue-load fallthrough at each call site covers the case where NEITHER arm
// fires (see its comment in the plain-call loop for why that is not a
// duplicate of the loads here).
//
// Shared by the plain-call and method-call argument loops. The method loop
// originally mirrored only that general-load arm (ef51fda), so a method with
// an interface- or nullable-typed parameter failed LLVM module verification
// for EVERY argument shape — the raw concrete value was handed to a
// signature declaring `{ptr, ptr}` or `{i1, T}`. Extracted rather than
// copied a third time: three near-identical arms across two loops is what
// let them drift apart in the first place.
//
// Mutates arg_val->llvm_value / ->goo_type in place. Returns 1 on success, 0
// on failure (codegen_interface_box has already emitted the diagnostic); the
// caller owns arg_val either way.
int codegen_coerce_arg_to_param(CodeGenerator* codegen, TypeChecker* checker,
                                Type* param_type, ValueInfo* arg_val, Position pos) {
    if (!param_type || !arg_val) return 1;

    // Auto-wrap a bare value into the param's nullable type. If the
    // argument is already nullable (e.g. passing a `?int` variable),
    // no wrapping is needed.
    if (param_type->kind == TYPE_NULLABLE &&
        arg_val->goo_type && arg_val->goo_type->kind != TYPE_NULLABLE) {
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "argld");
                arg_val->is_lvalue = 0;
            }
        }
        arg_val->llvm_value = codegen_create_nullable_with_value(
            codegen, param_type, arg_val->llvm_value, arg_val->goo_type);
        if (!arg_val->llvm_value) {
            return 0;
        }
        arg_val->goo_type = param_type;
    }

    // Box a concrete argument into an interface parameter (P4-5).
    if (codegen_needs_interface_box(codegen, param_type, arg_val->goo_type)) {
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "ifargld");
                arg_val->is_lvalue = 0;
            }
        }
        LLVMValueRef boxed = codegen_interface_box(codegen, checker, param_type,
                                                   arg_val->goo_type, arg_val->llvm_value, pos);
        if (!boxed) return 0;
        arg_val->llvm_value = boxed;
        arg_val->goo_type = param_type;
    }

    return 1;
}

// Build the single packed-slice argument a variadic callee expects, from the
// trailing actuals starting at `first_trailing` (which may be NULL when none
// were given). Returns the slice value, or NULL on failure with a diagnostic
// already emitted.
//
// Two shapes, matching Go's slice-sugar model (this is NOT C varargs):
//   - `f(a, b, c)` packs the trailing actuals into a fresh slice, via the
//     SAME construction helper the `[]T{...}` literal path uses, so each
//     element gets the identical nullable-wrap / interface-box /
//     constant-width-normalize / slice_coerce_elem treatment a literal's
//     elements get. Zero trailing actuals is exactly the `first_elem == NULL`
//     empty-literal case that helper already handles.
//   - `f(s...)` passes `s` straight through with NO copy, preserving Go's
//     aliasing semantics (a golden pins `mut(s...)` mutating s[0]). The
//     checker has already guaranteed `s` is the sole trailing node and is
//     []E with E the variadic element type. The lvalue load mirrors the
//     fixed-arg path's; the resulting {ptr,len,cap} aggregate is the exact
//     by-value shape codegen_build_slice_from_elems itself returns, so both
//     shapes hand the caller an identical representation.
//
// Shared by the plain-call and method-call argument loops. The method loop
// had NO variadic handling at all — it was purely 1:1 positional, so every
// `a.m(1, 2, 3)` against a `...T` parameter failed LLVM module verification
// ("Incorrect number of arguments passed to called function!"). That is the
// same two-loops-drift failure that motivated codegen_coerce_arg_to_param
// above, which is precisely why this is extracted rather than copied.
static ValueInfo* codegen_emit_variadic_pack(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* first_trailing, int has_spread,
                                             Type* slice_type, Position pos) {
    if (has_spread) {
        ValueInfo* spread_val = codegen_generate_expression(codegen, checker, first_trailing);
        if (!spread_val) return NULL;
        if (spread_val->is_lvalue && spread_val->goo_type) {
            LLVMTypeRef st = codegen_type_to_llvm(codegen, spread_val->goo_type);
            if (st) {
                spread_val->llvm_value = LLVMBuildLoad2(codegen->builder,
                    st, spread_val->llvm_value, "spreadld");
                spread_val->is_lvalue = 0;
            }
        }
        return spread_val;
    }
    return codegen_build_slice_from_elems(codegen, checker, first_trailing, slice_type, pos);
}

// Emit ONE fixed (non-variadic-tail) call argument, fully coerced to its
// declared parameter, and write the resulting value to *out. Returns 1 on
// success, 0 on failure with a diagnostic already emitted.
//
// The five steps, in the order the call paths established them:
//   1. nil-literal pre-evaluation — a bare `nil` carries no type context of its
//      own, so a `?T` or nilable-ref parameter builds its null value from the
//      DECLARED type instead of evaluating the literal.
//   2. evaluate the argument expression (exactly once).
//   3. comptime array-length enforcement, for the length compatibility the
//      checker DEFERRED on a comptime-length array argument
//      (type_check_call_expr's comptime_len_deferred): a genuine mismatch at
//      THIS instance is a clean instance-named failure rather than invalid IR
//      passing a differently-sized aggregate.
//   4. nullable auto-wrap then interface box (codegen_coerce_arg_to_param).
//   5. the general lvalue load — the fallthrough for when NEITHER arm in (4)
//      fired, since those load internally — then numeric width coercion.
//
// THIRD extraction in this family, and the reason for it: every argument loop
// that grew its own copy of these steps has drifted. The method loop mirrored
// only step 5's general load, so an interface- or `?T`-typed parameter failed
// module verification for every argument shape (fixed by extracting step 4 into
// codegen_coerce_arg_to_param, PR #220); it then had no variadic concept at all
// (fixed by extracting codegen_emit_variadic_pack, PR #224); and the
// interface-DISPATCH loop had none of the five, being a bare 1:1 positional walk
// — raw element addresses for lvalues, unboxed concretes for `...any`, and no
// pack. Three copies of five steps is what let them drift, so all three loops
// now call THIS instead of carrying their own.
//
// `param_llvm` is supplied by the caller rather than derived here, because the
// loops legitimately differ on where the target type comes from: the method loop
// reads the real LLVM function type (LLVMGetParamTypes off the resolved callee),
// while the plain-call and dispatch loops lower the declared Goo param type.
// Pass NULL to skip width coercion entirely. Coercion is applied
// unconditionally when it IS supplied — matching the method loop's long-standing
// behavior rather than the plain loop's additional type_is_numeric gate, which
// was redundant: codegen_coerce_to_type only ever acts on int/float LLVM kinds
// and returns the value untouched for matching types, aggregates and pointers.
// The gate could only have suppressed a coercion between two DIFFERENT-width
// LLVM integers, which is precisely the case that would already be invalid IR.
static int codegen_emit_fixed_call_arg(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* arg, Type* param_type,
                                       LLVMTypeRef param_llvm, LLVMValueRef* out) {
    if (!arg || !out) return 0;

    if (param_type &&
        (param_type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(param_type)) &&
        arg->type == AST_LITERAL &&
        ((LiteralNode*)arg)->literal_type == TOKEN_NIL) {
        ValueInfo* nil_val = codegen_generate_null_literal(codegen, checker, param_type);
        if (!nil_val) return 0;
        *out = nil_val->llvm_value;
        value_info_free(nil_val);
        return 1;
    }

    ValueInfo* arg_val = codegen_generate_expression(codegen, checker, arg);
    if (!arg_val) return 0;

    if (param_type && arg_val->goo_type &&
        param_type->kind == TYPE_ARRAY &&
        arg_val->goo_type->kind == TYPE_ARRAY &&
        (param_type->data.array.comptime_length ||
         arg_val->goo_type->data.array.comptime_length) &&
        param_type->data.array.length != arg_val->goo_type->data.array.length) {
        codegen_error(codegen, arg->pos,
            "cannot pass [%zu]-length array to [%zu]-length array parameter in comptime instance '%s'",
            arg_val->goo_type->data.array.length,
            param_type->data.array.length,
            codegen->symbol_override ? codegen->symbol_override : "?");
        value_info_free(arg_val);
        return 0;
    }

    if (!codegen_coerce_arg_to_param(codegen, checker, param_type, arg_val, arg->pos)) {
        value_info_free(arg_val);
        return 0;
    }

    if (arg_val->is_lvalue && arg_val->goo_type) {
        LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
        if (at) {
            arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at,
                                                 arg_val->llvm_value, "argld");
            arg_val->is_lvalue = 0;
        }
    }

    LLVMValueRef v = arg_val->llvm_value;
    if (param_llvm) {
        int src_signed = arg_val->goo_type ? type_is_signed(arg_val->goo_type) : 1;
        v = codegen_coerce_to_type(codegen, v, src_signed, param_llvm);
    }
    *out = v;
    value_info_free(arg_val);
    return 1;
}

ValueInfo* codegen_generate_call_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if LLVM_AVAILABLE
    if (!codegen || !checker || !expr || (expr->type != AST_CALL_EXPR)) {
        return NULL;
    }
    const CallExprNode* call = (const CallExprNode*)expr;
    if (codegen_call_boxes_args(checker, call)) {
        // Go evaluates all the arguments before it formats or prints the first (#536).
        const struct HeldValue* outer = codegen->held;
        const bool held = codegen_hold_calls(codegen, checker, call->function) &&
                          codegen_hold_boxed_args(codegen, checker, call->args);
        ValueInfo* result = held ? generate_call_expr(codegen, checker, expr) : NULL;
        codegen_drop_held(codegen, outer);
        return result;
    }
#endif
    return generate_call_expr(codegen, checker, expr);
}

static ValueInfo* generate_call_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    CallExprNode* call = (CallExprNode*)expr;

    // Check for built-in functions first
    if (call->function->type == AST_IDENTIFIER) {
        IdentifierNode* func_name = (IdentifierNode*)call->function;
        if (strcmp(func_name->name, "make_chan") == 0) {
            return codegen_generate_make_chan_call(codegen, checker, expr);
        }
        // string(x) where x is ANY integer kind (Task 2, port unblocker). The
        // checker has already validated x (any integer kind, including
        // TYPE_CHAR) and stamped TYPE_STRING on expr->node_type — see the
        // "string(x)" arm in expression_checker.c, placed ahead of ITS
        // generic numeric-conversion gate for the same reason this arm is
        // placed ahead of the generic numeric-conversion codegen below.
        // Unlike a numeric conversion, the target width isn't the operand's
        // final representation: the runtime helper goo_string_from_rune
        // does the real work (UTF-8-encodes the value as a Unicode code
        // point), so this lowering only widens/narrows the operand to the
        // i32 that helper expects (codegen_numeric_convert, reused from the
        // numeric-conversion path below) and calls it. Scope: rune/byte->
        // string ONLY — []byte(s)/string([]byte) are out of scope and never
        // reach here (the checker rejects a non-integer/non-char source).
        //
        // Mirror the checker's shadowing gate (see the numeric-conversion
        // comment below for the rationale): a user `func string(...)` makes
        // `string(x)` an ordinary call, not a conversion.
        if (strcmp(func_name->name, "string") == 0 && call->args && !call->args->next
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
            if (!src) return NULL;
            LLVMValueRef sval = src->llvm_value;
            if (src->is_lvalue && src->goo_type) {
                LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
                if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "conv_load");
            }

            // string(b) where b is []byte (Task 2, stdlib unblocker): the
            // checker has already confirmed b's element kind is the byte
            // kind (see the checker's "string" arm, expression_checker.c),
            // ahead of the rune/int path below — a slice source never
            // reaches that path. Go copies on conversion: goo_cstr_from_bytes
            // allocates+memcpy's a fresh NUL-terminated buffer rather than
            // aliasing the slice's backing store.
            if (src->goo_type && src->goo_type->kind == TYPE_SLICE) {
                LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, sval, 0, "strconv_sl_data");
                LLVMValueRef data_len = LLVMBuildExtractValue(codegen->builder, sval, 1, "strconv_sl_len");
                value_info_free(src);

                // goo_cstr_from_bytes is not registered by
                // runtime_integration.c (out of this task's file allowlist)
                // — declare it lazily here on first use, the same
                // lazy-fallback pattern this arm already uses below for
                // goo_string_from_rune.
                LLVMValueRef to_cstr_fn = LLVMGetNamedFunction(codegen->module, "goo_cstr_from_bytes");
                if (!to_cstr_fn) {
                    LLVMTypeRef i8_ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
                    LLVMTypeRef i64_l = LLVMInt64TypeInContext(codegen->context);
                    // data is void* at the C ABI level; i8* is bit-compatible.
                    LLVMTypeRef params[] = { i8_ptr, i64_l };
                    LLVMTypeRef fn_type = LLVMFunctionType(i8_ptr, params, 2, 0);
                    to_cstr_fn = LLVMAddFunction(codegen->module, "goo_cstr_from_bytes", fn_type);
                }
                LLVMValueRef cstr_args[] = { data_ptr, data_len };
                LLVMValueRef cstr = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(to_cstr_fn),
                                                   to_cstr_fn, cstr_args, 2, "strconv_cstr");

                LLVMTypeRef string_l = LLVMStructTypeInContext(codegen->context,
                    (LLVMTypeRef[]){
                        LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                        LLVMInt64TypeInContext(codegen->context)
                    }, 2, 0);
                LLVMValueRef sresult = LLVMGetUndef(string_l);
                sresult = LLVMBuildInsertValue(codegen->builder, sresult, cstr, 0, "strconv_str_data");
                sresult = LLVMBuildInsertValue(codegen->builder, sresult, data_len, 1, "strconv_str_len");
                return value_info_new(NULL, sresult, type_checker_get_builtin(checker, TYPE_STRING));
            }

            Type* i32_type = type_checker_get_builtin(checker, TYPE_INT32);
            LLVMTypeRef i32_l = LLVMInt32TypeInContext(codegen->context);
            LLVMValueRef rune_val = codegen_numeric_convert(codegen, sval, src->goo_type, i32_type, i32_l);
            value_info_free(src);

            // goo_string_from_rune is not registered by runtime_integration.c
            // (out of this task's file allowlist) — declare it lazily here
            // on first use, the same lazy-fallback pattern statement_codegen.c
            // uses for goo_string_new in the map-range lowering (its
            // goo_string_new comment explains why: avoids widening the
            // central runtime_integration.c table for a single call site).
            // The struct layout {i8*, i64} mirrors runtime_integration.c's
            // string_type exactly (goo_string_t: {char* data; size_t length}).
            LLVMValueRef from_rune_fn = LLVMGetNamedFunction(codegen->module, "goo_string_from_rune");
            if (!from_rune_fn) {
                LLVMTypeRef string_l = LLVMStructTypeInContext(codegen->context,
                    (LLVMTypeRef[]){
                        LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                        LLVMInt64TypeInContext(codegen->context)
                    }, 2, 0);
                LLVMTypeRef params[] = { i32_l };
                LLVMTypeRef fn_type = LLVMFunctionType(string_l, params, 1, 0);
                from_rune_fn = LLVMAddFunction(codegen->module, "goo_string_from_rune", fn_type);
            }
            LLVMValueRef args[] = { rune_val };
            LLVMValueRef result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_rune_fn),
                                                 from_rune_fn, args, 1, "str_from_rune");
            return value_info_new(NULL, result, type_checker_get_builtin(checker, TYPE_STRING));
        }
        // Builtin numeric type conversion `T(x)` (F2). The type checker has
        // already validated the single numeric/char argument and stamped the
        // target type on expr->node_type. Evaluate the operand and emit the
        // appropriate cast.
        //
        // Mirror the checker's shadowing gate: Go permits a user symbol to
        // shadow a predeclared type name, so `func int(n int) int` makes
        // `int(5)` a CALL, not a conversion. The name alone is not enough to
        // decide — consult the symbol table (call_codegen_name_is_user_
        // shadowed above: a non-builtin hit means the name is shadowed). At
        // codegen time every top-level function lives in the (persisted)
        // global scope regardless of source order, so this needs no
        // forward-reference fallback: fall through to the ordinary call path
        // instead of silently converting. Without this, `int(5)` printed 5
        // (conversion) rather than 105 (the user's function) — a silent
        // miscompile of code that is legal in Go.
        if (is_builtin_conv_name(func_name->name) && call->args && !call->args->next
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            Type* target = expr->node_type;
            if (!target) {
                codegen_error(codegen, expr->pos, "conversion: missing resolved target type");
                return NULL;
            }
            ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
            if (!src) return NULL;
            LLVMValueRef sval = src->llvm_value;
            if (src->is_lvalue && src->goo_type) {
                LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
                if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "conv_load");
            }
            LLVMTypeRef to_l = codegen_type_to_llvm(codegen, target);
            if (!to_l) { value_info_free(src); return NULL; }
            LLVMValueRef out = codegen_numeric_convert(codegen, sval, src->goo_type, target, to_l);
            value_info_free(src);
            return value_info_new(NULL, out, target);
        }
        // Conversion to a NAMED non-struct type: `IntSlice(xs)`, `MyInt(n)`.
        // The checker admitted it and stamped the named target on the node
        // (see its named-type conversion arm), so the only question here is
        // how to lower it.
        //
        // The discriminator matches the checker's: an is_builtin Variable
        // whose type is not a function is a TYPE NAME, not a value. Anything
        // else falls through to the ordinary call path unchanged.
        if (call->args && !call->args->next &&
            !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            Variable* tv = type_checker_lookup_variable(checker, func_name->name);
            Type* named = (tv && tv->is_builtin && tv->type &&
                           tv->type->kind != TYPE_FUNCTION) ? tv->type : NULL;
            int convertible_kind = named &&
                (named->kind == TYPE_SLICE || named->kind == TYPE_MAP ||
                 named->kind == TYPE_STRING || named->kind == TYPE_BOOL ||
                 type_is_numeric(named));
            if (convertible_kind) {
                Type* target = expr->node_type ? expr->node_type : named;
                ValueInfo* src = codegen_generate_expression(codegen, checker, call->args);
                if (!src) return NULL;
                LLVMValueRef sval = src->llvm_value;
                if (src->is_lvalue && src->goo_type) {
                    LLVMTypeRef st = codegen_type_to_llvm(codegen, src->goo_type);
                    if (st) sval = LLVMBuildLoad2(codegen->builder, st, sval, "nconv_load");
                }
                // A named AGGREGATE (slice/map/string) has the identical LLVM
                // representation as its underlying type — the name exists only
                // in the type system, to carry a method set. So the conversion
                // is a pure retype with no instruction emitted. Only the
                // numeric case can actually change bits, and it reuses the
                // same helper the builtin conversion arm above uses rather
                // than growing a second width-coercion rule.
                LLVMValueRef out = sval;
                if (type_is_numeric(target)) {
                    LLVMTypeRef to_l = codegen_type_to_llvm(codegen, target);
                    if (!to_l) { value_info_free(src); return NULL; }
                    out = codegen_numeric_convert(codegen, sval, src->goo_type, target, to_l);
                }
                value_info_free(src);
                return value_info_new(NULL, out, target);
            }
        }
        if (strcmp(func_name->name, "new") == 0) {
            // new(T) -> heap-allocated *T. The type checker stored the result
            // type (*T) on the node; allocate sizeof(T) and return the raw
            // pointer typed as *T. Neither goo_alloc (malloc) nor an arena
            // block is cleared, so the zero value is stored here: without it
            // new(T) handed back whatever the freed block last held, and a
            // slice field came up with a garbage length and capacity (#533).
            Type* ptr_type = expr->node_type;
            if (!ptr_type || ptr_type->kind != TYPE_POINTER) {
                codegen_error(codegen, expr->pos, "new: missing resolved pointer type");
                return NULL;
            }
            LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, ptr_type->data.pointer.pointee_type);
            if (!elem_llvm) {
                codegen_error(codegen, expr->pos, "new: cannot lower the element type");
                return NULL;
            }
            // The size and the zero value below both need a complete type.
            GOO_ASSERT(LLVMTypeIsSized(elem_llvm));
            LLVMValueRef size = LLVMSizeOf(elem_llvm);
            LLVMValueRef p = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, expr);
            LLVMBuildStore(codegen->builder, LLVMConstNull(elem_llvm), p);
            return value_info_new(NULL, p, ptr_type);
        }
        if (strcmp(func_name->name, "make") == 0) {
            // make(map[K]V[, hint]) -> GooMapSV* (map-literal codegen's
            // path, minus the key/value inserts: src/codegen/
            // expression_codegen.c's AST_PAREN_EXPR/MapLitNode case).
            // make([]T, n[, cap]) -> {ptr,len,cap} slice header built in IR
            // over a goo_slice_alloc'd zeroed backing store (calloc = Go
            // zero values), same aggregate shape as the slice-literal path.
            Type* made_type = expr->node_type;
            if (made_type && made_type->kind == TYPE_SLICE) {
                LLVMTypeRef elem_llvm = codegen_type_to_llvm(
                    codegen, made_type->data.slice.element_type);
                if (!elem_llvm) {
                    codegen_error(codegen, expr->pos, "make: cannot lower slice element type");
                    return NULL;
                }
                // Length (2nd arg; the type checker guarantees it exists
                // and is an integer). Load if lvalue, then widen to i64
                // with signedness-correct extension.
                ValueInfo* lv = codegen_generate_expression(codegen, checker, call->args->next);
                if (!lv) return NULL;
                if (lv->is_lvalue && lv->goo_type) {
                    LLVMTypeRef lt = codegen_type_to_llvm(codegen, lv->goo_type);
                    if (lt) {
                        lv->llvm_value = LLVMBuildLoad2(codegen->builder, lt,
                                                        lv->llvm_value, "make_len_load");
                        lv->is_lvalue = 0;
                    }
                }
                LLVMValueRef len64 = codegen_widen_index(codegen, lv);
                value_info_free(lv);
                // Capacity (optional 3rd arg) defaults to the length.
                LLVMValueRef cap64 = len64;
                if (call->args->next->next) {
                    ValueInfo* cv = codegen_generate_expression(codegen, checker,
                                                                call->args->next->next);
                    if (!cv) return NULL;
                    if (cv->is_lvalue && cv->goo_type) {
                        LLVMTypeRef ct = codegen_type_to_llvm(codegen, cv->goo_type);
                        if (ct) {
                            cv->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                            cv->llvm_value, "make_cap_load");
                            cv->is_lvalue = 0;
                        }
                    }
                    cap64 = codegen_widen_index(codegen, cv);
                    value_info_free(cv);
                }
                LLVMValueRef alloc_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_alloc");
                if (!alloc_fn) {
                    codegen_error(codegen, expr->pos, "make: goo_slice_alloc unavailable");
                    return NULL;
                }
                // Go's makeslice range checks: a negative len, a negative cap,
                // or len > cap must panic. Unchecked, a negative len became a
                // slice whose len passed every later bounds check, and
                // len > cap wrote past the cap-sized backing store (C5).
                // Signed compares on the widened i64 values.
                LLVMValueRef zero64 = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 0, 1);
                LLVMValueRef len_neg = LLVMBuildICmp(codegen->builder, LLVMIntSLT,
                                                     len64, zero64, "make_len_neg");
                if (!make_emit_panic_branch(codegen, len_neg, "goo_panic_makeslice_len",
                                            "make.len_bad", "make.len_ok", expr->pos)) {
                    return NULL;
                }
                LLVMValueRef cap_neg = LLVMBuildICmp(codegen->builder, LLVMIntSLT,
                                                     cap64, zero64, "make_cap_neg");
                LLVMValueRef len_gt_cap = LLVMBuildICmp(codegen->builder, LLVMIntSGT,
                                                        len64, cap64, "make_len_gt_cap");
                LLVMValueRef cap_bad = LLVMBuildOr(codegen->builder, cap_neg, len_gt_cap,
                                                   "make_cap_bad");
                if (!make_emit_panic_branch(codegen, cap_bad, "goo_panic_makeslice_cap",
                                            "make.cap_bad", "make.cap_ok", expr->pos)) {
                    return NULL;
                }
                // Allocate CAP elements (not len) so writes within capacity
                // after a future reslice stay in bounds.
                LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
                LLVMValueRef alloc_args[2] = { cap64, elem_size };
                LLVMValueRef data = LLVMBuildCall2(codegen->builder,
                                                   LLVMGlobalGetValueType(alloc_fn),
                                                   alloc_fn, alloc_args, 2, "make_slice_data");
                LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, made_type);
                LLVMValueRef slice_val = LLVMGetUndef(slice_llvm);
                slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, data, 0, "slice_ptr");
                slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, len64, 1, "slice_len");
                slice_val = LLVMBuildInsertValue(codegen->builder, slice_val, cap64, 2, "slice_cap");
                return value_info_new(NULL, slice_val, made_type);
            }
            if (made_type && made_type->kind == TYPE_CHANNEL) {
                // make(chan T[, capacity]) -> buffered/unbuffered channel.
                // codegen_generate_make_chan_call reads expr->node_type
                // (the resolved TYPE_CHANNEL, already stamped above) for
                // the element size/ABI layout and call->args->next for the
                // optional capacity expression — it never inspects
                // call->args[0] itself, so it is agnostic to whether that
                // node is a bare type-name identifier (make_chan(T, n)) or
                // a chan_type AST node (make(chan T, n)). Reused as-is
                // rather than duplicating the ABI-size/capacity plumbing.
                return codegen_generate_make_chan_call(codegen, checker, expr);
            }
            if (!made_type || made_type->kind != TYPE_MAP) {
                codegen_error(codegen, expr->pos, "make: missing resolved map or slice type");
                return NULL;
            }
            // The optional size hint is evaluated for side effects (Go
            // allows an arbitrary expression there) and discarded — the
            // list-backed map runtime has no pre-sizing to apply it to.
            if (call->args && call->args->next) {
                ValueInfo* hint = codegen_generate_expression(codegen, checker, call->args->next);
                if (!hint) return NULL;
                value_info_free(hint);
            }
            LLVMValueRef new_fn = LLVMGetNamedFunction(codegen->module, "goo_map_new_sv");
            if (!new_fn) {
                codegen_error(codegen, expr->pos, "make: goo_map_new_sv unavailable");
                return NULL;
            }
            LLVMValueRef key_kind = LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                                                 codegen_map_key_kind(made_type->data.map.key_type), 0);
            // A struct key needs the synthesized per-field comparator so the
            // runtime's key_kind==STRUCT arm can call it (goo_map_key_eq,
            // runtime.c); an interface key needs the runtime's
            // goo_iface_key_eq (Task 2, key_kind==IFACE); every other key
            // kind passes NULL (unused by the runtime for STRING/INLINE).
            LLVMValueRef keyeq_ptr;
            LLVMTypeRef keyeq_ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
            if (made_type->data.map.key_type && made_type->data.map.key_type->kind == TYPE_STRUCT) {
                LLVMValueRef cmp_fn = codegen_get_or_emit_struct_key_eq(
                    codegen, checker, made_type->data.map.key_type);
                if (!cmp_fn) {
                    codegen_error(codegen, expr->pos,
                                  "make: failed to synthesize struct key comparator");
                    return NULL;
                }
                keyeq_ptr = LLVMBuildBitCast(codegen->builder, cmp_fn, keyeq_ptr_ty, "keyeq_ptr");
            } else if (made_type->data.map.key_type && made_type->data.map.key_type->kind == TYPE_INTERFACE) {
                LLVMValueRef cmp_fn = LLVMGetNamedFunction(codegen->module, "goo_iface_key_eq");
                if (!cmp_fn) {
                    codegen_error(codegen, expr->pos, "make: goo_iface_key_eq unavailable");
                    return NULL;
                }
                keyeq_ptr = LLVMBuildBitCast(codegen->builder, cmp_fn, keyeq_ptr_ty, "keyeq_ptr");
            } else {
                keyeq_ptr = LLVMConstPointerNull(keyeq_ptr_ty);
            }
            LLVMValueRef new_args[] = { key_kind, keyeq_ptr };
            LLVMValueRef m = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(new_fn),
                                            new_fn, new_args, 2, "make_map");
            return value_info_new(NULL, m, made_type);
        }
        if (strcmp(func_name->name, "println") == 0) {
            return codegen_generate_println_call(codegen, checker, expr);
        }
        if (strcmp(func_name->name, "panic") == 0) {
            // panic(v) -> goo_panic(message); the runtime prints "panic: <msg>"
            // and abort()s. A string arg goes to goo_panic_n as (pointer,
            // length), so a substring prints only its own bytes (#529). Any
            // other arg uses a generic message (structured panic values are
            // future work). goo_panic never returns, so terminate the block
            // with `unreachable`.
            LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
            LLVMValueRef fn_n = LLVMGetNamedFunction(codegen->module, "goo_panic_n");
            if (!fn || !fn_n) {
                codegen_error(codegen, expr->pos, "goo_panic not found in module");
                return NULL;
            }
            LLVMValueRef msg = NULL;
            LLVMValueRef msg_len = NULL;
            if (call->args) {
                ValueInfo* v = codegen_generate_expression(codegen, checker, call->args);
                if (v && v->goo_type && v->goo_type->kind == TYPE_STRING) {
                    LLVMValueRef sv = v->llvm_value;
                    if (v->is_lvalue) {
                        LLVMTypeRef st = codegen_type_to_llvm(codegen, v->goo_type);
                        if (st) sv = LLVMBuildLoad2(codegen->builder, st, sv, "panic_load");
                    }
                    codegen_string_parts(codegen, sv, &msg, &msg_len);
                }
                if (v) value_info_free(v);
            }
            if (msg) {
                LLVMValueRef panic_args[] = { msg, msg_len };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn_n), fn_n, panic_args, 2, "");
            } else {
                msg = LLVMBuildGlobalStringPtr(codegen->builder, "panic", "panic_generic");
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, &msg, 1, "");
            }
            // goo_panic abort()s at runtime, so code after it is dead — but we do
            // NOT emit `unreachable` here: the surrounding statement (if-body,
            // function epilogue) adds the block terminator, and a second
            // terminator would be invalid IR. Post-panic code is emitted and
            // never executed, same as any void builtin call.
            return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
        }
        if (strcmp(func_name->name, "len") == 0 && call->args
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // len(arg) — extract field 1 (the length) from a slice or
            // string struct. Both share the `{ ptr, i64 }` layout, so
            // a single InsertValue path covers them. Array len could
            // be constant-folded; deferred until needed.
            ValueInfo* arg = codegen_generate_operand_in_place(codegen, checker, call->args);
            if (!arg) return NULL;
            // Array: len is the static element count (a compile-time constant).
            // An array is a raw [N x T] value, not a {ptr,len} aggregate, so
            // there is no header field to extract — and we return before the
            // load below so a large array is never materialized just to be
            // discarded.
            if (arg->goo_type && arg->goo_type->kind == TYPE_ARRAY) {
                LLVMValueRef n = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                              (unsigned long long)arg->goo_type->data.array.length, 0);
                value_info_free(arg);
                return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
            }
            LLVMValueRef raw = arg->llvm_value;
            if (arg->is_lvalue && arg->goo_type) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, arg->goo_type);
                if (lt) raw = LLVMBuildLoad2(codegen->builder, lt, raw, "len_load");
            }
            // TYPE_MAP lowers to an opaque i8* (GooMapSV*), not the
            // {ptr,len,cap}/{ptr,len} aggregate slices/strings share —
            // ExtractValue below would segfault on it. Route through the
            // runtime entry-count helper instead.
            if (arg->goo_type && arg->goo_type->kind == TYPE_MAP) {
                LLVMValueRef len_fn = LLVMGetNamedFunction(codegen->module, "goo_map_len_sv");
                if (!len_fn) {
                    codegen_error(codegen, expr->pos, "len: goo_map_len_sv unavailable");
                    value_info_free(arg);
                    return NULL;
                }
                LLVMValueRef map_len = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(len_fn),
                                                      len_fn, &raw, 1, "map_len");
                value_info_free(arg);
                return value_info_new(NULL, map_len, type_checker_get_builtin(checker, TYPE_INT64));
            }
            // Go: len returns `int` (i64 here) — the slice header already
            // stores the length as i64, so no truncation.
            LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, raw, 1, "len");
            value_info_free(arg);
            return value_info_new(NULL, len64, type_checker_get_builtin(checker, TYPE_INT64));
        }
        if (strcmp(func_name->name, "close") == 0 && call->args
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // close(ch) -> goo_chan_close(ptr) (P3.1). An IDENTIFIER channel
            // operand's own expression codegen already yields the runtime
            // pointer value (codegen_generate_identifier auto-loads an
            // lvalue) — but a struct-field or index channel operand
            // (`close(b.ch)`) returns the field's storage ADDRESS instead
            // (is_lvalue=1), same as any other field. Task #9: load through
            // it here, mirroring the identical guard
            // codegen_generate_channel_recv/send apply to their own channel
            // argument (lowlevel_codegen.c) — this call site was the one
            // spot that still assumed "no extra load needed".
            ValueInfo* chan_arg = codegen_generate_expression(codegen, checker, call->args);
            if (!chan_arg) return NULL;
            if (chan_arg->is_lvalue && chan_arg->goo_type) {
                LLVMTypeRef ct = codegen_type_to_llvm(codegen, chan_arg->goo_type);
                if (ct) {
                    chan_arg->llvm_value = LLVMBuildLoad2(codegen->builder, ct,
                                                          chan_arg->llvm_value, "chan_close_load");
                    chan_arg->is_lvalue = 0;
                }
            }
            LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
            LLVMTypeRef close_param_types[] = { void_ptr_type };
            LLVMTypeRef close_func_type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                                            close_param_types, 1, 0);
            LLVMValueRef close_fn = LLVMGetNamedFunction(codegen->module, "goo_chan_close");
            if (!close_fn) {
                close_fn = LLVMAddFunction(codegen->module, "goo_chan_close", close_func_type);
            }
            LLVMValueRef close_arg = chan_arg->llvm_value;
            LLVMBuildCall2(codegen->builder, close_func_type, close_fn, &close_arg, 1, "");
            value_info_free(chan_arg);
            return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
        }
        if (strcmp(func_name->name, "delete") == 0 && call->args && call->args->next
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // delete(m, k) — unlink the entry for k from m via
            // goo_map_delete_sv. Map handling mirrors the len() arm above
            // (load the map pointer if it's an lvalue); the key is packed
            // into its i64 slot via codegen_map_key_to_slot, same as every
            // other map op site (m[k] = v, src/codegen/expression_codegen.c).
            ValueInfo* map_arg = codegen_generate_expression(codegen, checker, call->args);
            if (!map_arg) return NULL;
            LLVMValueRef map_raw = map_arg->llvm_value;
            if (map_arg->is_lvalue && map_arg->goo_type) {
                LLVMTypeRef mt = codegen_type_to_llvm(codegen, map_arg->goo_type);
                if (mt) map_raw = LLVMBuildLoad2(codegen->builder, mt, map_raw, "delete_map_load");
            }
            ValueInfo* key_arg = codegen_generate_expression(codegen, checker, call->args->next);
            if (!key_arg) { value_info_free(map_arg); return NULL; }
            Type* del_key_type = (map_arg->goo_type && map_arg->goo_type->kind == TYPE_MAP)
                ? map_arg->goo_type->data.map.key_type : key_arg->goo_type;
            // Box a concrete key into an interface-typed map key BEFORE
            // slot-packing (Task 2) — no-op for every non-interface-keyed map.
            if (!codegen_box_map_key_if_needed(codegen, checker, key_arg, del_key_type, expr->pos)) {
                value_info_free(map_arg);
                value_info_free(key_arg);
                return NULL;
            }
            LLVMValueRef key_ptr = codegen_map_key_to_slot(codegen, checker, key_arg, del_key_type);
            LLVMValueRef del_fn = LLVMGetNamedFunction(codegen->module, "goo_map_delete_sv");
            if (!del_fn) {
                codegen_error(codegen, expr->pos, "delete: goo_map_delete_sv unavailable");
                value_info_free(map_arg);
                value_info_free(key_arg);
                return NULL;
            }
            LLVMValueRef args[2] = { map_raw, key_ptr };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(del_fn), del_fn, args, 2, "");
            value_info_free(map_arg);
            value_info_free(key_arg);
            return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
        }
        if (strcmp(func_name->name, "clear") == 0 && call->args
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // clear(m) / clear(s) -> void (Go 1.21). Map: one
            // goo_map_clear_sv pass (its own dedicated runtime routine,
            // sibling to goo_map_delete_sv). Slice: memset the backing
            // store over exactly `len` elements — NOT `cap`; Go leaves any
            // extra capacity beyond len untouched — the header itself
            // (data/len/cap) is never rewritten, so this is a value clear,
            // not a truncation.
            ValueInfo* arg = codegen_generate_expression(codegen, checker, call->args);
            if (!arg) return NULL;
            LLVMValueRef raw = arg->llvm_value;
            if (arg->is_lvalue && arg->goo_type) {
                LLVMTypeRef at = codegen_type_to_llvm(codegen, arg->goo_type);
                if (at) raw = LLVMBuildLoad2(codegen->builder, at, raw, "clear_load");
            }
            if (arg->goo_type && arg->goo_type->kind == TYPE_MAP) {
                LLVMValueRef clear_fn = LLVMGetNamedFunction(codegen->module, "goo_map_clear_sv");
                if (!clear_fn) {
                    codegen_error(codegen, expr->pos, "clear: goo_map_clear_sv unavailable");
                    value_info_free(arg);
                    return NULL;
                }
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(clear_fn), clear_fn, &raw, 1, "");
                value_info_free(arg);
                return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
            }
            // TYPE_SLICE — the only other kind the checker admits.
            LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, raw, 0, "clear_data");
            LLVMValueRef len  = LLVMBuildExtractValue(codegen->builder, raw, 1, "clear_len");
            LLVMTypeRef clear_elem_llvm = codegen_type_to_llvm(codegen, arg->goo_type->data.slice.element_type);
            LLVMValueRef elem_size = LLVMSizeOf(clear_elem_llvm);
            LLVMValueRef total_bytes = LLVMBuildMul(codegen->builder, len, elem_size, "clear_bytes");
            LLVMValueRef zero_byte = LLVMConstInt(LLVMInt8TypeInContext(codegen->context), 0, 0);
            LLVMBuildMemSet(codegen->builder, data, zero_byte, total_bytes, 1);
            value_info_free(arg);
            return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
        }
        if (strcmp(func_name->name, "cap") == 0 && call->args
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // cap(slice) — extract field 2 (capacity) from the 3-field slice
            // header. Mirrors len() but reads field 2 instead of field 1.
            ValueInfo* arg = codegen_generate_operand_in_place(codegen, checker, call->args);
            if (!arg) return NULL;
            // Array: cap == len == the static element count (a compile-time
            // constant); no {ptr,len,cap} header to extract. Return before the
            // load so a large array is never materialized.
            if (arg->goo_type && arg->goo_type->kind == TYPE_ARRAY) {
                LLVMValueRef n = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                                              (unsigned long long)arg->goo_type->data.array.length, 0);
                value_info_free(arg);
                return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
            }
            LLVMValueRef raw = arg->llvm_value;
            if (arg->is_lvalue && arg->goo_type) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, arg->goo_type);
                if (lt) raw = LLVMBuildLoad2(codegen->builder, lt, raw, "cap_load");
            }
            // Go: cap returns `int` (i64 here) — no truncation.
            LLVMValueRef cap64 = LLVMBuildExtractValue(codegen->builder, raw, 2, "cap");
            value_info_free(arg);
            return value_info_new(NULL, cap64, type_checker_get_builtin(checker, TYPE_INT64));
        }
        if (strcmp(func_name->name, "append") == 0 && call->args && call->args->next
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // append(dst, elem) -> slice, OR append(dst, s...) -> slice (Task
            // 4's bulk arm, selected by `has_spread`). Both share the same
            // dst-in-slot / possibly-regrown-header shape: dst is spilled to
            // a temp alloca so goo_slice_append{,_bulk}'s in-place amortized
            // grow (rewriting {data,len,cap}) is visible to the caller, which
            // stores the reloaded result back via `s = append(s, ...)`.
            Type* slice_t = expr->node_type;  // resolved by the type checker
            if (!slice_t || slice_t->kind != TYPE_SLICE) {
                codegen_error(codegen, expr->pos, "append: missing resolved slice type");
                return NULL;
            }
            LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, slice_t);
            LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, slice_t->data.slice.element_type);

            ValueInfo* sv = codegen_generate_expression(codegen, checker, call->args);
            if (!sv) return NULL;
            LLVMValueRef slice_val = sv->llvm_value;
            if (sv->is_lvalue) slice_val = LLVMBuildLoad2(codegen->builder, slice_llvm, slice_val, "append_slice");
            value_info_free(sv);

            LLVMValueRef slice_slot = codegen_create_entry_alloca(codegen, slice_llvm, "append_slice_slot");
            LLVMBuildStore(codegen->builder, slice_val, slice_slot);

            if (call->has_spread) {
                // src is []E (identical elem to dst) or, when dst's element
                // is byte, a string — extract {data,len} from whichever
                // aggregate it is, same field-0/1 convention the []byte(s)
                // conversion arm (expression_codegen.c AST_SLICE_CONVERSION)
                // uses for a string, and cap()/len() use for a slice.
                LLVMValueRef bulk_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_append_bulk");
                if (!bulk_fn) {
                    codegen_error(codegen, expr->pos, "goo_slice_append_bulk not found in module");
                    return NULL;
                }
                ValueInfo* src_v = codegen_generate_expression(codegen, checker, call->args->next);
                if (!src_v) return NULL;
                Type* src_t = src_v->goo_type;
                LLVMValueRef src_raw = src_v->llvm_value;
                if (src_v->is_lvalue && src_t) {
                    LLVMTypeRef st = codegen_type_to_llvm(codegen, src_t);
                    if (st) src_raw = LLVMBuildLoad2(codegen->builder, st, src_raw, "append_spread_src");
                }
                LLVMValueRef src_data, src_len;
                if (src_t && src_t->kind == TYPE_STRING) {
                    src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "append_spread_str_ptr");
                    src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "append_spread_str_len");
                } else {
                    src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "append_spread_slice_data");
                    src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "append_spread_slice_len");
                }
                value_info_free(src_v);

                LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
                LLVMValueRef args[] = { slice_slot, src_data, src_len, elem_size };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bulk_fn), bulk_fn, args, 4, "");
            } else {
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_slice_append");
                if (!fn) { codegen_error(codegen, expr->pos, "goo_slice_append not found in module"); return NULL; }

                ValueInfo* ev = codegen_generate_expression(codegen, checker, call->args->next);
                if (!ev) return NULL;
                if (!codegen_coerce_arg_to_param(codegen, checker,
                                                 slice_t->data.slice.element_type, ev,
                                                 call->args->next->pos)) {
                    value_info_free(ev);
                    return NULL;
                }
                LLVMValueRef elem_val = ev->llvm_value;
                if (ev->is_lvalue) {
                    LLVMTypeRef et = ev->goo_type ? codegen_type_to_llvm(codegen, ev->goo_type) : elem_llvm;
                    elem_val = LLVMBuildLoad2(codegen->builder, et, elem_val, "append_elem");
                }

                // Coerce the element to the slice's element type — the slot
                // below is elem_llvm-sized and goo_slice_append copies
                // elem_llvm's size, so a mismatched-width value stored raw
                // either leaves undef upper bytes (an int8 -5 appended onto
                // []int64 read back as 251) or OOB-writes past a narrower
                // slot (a float64 appended onto []float32 stores 8 bytes into
                // a 4-byte slot). Same source-signedness rule as the var-decl,
                // constant-rebuild, and literal-element fixes, now centralized
                // in codegen_coerce_to_type.
                int append_src_signed = ev->goo_type ? type_is_signed(ev->goo_type) : 1;
                elem_val = codegen_coerce_to_type(codegen, elem_val, append_src_signed, elem_llvm);
                value_info_free(ev);

                LLVMValueRef elem_slot = codegen_create_entry_alloca(codegen, elem_llvm, "append_elem_slot");
                LLVMBuildStore(codegen->builder, elem_val, elem_slot);

                LLVMValueRef elem_size = LLVMSizeOf(elem_llvm);
                LLVMValueRef args[] = { slice_slot, elem_slot, elem_size };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 3, "");
            }

            LLVMValueRef result = LLVMBuildLoad2(codegen->builder, slice_llvm, slice_slot, "append_result");
            return value_info_new(NULL, result, slice_t);
        }
        if (strcmp(func_name->name, "copy") == 0 && call->args && call->args->next
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // copy(dst, src) -> int (Go-exact: min(len(dst), len(src))
            // elements moved via memmove — overlap-safe). dst is always a
            // slice (typecheck-enforced); src is a slice OR, when dst's
            // element is byte, a string. copy() never resizes dst, so unlike
            // append() there is no slot/pointer indirection needed — just
            // extract each side's raw {data,len} and hand them straight to
            // goo_slice_copy_raw.
            LLVMValueRef copy_fn = LLVMGetNamedFunction(codegen->module, "goo_slice_copy_raw");
            if (!copy_fn) {
                codegen_error(codegen, expr->pos, "goo_slice_copy_raw not found in module");
                return NULL;
            }

            ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
            if (!dv) return NULL;
            Type* dst_t = dv->goo_type;
            if (!dst_t || dst_t->kind != TYPE_SLICE) {
                codegen_error(codegen, expr->pos, "copy: missing resolved destination slice type");
                value_info_free(dv);
                return NULL;
            }
            LLVMTypeRef dst_llvm = codegen_type_to_llvm(codegen, dst_t);
            LLVMValueRef dst_raw = dv->llvm_value;
            if (dv->is_lvalue) dst_raw = LLVMBuildLoad2(codegen->builder, dst_llvm, dst_raw, "copy_dst_load");
            value_info_free(dv);
            LLVMValueRef dst_data = LLVMBuildExtractValue(codegen->builder, dst_raw, 0, "copy_dst_data");
            LLVMValueRef dst_len  = LLVMBuildExtractValue(codegen->builder, dst_raw, 1, "copy_dst_len");

            ValueInfo* sv2 = codegen_generate_expression(codegen, checker, call->args->next);
            if (!sv2) return NULL;
            Type* src_t = sv2->goo_type;
            LLVMValueRef src_raw = sv2->llvm_value;
            if (sv2->is_lvalue && src_t) {
                LLVMTypeRef st = codegen_type_to_llvm(codegen, src_t);
                if (st) src_raw = LLVMBuildLoad2(codegen->builder, st, src_raw, "copy_src_load");
            }
            LLVMValueRef src_data, src_len;
            if (src_t && src_t->kind == TYPE_STRING) {
                src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "copy_src_str_ptr");
                src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "copy_src_str_len");
            } else {
                src_data = LLVMBuildExtractValue(codegen->builder, src_raw, 0, "copy_src_slice_data");
                src_len  = LLVMBuildExtractValue(codegen->builder, src_raw, 1, "copy_src_slice_len");
            }
            value_info_free(sv2);

            LLVMTypeRef copy_elem_llvm = codegen_type_to_llvm(codegen, dst_t->data.slice.element_type);
            LLVMValueRef elem_size = LLVMSizeOf(copy_elem_llvm);
            LLVMValueRef args[] = { dst_data, dst_len, src_data, src_len, elem_size };
            LLVMValueRef n = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(copy_fn),
                                            copy_fn, args, 5, "copy_n");
            return value_info_new(NULL, n, type_checker_get_builtin(checker, TYPE_INT64));
        }
        if ((strcmp(func_name->name, "min") == 0 || strcmp(func_name->name, "max") == 0) && call->args
            && !call_codegen_name_is_user_shadowed(checker, func_name->name)) {
            // min(a, b, ...) / max(a, b, ...) -> a chain of compare+select
            // folded left-to-right over the arguments, at the common type
            // the checker already resolved (type_check_minmax_call in
            // expression_checker.c stamped EVERY argument node to
            // expr->node_type, adapting untyped-constant-rooted literals as
            // needed — so every arg here already generates a value of the
            // exact same LLVM type; no further coercion is needed).
            int is_min = strcmp(func_name->name, "min") == 0;
            Type* result_t = expr->node_type;
            if (!result_t) {
                codegen_error(codegen, expr->pos, "%s: missing resolved type", func_name->name);
                return NULL;
            }
            LLVMTypeRef result_llvm = codegen_type_to_llvm(codegen, result_t);

            ValueInfo* acc_v = codegen_generate_expression(codegen, checker, call->args);
            if (!acc_v) return NULL;
            LLVMValueRef acc = acc_v->llvm_value;
            if (acc_v->is_lvalue) acc = LLVMBuildLoad2(codegen->builder, result_llvm, acc, "minmax_acc");
            value_info_free(acc_v);

            for (ASTNode* a = call->args->next; a; a = a->next) {
                ValueInfo* v = codegen_generate_expression(codegen, checker, a);
                if (!v) return NULL;
                LLVMValueRef cur = v->llvm_value;
                if (v->is_lvalue) cur = LLVMBuildLoad2(codegen->builder, result_llvm, cur, "minmax_arg");
                value_info_free(v);

                LLVMValueRef take_cur;
                if (result_t->kind == TYPE_STRING) {
                    // Lexicographic order via the same runtime comparator
                    // `<`/`>` on strings already lowers through
                    // (expression_codegen.c's codegen_string_cmp_to_i1) —
                    // reimplemented inline here since that helper is
                    // file-static in a different translation unit.
                    LLVMValueRef cmp_fn = LLVMGetNamedFunction(codegen->module, "goo_string_cmp");
                    if (!cmp_fn) {
                        codegen_error(codegen, expr->pos, "%s: goo_string_cmp unavailable", func_name->name);
                        return NULL;
                    }
                    LLVMValueRef cmp_args[2] = { cur, acc };
                    LLVMValueRef cmp = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(cmp_fn),
                                                      cmp_fn, cmp_args, 2, "minmax_strcmp");
                    LLVMValueRef zero32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
                    take_cur = LLVMBuildICmp(codegen->builder, is_min ? LLVMIntSLT : LLVMIntSGT,
                                             cmp, zero32, "minmax_take");
                } else if (type_is_float(result_t)) {
                    // Go: "if any argument is NaN, min/max returns NaN"
                    // (pkg.go.dev/builtin#min) — propagated across the
                    // WHOLE fold, not just the current pair: take_cur is
                    // true when cur is NaN (adopt it, propagating), OR the
                    // ordered comparison favors cur AND acc is NOT already
                    // a propagated NaN (once acc is NaN it must stay NaN,
                    // never overwritten by a later non-NaN cur — a plain
                    // "ordered OR either-is-NaN" formula would wrongly let
                    // a later finite cur clear an already-NaN acc).
                    // Ordered fcmp (olt/ogt) is false for either operand
                    // NaN, which is exactly the "not naturally comparable"
                    // half this needs.
                    //
                    // Documented deviation (not exercised by the golden
                    // probes): Go additionally treats negative zero as
                    // smaller than positive zero for min (and the mirror
                    // for max); IEEE ordered comparison treats -0.0 == 0.0,
                    // so `min(-0.0, 0.0)` here may return either zero
                    // rather than Go's guaranteed -0.0. A signbit-aware
                    // tie-break would close this; out of scope alongside
                    // the float/string constant-folding gap (see the task
                    // report).
                    LLVMRealPredicate pred = is_min ? LLVMRealOLT : LLVMRealOGT;
                    LLVMValueRef ordered_take = LLVMBuildFCmp(codegen->builder, pred, cur, acc, "minmax_flt_cmp");
                    LLVMValueRef cur_nan = LLVMBuildFCmp(codegen->builder, LLVMRealUNO, cur, cur, "minmax_cur_nan");
                    LLVMValueRef acc_nan = LLVMBuildFCmp(codegen->builder, LLVMRealUNO, acc, acc, "minmax_acc_nan");
                    LLVMValueRef acc_ok = LLVMBuildNot(codegen->builder, acc_nan, "minmax_acc_ok");
                    LLVMValueRef ordered_and_acc_ok = LLVMBuildAnd(codegen->builder, ordered_take, acc_ok,
                                                                   "minmax_ord_ok");
                    take_cur = LLVMBuildOr(codegen->builder, cur_nan, ordered_and_acc_ok, "minmax_take");
                } else {
                    // Integer — signed vs. unsigned changes which icmp
                    // predicate is correct (e.g. uint64 0xFFFF...FFFF is the
                    // MAXIMUM, not -1).
                    int is_signed = type_is_signed(result_t);
                    LLVMIntPredicate pred = is_min
                        ? (is_signed ? LLVMIntSLT : LLVMIntULT)
                        : (is_signed ? LLVMIntSGT : LLVMIntUGT);
                    take_cur = LLVMBuildICmp(codegen->builder, pred, cur, acc, "minmax_cmp");
                }
                acc = LLVMBuildSelect(codegen->builder, take_cur, cur, acc, "minmax_sel");
            }
            return value_info_new(NULL, acc, result_t);
        }
        if (strcmp(func_name->name, "print") == 0) {
            return codegen_generate_print_call(codegen, checker, expr);
        }
        // error("msg") -> !T error union (error case).
        // The resolved !T is in expr->node_type (set by the type checker).
        // Fall back to the current function's return type if needed.
        if (strcmp(func_name->name, "error") == 0 && call->args && !call->args->next) {
            Type* result_type = expr->node_type;
            if (!result_type || !type_is_error_union(result_type)) {
                result_type = codegen->current_function_info
                              ? codegen->current_function_info->goo_type : NULL;
            }
            if (!result_type || !type_is_error_union(result_type)) {
                codegen_error(codegen, expr->pos,
                              "error(): no !T context available (not inside !T function)");
                return NULL;
            }
            LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
            if (!union_llvm) return NULL;

            // Evaluate the message argument — produces a goo_string_t {i8*, i64}.
            ValueInfo* msg_vi = codegen_generate_expression(codegen, checker, call->args);
            if (!msg_vi) return NULL;
            LLVMValueRef msg_val = msg_vi->llvm_value;
            if (msg_vi->is_lvalue && msg_vi->goo_type) {
                LLVMTypeRef mt = codegen_type_to_llvm(codegen, msg_vi->goo_type);
                if (mt) msg_val = LLVMBuildLoad2(codegen->builder, mt, msg_val, "err_msg_load");
            }
            value_info_free(msg_vi);

            // Build the error case. codegen_create_error_union_error inserts
            // msg_val into field 1 of the data union, which is goo_string_t
            // (the default error type after the type_mapping.c change).
            LLVMValueRef error_val = codegen_create_error_union_error(codegen, union_llvm, msg_val);
            if (!error_val) return NULL;
            return value_info_new(NULL, error_val, result_type);
        }
    }

    // Stdlib package calls. The type checker resolves these against a
    // hardcoded symbol table (see stdlib_package_lookup); codegen routes
    // each known call to its runtime backing. This is the deliberate
    // shortcut for M7-stdlib-expansion: no multi-file compilation yet,
    // so package method calls become direct runtime intrinsic emits.
    if (call->function->type == AST_SELECTOR_EXPR) {
        SelectorExprNode* sel = (SelectorExprNode*)call->function;
        if (sel->expr && sel->expr->type == AST_IDENTIFIER) {
            IdentifierNode* pkg = (IdentifierNode*)sel->expr;
            // Task B (alias imports): every shim-dispatch strcmp below keys
            // off the package's canonical import_path (resolved once here
            // via type_checker_pkg_dispatch_name), not the use-site
            // identifier text — so `import f "fmt"; f.Println(...)` matches
            // the same "fmt" arms as an unaliased `fmt.Println(...)`.
            // codegen_generate_pkg_selector_call just below is deliberately
            // NOT switched to this: it looks up a SOURCE package's mangled
            // `goo_pkg__<name>__<sel>` symbol, keyed by the package's own
            // declared name (not its import path — those differ for a
            // nested import like "unicode/utf8" -> "utf8"), a distinct
            // identity from the shim table's canonical-import-path key.
            const char* dispatch_pkg = type_checker_pkg_dispatch_name(checker, pkg->name);
            // stdlib Phase 0 (Task 5): a call into a source-compiled package
            // (exports emitted as goo_pkg__<pkg>__<name>) routes here FIRST. If
            // no such symbol exists we fall through to the hardcoded stdlib shim
            // arms below (the per-symbol FALLBACK, left untouched).
            {
                int handled = 0;
                ValueInfo* pv = codegen_generate_pkg_selector_call(
                    codegen, checker, expr, pkg->name, sel->selector, &handled);
                if (handled) return pv;
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Println") == 0) {
                // fmt.Println(arg) ≡ println(arg) for now (single-arg subset).
                return codegen_generate_println_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Print") == 0) {
                return codegen_generate_fmt_print_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Printf") == 0) {
                return codegen_generate_printf_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprintf") == 0) {
                return codegen_generate_sprintf_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprint") == 0) {
                return codegen_generate_fmt_sprint_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Sprintln") == 0) {
                return codegen_generate_fmt_sprintln_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "fmt") == 0 && strcmp(sel->selector, "Errorf") == 0) {
                return codegen_generate_errorf_call(codegen, checker, expr);
            }
            // The Fprint family. Each one is its unprefixed sibling plus a
            // destination, so the formatting is REUSED rather than reimplemented
            // — the same move t.Errorf makes with Sprintf's lowering.
            if (strcmp(dispatch_pkg, "fmt") == 0 &&
                (strcmp(sel->selector, "Fprint") == 0 ||
                 strcmp(sel->selector, "Fprintln") == 0 ||
                 strcmp(sel->selector, "Fprintf") == 0)) {
                CallExprNode* fcall = (CallExprNode*)expr;
                ASTNode* writer = fcall->args;
                if (!writer) {
                    codegen_error(codegen, expr->pos,
                                  "fmt.%s: missing writer argument", sel->selector);
                    return NULL;
                }

                // A shallow copy whose arg list SKIPS the writer, handed to the
                // existing lowering. Those functions read call->args and
                // expr->pos and never inspect call->function, which is the same
                // property that lets t.Errorf reuse Sprintf. Fprintf's format
                // is args[1] here, so it becomes args[0] of the copy — exactly
                // what Sprintf's literal-format check expects.
                CallExprNode tail = *fcall;
                tail.args = writer->next;
                ASTNode* tail_expr = (ASTNode*)&tail;

                ValueInfo* msg =
                    (strcmp(sel->selector, "Fprintf") == 0)
                        ? codegen_generate_sprintf_call(codegen, checker, tail_expr)
                    : (strcmp(sel->selector, "Fprintln") == 0)
                        ? codegen_generate_fmt_sprintln_call(codegen, checker, tail_expr)
                        : codegen_generate_fmt_sprint_call(codegen, checker, tail_expr);
                if (!msg) return NULL;

                // Lower to `w.Write([]byte(<formatted>))`.
                //
                // This is the whole reason the C shim never learns to dispatch
                // a Goo method: the formatting stays in the existing Sprint
                // lowering above, and the WRITE becomes an ordinary interface
                // dispatch on the Goo side, where codegen_interface_dispatch
                // already works. The writer used to be a compile-time constant
                // file descriptor, so this arm emitted a direct call to
                // goo_fwrite_string; now any io.Writer is accepted and the
                // implementation is whatever the value holds.
                ValueInfo* wv = codegen_generate_expression(codegen, checker, writer);
                if (!wv) { value_info_free(msg); return NULL; }
                LLVMValueRef wval = wv->llvm_value;
                Type* wtype = wv->goo_type;
                if (wv->is_lvalue && wtype) {
                    LLVMTypeRef wl = codegen_type_to_llvm(codegen, wtype);
                    if (wl) wval = LLVMBuildLoad2(codegen->builder, wl, wval, "fp.w");
                }

                // The formatted message is a Goo string {ptr, len}; Write wants
                // a []byte {ptr, len, cap}. Same bytes, one field wider — build
                // the slice header directly instead of routing through a
                // string-to-[]byte conversion that would copy.
                LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
                LLVMValueRef sptr = LLVMBuildExtractValue(codegen->builder, msg->llvm_value, 0, "fp.ptr");
                LLVMValueRef slen = LLVMBuildExtractValue(codegen->builder, msg->llvm_value, 1, "fp.len");
                Type* byte_t = type_checker_get_builtin(checker, TYPE_UINT8);
                Type* bytes_t = type_slice(byte_t);
                LLVMTypeRef bytes_llvm = codegen_type_to_llvm(codegen, bytes_t);
                LLVMValueRef buf = LLVMGetUndef(bytes_llvm);
                buf = LLVMBuildInsertValue(codegen->builder, buf, sptr, 0, "fp.b.ptr");
                buf = LLVMBuildInsertValue(codegen->builder, buf,
                                           LLVMBuildZExtOrBitCast(codegen->builder, slen, i64t, "fp.b.len"),
                                           1, "fp.b.len2");
                buf = LLVMBuildInsertValue(codegen->builder, buf,
                                           LLVMBuildZExtOrBitCast(codegen->builder, slen, i64t, "fp.b.cap"),
                                           2, "fp.b.cap2");

                ValueInfo* wres = NULL;
                if (wtype && wtype->kind == TYPE_INTERFACE) {
                    LLVMValueRef dargs[] = { buf };
                    wres = codegen_interface_dispatch(codegen, checker, wval, wtype,
                                                      "Write", dargs, 1, expr);
                } else {
                    // A CONCRETE writer — os.Stdout is *os.File, and a program
                    // may pass its own type directly. Call its Write, resolved
                    // exactly like any other method symbol.
                    //
                    // Boxing into io.Writer first would be tidier in principle,
                    // but it would make `fmt.Fprintln(os.Stdout, ...)` require
                    // an `import "io"` to have happened somewhere — Go asks for
                    // no such thing, and the checker's writer test is
                    // structural for the same reason.
                    const Type* wbase = (wtype && wtype->kind == TYPE_POINTER)
                                      ? wtype->data.pointer.pointee_type : wtype;
                    const char* wtn = wbase ? type_receiver_name(wbase) : NULL;
                    char* wmangled = wtn ? type_method_mangled_name(wtn, "Write") : NULL;
                    LLVMValueRef wfn = NULL;
                    Variable* wmv = NULL;
                    if (wmangled) {
                        Package* wowner = type_receiver_owner_package(wbase);
                        if (wowner) {
                            char* wsym = codegen_pkg_mangled_symbol(wowner->name, wmangled);
                            if (wsym) { wfn = LLVMGetNamedFunction(codegen->module, wsym); free(wsym); }
                        } else {
                            wfn = LLVMGetNamedFunction(codegen->module, wmangled);
                        }
                        wmv = type_checker_lookup_method(checker, wbase, "Write", wmangled);
                        // Seeded shim method (os.File.Write): no compiled
                        // function exists, so emit its adapter — the same
                        // helper the interface thunk builder uses.
                        if (!wfn && wmv && wmv->type) {
                            Package* wowner2 = type_receiver_owner_package(wbase);
                            if (wowner2 && wowner2->import_path)
                                wfn = codegen_get_or_emit_shim_method_adapter(
                                    codegen, wowner2->import_path, wtn, "Write", wmv->type);
                        }
                        free(wmangled);
                    }
                    if (!wfn) {
                        codegen_error(codegen, expr->pos,
                                      "fmt.%s: cannot resolve the writer's Write method",
                                      sel->selector);
                        value_info_free(wv); value_info_free(msg); return NULL;
                    }
                    // Value receiver declared but a pointer in hand (or the
                    // reverse) is already settled by the checker; pass what we
                    // have, which for *os.File is the runtime global's address.
                    LLVMValueRef cargs[] = { wval, buf };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(wfn), wfn,
                                   cargs, 2, "");
                    wres = value_info_new(NULL, NULL,
                                          type_checker_get_builtin(checker, TYPE_VOID));
                }
                value_info_free(wv);
                value_info_free(msg);
                if (!wres) return NULL;
                value_info_free(wres);   // Go's Fprint* result is discarded here
                return value_info_new(NULL, NULL,
                                      type_checker_get_builtin(checker, TYPE_VOID));
            }
            if (strcmp(dispatch_pkg, "testing") == 0 && strcmp(sel->selector, "Summary") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_testing_summary", TYPE_VOID, 0);
            }
            if (strcmp(dispatch_pkg, "testing") == 0 && strcmp(sel->selector, "Run") == 0) {
                // testing.Run(name string, fn func(*T)). `fn` is a Goo function
                // VALUE — the universal fat pointer {fn_ptr, env_ptr}, called as
                // fn_ptr(env, args...). Both halves are extracted and passed
                // separately, because the runtime is what performs the call:
                // handing it only fn_ptr would put the test pointer in the
                // thunk's env parameter instead of its argument.
                if (!call->args || !call->args->next) {
                    codegen_error(codegen, expr->pos, "internal: testing.Run needs (name, func)");
                    return NULL;
                }
                ValueInfo* nv = codegen_generate_expression(codegen, checker, call->args);
                if (!nv) return NULL;
                LLVMValueRef name_val = nv->llvm_value;
                if (nv->is_lvalue && nv->goo_type) {
                    LLVMTypeRef nt = codegen_type_to_llvm(codegen, nv->goo_type);
                    if (nt) name_val = LLVMBuildLoad2(codegen->builder, nt, name_val, "trun.name");
                }
                value_info_free(nv);

                ValueInfo* fv = codegen_generate_expression(codegen, checker, call->args->next);
                if (!fv) return NULL;
                LLVMValueRef fnval = fv->llvm_value;
                if (fv->is_lvalue && fv->goo_type) {
                    LLVMTypeRef ft = codegen_type_to_llvm(codegen, fv->goo_type);
                    if (ft) fnval = LLVMBuildLoad2(codegen->builder, ft, fnval, "trun.fnv");
                }
                value_info_free(fv);
                LLVMValueRef fn_ptr  = LLVMBuildExtractValue(codegen->builder, fnval, 0, "trun.fn");
                LLVMValueRef env_ptr = LLVMBuildExtractValue(codegen->builder, fnval, 1, "trun.env");

                LLVMContextRef tctx = codegen->context;
                LLVMTypeRef tvoid = LLVMVoidTypeInContext(tctx);
                LLVMTypeRef tptr  = LLVMPointerType(LLVMInt8TypeInContext(tctx), 0);
                LLVMTypeRef tstr  = codegen_get_basic_type(codegen, TYPE_STRING);
                LLVMTypeRef rparams[] = { tstr, tptr, tptr };
                LLVMTypeRef rty = LLVMFunctionType(tvoid, rparams, 3, 0);
                LLVMValueRef rfn = LLVMGetNamedFunction(codegen->module, "goo_testing_run");
                if (!rfn) rfn = LLVMAddFunction(codegen->module, "goo_testing_run", rty);
                LLVMValueRef rargs[] = { name_val, fn_ptr, env_ptr };
                LLVMBuildCall2(codegen->builder, rty, rfn, rargs, 3, "");
                return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "Exit") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_exit", TYPE_VOID, 0);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "Getenv") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_os_getenv", TYPE_STRING, 0);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "WriteFile") == 0) {
                return codegen_generate_os_write_file(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadByte") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_sys_read_byte", TYPE_INT32, 0);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "FileSize") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_sys_file_size", TYPE_INT32, 0);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadFile") == 0) {
                if (!call->args) {
                    codegen_error(codegen, expr->pos, "os.ReadFile: expected one string argument");
                    return NULL;
                }
                return codegen_generate_string_result_call(codegen, checker, expr,
                                                            "goo_os_read_file", call->args);
            }
            if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadLine") == 0) {
                return codegen_generate_string_result_call(codegen, checker, expr,
                                                            "goo_os_read_line", NULL);
            }
            // M2-B1: far transport shims. Listen/Dial/RecvF64 are !T results
            // (codegen_generate_far_result_call, ReadFile-arm style single-
            // arg check); SendF64 and the two closes are plain void calls, so they reuse
            // codegen_generate_stdlib_call exactly like os.Exit above.
            if (strcmp(dispatch_pkg, "far") == 0) {
                if (strcmp(sel->selector, "Listen") == 0 || strcmp(sel->selector, "Dial") == 0) {
                    if (!call->args) {
                        codegen_error(codegen, expr->pos, "far.%s: expected one string argument", sel->selector);
                        return NULL;
                    }
                    const char* sym = (strcmp(sel->selector, "Listen") == 0) ? "goo_far_listen" : "goo_far_dial";
                    return codegen_generate_far_result_call(codegen, checker, expr, sym,
                                                            FAR_RESULT_I64, call->args, 1);
                }
                if (strcmp(sel->selector, "RecvF64") == 0) {
                    if (!call->args) {
                        codegen_error(codegen, expr->pos, "far.RecvF64: expected one int argument");
                        return NULL;
                    }
                    return codegen_generate_far_result_call(codegen, checker, expr, "goo_far_recv_f64",
                                                            FAR_RESULT_F64, call->args, 0);
                }
                if (strcmp(sel->selector, "SendF64") == 0) {
                    return codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_send_f64", TYPE_VOID, 0);
                }
                if (strcmp(sel->selector, "Close") == 0) {
                    return codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_close", TYPE_VOID, 0);
                }
                if (strcmp(sel->selector, "CloseAfterPeer") == 0) {
                    return codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_close_after_peer", TYPE_VOID, 0);
                }
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Sqrt") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_sqrt", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Sin") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_sin", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Cos") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_cos", TYPE_FLOAT64, 0);
            }
            // qsim: the state-vector simulator (include/qsim.h). Scalars only.
            if (strcmp(dispatch_pkg, "qsim") == 0) {
                static const struct { const char* sel; const char* sym; TypeKind ret; } qsim_arms[] = {
                    { "New",     "goo_qsim_new",     TYPE_INT64 },
                    { "Free",    "goo_qsim_free",    TYPE_VOID },
                    { "Gate",    "goo_qsim_gate",    TYPE_VOID },
                    { "Sample",  "goo_qsim_sample",  TYPE_INT64 },
                    { "Outcome", "goo_qsim_outcome", TYPE_INT64 },
                    { "Count",   "goo_qsim_count",   TYPE_INT64 },
                    { "Prob",    "goo_qsim_prob",    TYPE_FLOAT64 },
                };
                for (size_t qi = 0; qi < sizeof(qsim_arms) / sizeof(qsim_arms[0]); qi++) {
                    if (strcmp(sel->selector, qsim_arms[qi].sel) == 0) {
                        return codegen_generate_stdlib_call(codegen, checker, expr,
                                                            qsim_arms[qi].sym, qsim_arms[qi].ret, 0);
                    }
                }
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Pow") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_pow", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Abs") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_abs", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Min") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_min", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Max") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_max", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Exp") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_exp", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Log") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_math_log", TYPE_FLOAT64, 0);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Contains") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_strings_contains", TYPE_BOOL, 1);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "ToUpper") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_strings_to_upper", TYPE_STRING, 0);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "ToLower") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_strings_to_lower", TYPE_STRING, 0);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "TrimSpace") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_strings_trim_space", TYPE_STRING, 0);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Split") == 0) {
                // void goo_strings_split(goo_slice_t* out, s, s_len, sep, sep_len)
                // The []string result returns through an out-pointer: a 3-field
                // slice can't cross the C ABI by value from hand-emitted IR.
                // Spill a result slot, call, then load the populated slice.
                Type* ret_type = expr->node_type;
                if (!ret_type || ret_type->kind != TYPE_SLICE || !call->args || !call->args->next) {
                    codegen_error(codegen, expr->pos, "strings.Split: expected (string, string) -> []string");
                    return NULL;
                }
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_strings_split");
                if (!fn) { codegen_error(codegen, expr->pos, "goo_strings_split not found in module"); return NULL; }
                LLVMValueRef s_ptr = NULL;
                LLVMValueRef s_len = NULL;
                LLVMValueRef sep_ptr = NULL;
                LLVMValueRef sep_len = NULL;
                if (!codegen_arg_as_ptr_len(codegen, checker, call->args, &s_ptr, &s_len)) {
                    return NULL;
                }
                if (!codegen_arg_as_ptr_len(codegen, checker, call->args->next, &sep_ptr, &sep_len)) {
                    return NULL;
                }
                LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, ret_type);
                LLVMValueRef out = codegen_create_entry_alloca(codegen, slice_llvm, "split_out");
                LLVMValueRef args[] = { out, s_ptr, s_len, sep_ptr, sep_len };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 5, "");
                LLVMValueRef slice_val = LLVMBuildLoad2(codegen->builder, slice_llvm, out, "split_slice");
                return value_info_new(NULL, slice_val, ret_type);
            }
            if (strcmp(dispatch_pkg, "strconv") == 0 && strcmp(sel->selector, "Itoa") == 0) {
                return codegen_generate_stdlib_call(codegen, checker, expr,
                                                    "goo_int_to_string", TYPE_STRING, 0);
            }
            if (strcmp(dispatch_pkg, "strconv") == 0 && strcmp(sel->selector, "Atoi") == 0) {
                return codegen_generate_atoi_call(codegen, checker, expr);
            }
            if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "New") == 0) {
                // errors.New(string) -> error. Box the message into a heap goo_error and
                // store its pointer (as i8*) in the nullable error handle.
                if (!call->args) {
                    codegen_error(codegen, expr->pos, "errors.New: expected a string argument");
                    return NULL;
                }
                ValueInfo* msg = codegen_generate_expression(codegen, checker, call->args);
                if (!msg) return NULL;
                LLVMValueRef msg_val = msg->llvm_value;
                if (msg->is_lvalue && msg->goo_type) {
                    LLVMTypeRef mt = codegen_type_to_llvm(codegen, msg->goo_type);
                    if (mt) msg_val = LLVMBuildLoad2(codegen->builder, mt, msg_val, "errnew_msg");
                }
                value_info_free(msg);

                LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
                if (!from_str) { codegen_error(codegen, expr->pos, "goo_error_from_string not found in module"); return NULL; }
                LLVMTypeRef from_str_ty = LLVMGlobalGetValueType(from_str);
                LLVMValueRef args1[] = { msg_val };
                LLVMValueRef handle = LLVMBuildCall2(codegen->builder, from_str_ty, from_str, args1, 1, "errnew_box");

                Type* err_type = type_checker_error_type(checker);
                LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
                LLVMValueRef err_val = LLVMGetUndef(err_llvm);
                err_val = LLVMBuildInsertValue(codegen->builder, err_val,
                                               codegen_nullable_flag_const(codegen, 0), 0, "en.has_value");
                err_val = LLVMBuildInsertValue(codegen->builder, err_val, handle, 1, "en.ptr");
                return value_info_new(NULL, err_val, err_type);
            }
            if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "Is") == 0) {
                // errors.Is(err, target) -> bool. An error value is
                // {i1 has_value, i8* handle}; the handle IS the identity, and a
                // nil error carries a null handle, so passing the two handles
                // to the runtime covers the nil cases without a separate test
                // here. Mirrors the Unwrap arm below.
                if (!call->args || !call->args->next) {
                    codegen_error(codegen, expr->pos,
                                  "errors.Is: expected (error, error) -> bool");
                    return NULL;
                }
                LLVMTypeRef is_i8p = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
                LLVMValueRef handles[2];
                ASTNode* ia = call->args;
                for (int k = 0; k < 2; k++, ia = ia->next) {
                    // A bare `nil` argument is NOT an error-shaped value —
                    // evaluating it yields nothing to extract a field from, so
                    // the extract below would fault on it. Its handle is simply
                    // null, which is exactly what the runtime's nil cases read.
                    // The shared codegen_emit_fixed_call_arg carries the same
                    // nil-literal pre-arm for the same reason.
                    if (ia->type == AST_LITERAL &&
                        ((LiteralNode*)ia)->literal_type == TOKEN_NIL) {
                        handles[k] = LLVMConstNull(is_i8p);
                        continue;
                    }
                    ValueInfo* iv = codegen_generate_expression(codegen, checker, ia);
                    if (!iv) return NULL;
                    LLVMValueRef loaded = iv->llvm_value;
                    if (iv->is_lvalue && iv->goo_type) {
                        LLVMTypeRef it = codegen_type_to_llvm(codegen, iv->goo_type);
                        if (it) loaded = LLVMBuildLoad2(codegen->builder, it, loaded, "is_load");
                    }
                    value_info_free(iv);
                    handles[k] = LLVMBuildExtractValue(codegen->builder, loaded, 1, "is.handle");
                }
                LLVMValueRef is_fn = LLVMGetNamedFunction(codegen->module, "goo_error_is");
                if (!is_fn) {
                    codegen_error(codegen, expr->pos, "goo_error_is not found in module");
                    return NULL;
                }
                LLVMValueRef raw = LLVMBuildCall2(codegen->builder,
                    LLVMGlobalGetValueType(is_fn), is_fn, handles, 2, "errors.is");
                // The runtime returns int (0/1) to match the other
                // SHIM_RET_BOOL entries; Goo's bool is narrower, so truncate.
                Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
                LLVMTypeRef bool_llvm = codegen_type_to_llvm(codegen, bool_type);
                LLVMValueRef res = LLVMBuildTrunc(codegen->builder, raw, bool_llvm, "errors.is.b");
                return value_info_new(NULL, res, bool_type);
            }
            if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "Unwrap") == 0) {
                // errors.Unwrap(error) -> error: read goo_error.cause via the runtime
                // helper, rebuild the nullable {has_value = cause!=null, ptr = cause}.
                if (!call->args) {
                    codegen_error(codegen, expr->pos, "errors.Unwrap: expected an error argument");
                    return NULL;
                }
                ValueInfo* ev = codegen_generate_expression(codegen, checker, call->args);
                if (!ev) return NULL;
                LLVMValueRef err_loaded = ev->llvm_value;
                if (ev->is_lvalue && ev->goo_type) {
                    LLVMTypeRef et = codegen_type_to_llvm(codegen, ev->goo_type);
                    if (et) err_loaded = LLVMBuildLoad2(codegen->builder, et, err_loaded, "unwrap_load");
                }
                value_info_free(ev);

                LLVMValueRef handle2 = LLVMBuildExtractValue(codegen->builder, err_loaded, 1, "unwrap.handle");
                LLVMValueRef unwrap_fn = LLVMGetNamedFunction(codegen->module, "goo_error_unwrap");
                if (!unwrap_fn) { codegen_error(codegen, expr->pos, "goo_error_unwrap not found in module"); return NULL; }
                LLVMValueRef uargs[] = { handle2 };
                LLVMValueRef cause = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(unwrap_fn), unwrap_fn, uargs, 1, "unwrap.cause");

                LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
                LLVMValueRef uw_has_value = LLVMBuildICmp(codegen->builder, LLVMIntNE, cause, LLVMConstNull(i8pt), "unwrap.hasvalue");
                Type* uw_err_type = type_checker_error_type(checker);
                LLVMTypeRef uw_err_llvm = codegen_type_to_llvm(codegen, uw_err_type);
                LLVMValueRef uw_err_val = LLVMGetUndef(uw_err_llvm);
                uw_err_val = LLVMBuildInsertValue(codegen->builder, uw_err_val, uw_has_value, 0, "uw.has_value");
                uw_err_val = LLVMBuildInsertValue(codegen->builder, uw_err_val, cause, 1, "uw.ptr");
                return value_info_new(NULL, uw_err_val, uw_err_type);
            }
            if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Join") == 0) {
                // goo_string_t goo_strings_join(const goo_slice_t* parts, sep, sep_len)
                // Spill the []string value to a slot and pass its address — a
                // 3-field slice can't cross the C ABI by value from hand-emitted IR.
                if (!call->args || !call->args->next) {
                    codegen_error(codegen, expr->pos, "strings.Join: expected ([]string, string) -> string");
                    return NULL;
                }
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_strings_join");
                if (!fn) { codegen_error(codegen, expr->pos, "goo_strings_join not found in module"); return NULL; }
                ValueInfo* parts = codegen_generate_expression(codegen, checker, call->args);
                if (!parts) return NULL;
                LLVMValueRef parts_val = parts->llvm_value;
                LLVMTypeRef slice_llvm = parts->goo_type ? codegen_type_to_llvm(codegen, parts->goo_type) : NULL;
                if (!slice_llvm) { value_info_free(parts); codegen_error(codegen, expr->pos, "strings.Join: bad []string arg"); return NULL; }
                if (parts->is_lvalue) parts_val = LLVMBuildLoad2(codegen->builder, slice_llvm, parts_val, "parts_val");
                LLVMValueRef slot = codegen_create_entry_alloca(codegen, slice_llvm, "join_parts");
                LLVMBuildStore(codegen->builder, parts_val, slot);
                value_info_free(parts);
                LLVMValueRef sep_ptr = NULL;
                LLVMValueRef sep_len = NULL;
                if (!codegen_arg_as_ptr_len(codegen, checker, call->args->next, &sep_ptr, &sep_len)) {
                    return NULL;
                }
                LLVMValueRef args[] = { slot, sep_ptr, sep_len };
                LLVMValueRef result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 3, "join");
                return value_info_new(NULL, result, type_checker_get_builtin(checker, TYPE_STRING));
            }
            // P4.6 (packages-C, C1): time.Sleep(Duration) / time.Now() Time —
            // plain package-level function calls (no receiver), so they
            // belong in this if-chain alongside fmt/os/math/strings, NOT the
            // method-call intercept further below (that's for t.UnixNano()
            // only). Declare-on-first-use, same lazy pattern as every other
            // runtime call this function emits.
            if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "Sleep") == 0) {
                // Duration IS int64 nanoseconds (Go parity), so the argument
                // needs only the usual lvalue-load, no conversion.
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_sleep_ns");
                if (!fn) {
                    LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
                    LLVMTypeRef fn_type = LLVMFunctionType(
                        LLVMVoidTypeInContext(codegen->context), params, 1, 0);
                    fn = LLVMAddFunction(codegen->module, "goo_time_sleep_ns", fn_type);
                }
                if (!call->args) {
                    codegen_error(codegen, expr->pos, "time.Sleep: expected a Duration argument");
                    return NULL;
                }
                ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
                if (!dv) return NULL;
                LLVMValueRef d = dv->llvm_value;
                if (dv->is_lvalue && dv->goo_type) {
                    LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
                    if (dt) d = LLVMBuildLoad2(codegen->builder, dt, d, "sleep.d_load");
                }
                value_info_free(dv);
                LLVMValueRef sleep_args[] = { d };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, sleep_args, 1, "");
                return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
            }
            if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "After") == 0) {
                // goo_time_after(i64 ns) -> goo_channel_t*. The runtime makes a
                // capacity-1 channel and spawns the timer goroutine; nothing
                // about select changes, because the result IS an ordinary
                // channel and `case <-time.After(d)` takes the ordinary receive
                // path. See goo_time_after's comment (src/runtime/time_shim.c)
                // for why this is a real channel rather than goo_select's
                // timeout_ns.
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_after");
                if (!fn) {
                    LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
                    LLVMTypeRef fn_type = LLVMFunctionType(
                        LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                        params, 1, 0);
                    fn = LLVMAddFunction(codegen->module, "goo_time_after", fn_type);
                }
                if (!call->args) {
                    codegen_error(codegen, expr->pos, "time.After: expected a Duration argument");
                    return NULL;
                }
                ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
                if (!dv) return NULL;
                LLVMValueRef d = dv->llvm_value;
                if (dv->is_lvalue && dv->goo_type) {
                    LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
                    if (dt) d = LLVMBuildLoad2(codegen->builder, dt, d, "after.d_load");
                }
                value_info_free(dv);
                Type* chan_type = expr->node_type;
                if (!chan_type) {
                    codegen_error(codegen, expr->pos,
                                  "internal: time.After missing resolved channel type");
                    return NULL;
                }
                LLVMValueRef after_args[] = { d };
                LLVMValueRef ch = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                                 fn, after_args, 1, "time.after_ch");
                return value_info_new(NULL, ch, chan_type);
            }
            if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "Now") == 0) {
                // goo_time_unix_ns() int64 -> wrap into the single-field
                // Time struct {i64 _nanos}. expr->node_type is already the
                // checker-resolved Time struct type (the package-export
                // lookup stamped it) — reuse it rather than re-deriving,
                // mirroring os.Args's use of expr->node_type above.
                LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_unix_ns");
                if (!fn) {
                    LLVMTypeRef fn_type = LLVMFunctionType(
                        LLVMInt64TypeInContext(codegen->context), NULL, 0, 0);
                    fn = LLVMAddFunction(codegen->module, "goo_time_unix_ns", fn_type);
                }
                LLVMValueRef nanos = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                                    fn, NULL, 0, "time.now_ns");
                Type* time_type = expr->node_type;
                if (!time_type) {
                    codegen_error(codegen, expr->pos, "internal: time.Now missing resolved Time type");
                    return NULL;
                }
                LLVMTypeRef time_llvm = codegen_type_to_llvm(codegen, time_type);
                if (!time_llvm) return NULL;
                LLVMValueRef time_val = LLVMGetUndef(time_llvm);
                time_val = LLVMBuildInsertValue(codegen->builder, time_val, nanos, 0, "time.now_val");
                return value_info_new(NULL, time_val, time_type);
            }
            // Phase 7 M1: Quantum Intermediate Representation (QIR 1.0 Adaptive Profile)
            // package calls (`import "qir"`). `qir.Qubit` and `qir.Result` are
            // 1-field structs `{ ptr _state }`, so extracting field 0 yields
            // the LLVM 22 `ptr` (%Qubit* / %Result* in QIR 1.0) and wrapping a
            // `ptr` inserts it into field 0, identical to `time.Now()` above.
            if (strcmp(dispatch_pkg, "qir") == 0) {
                LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
                LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
                LLVMTypeRef i64_ty = LLVMInt64TypeInContext(codegen->context);
                LLVMTypeRef i1_ty = LLVMInt1TypeInContext(codegen->context);
                LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(codegen->context);

                if (strcmp(sel->selector, "Alloc") == 0) {
                    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_allocate");
                    if (!fn) {
                        LLVMTypeRef fn_ty = LLVMFunctionType(ptr_ty, NULL, 0, 0);
                        fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_allocate", fn_ty);
                    }
                    LLVMValueRef raw_q = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                                        fn, NULL, 0, "qir.alloc");
                    codegen->qir_num_qubits++;
                    Type* q_type = expr->node_type;
                    LLVMTypeRef q_llvm = q_type ? codegen_type_to_llvm(codegen, q_type) : NULL;
                    if (!q_llvm) {
                        return NULL;
                    }
                    LLVMValueRef wrapped = LLVMGetUndef(q_llvm);
                    wrapped = LLVMBuildInsertValue(codegen->builder, wrapped, raw_q, 0, "qir.qubit");
                    return value_info_new(NULL, wrapped, q_type);
                }
                if (strcmp(sel->selector, "QubitAt") == 0 || strcmp(sel->selector, "ResultAt") == 0) {
                    bool is_qubit = (strcmp(sel->selector, "QubitAt") == 0);
                    if (!call->args) {
                        return NULL;
                    }
                    uint64_t const_id = 0;
                    if (goo_fold_const_int_ctx(checker, call->args, &const_id)) {
                        uint64_t sim_limit = is_qubit ? GOO_QIR_SIM_MAX_QUBITS
                                                      : GOO_QIR_SIM_MAX_RESULTS;
                        if (codegen->qir_sim_linked && const_id >= sim_limit) {
                            codegen_error(codegen, call->args->pos,
                                          "qir.%s(%llu) is out of range for the embedded simulator "
                                          "(%llu %s); use --emit-qasm3 or --emit-qir for a larger device",
                                          sel->selector, (unsigned long long)const_id,
                                          (unsigned long long)sim_limit,
                                          is_qubit ? "qubits" : "results");
                            return NULL;
                        }
                        if (is_qubit) {
                            if (const_id + 1U > codegen->qir_num_qubits) {
                                codegen->qir_num_qubits = const_id + 1U;
                            }
                        } else {
                            if (const_id + 1U > codegen->qir_num_results) {
                                codegen->qir_num_results = const_id + 1U;
                            }
                        }
                    }
                    ValueInfo* id_vi = codegen_generate_expression(codegen, checker, call->args);
                    if (!id_vi) {
                        return NULL;
                    }
                    LLVMValueRef id_val = id_vi->llvm_value;
                    if (id_vi->is_lvalue && id_vi->goo_type) {
                        LLVMTypeRef it = codegen_type_to_llvm(codegen, id_vi->goo_type);
                        if (it) {
                            id_val = LLVMBuildLoad2(codegen->builder, it, id_val, "qir.id_load");
                        }
                    }
                    value_info_free(id_vi);
                    LLVMValueRef raw_ptr = LLVMBuildIntToPtr(codegen->builder, id_val, ptr_ty,
                                                             is_qubit ? "qir.qubit_at" : "qir.result_at");
                    Type* h_type = expr->node_type;
                    LLVMTypeRef h_llvm = h_type ? codegen_type_to_llvm(codegen, h_type) : NULL;
                    if (!h_llvm) {
                        return NULL;
                    }
                    LLVMValueRef wrapped = LLVMGetUndef(h_llvm);
                    wrapped = LLVMBuildInsertValue(codegen->builder, wrapped, raw_ptr, 0, "qir.handle");
                    return value_info_new(NULL, wrapped, h_type);
                }
                if (strcmp(sel->selector, "FreeZero") == 0) {
                    if (!call->args) {
                        return NULL;
                    }
                    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args);
                    if (!qv) {
                        return NULL;
                    }
                    LLVMValueRef q_loaded = qv->llvm_value;
                    if (qv->is_lvalue && qv->goo_type) {
                        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
                        if (qt) {
                            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
                        }
                    }
                    value_info_free(qv);
                    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");
                    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_release");
                    if (!fn) {
                        LLVMTypeRef params[] = { ptr_ty };
                        LLVMTypeRef fn_ty = LLVMFunctionType(void_ty, params, 1, 0);
                        fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_release", fn_ty);
                    }
                    LLVMValueRef args1[] = { q_ptr };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args1, 1, "");
                    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
                }
                if (strcmp(sel->selector, "MeasureReset") == 0) {
                    if (!call->args) {
                        return NULL;
                    }
                    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args);
                    if (!qv) {
                        return NULL;
                    }
                    LLVMValueRef q_loaded = qv->llvm_value;
                    if (qv->is_lvalue && qv->goo_type) {
                        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
                        if (qt) {
                            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
                        }
                    }
                    value_info_free(qv);
                    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");
                    uint64_t r_slot = codegen->qir_num_results++;
                    LLVMValueRef r_ptr = LLVMBuildIntToPtr(
                        codegen->builder, LLVMConstInt(i64_ty, r_slot, 0), ptr_ty, "qir.mreset_r");

                    LLVMValueRef mz_fn = LLVMGetNamedFunction(codegen->module, "__quantum__qis__mz__body");
                    if (!mz_fn) {
                        LLVMTypeRef p2[] = { ptr_ty, ptr_ty };
                        mz_fn = LLVMAddFunction(codegen->module, "__quantum__qis__mz__body",
                                                LLVMFunctionType(void_ty, p2, 2, 0));
                    }
                    LLVMValueRef mz_args[] = { q_ptr, r_ptr };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(mz_fn), mz_fn, mz_args, 2, "");

                    LLVMValueRef rst_fn = LLVMGetNamedFunction(codegen->module, "__quantum__qis__reset__body");
                    if (!rst_fn) {
                        LLVMTypeRef p1[] = { ptr_ty };
                        rst_fn = LLVMAddFunction(codegen->module, "__quantum__qis__reset__body",
                                                 LLVMFunctionType(void_ty, p1, 1, 0));
                    }
                    LLVMValueRef rst_args[] = { q_ptr };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rst_fn), rst_fn, rst_args, 1, "");

                    LLVMValueRef rd_fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__read_result");
                    if (!rd_fn) {
                        LLVMTypeRef p1[] = { ptr_ty };
                        rd_fn = LLVMAddFunction(codegen->module, "__quantum__rt__read_result",
                                                LLVMFunctionType(i1_ty, p1, 1, 0));
                    }
                    LLVMValueRef rd_args[] = { r_ptr };
                    LLVMValueRef bit = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rd_fn),
                                                      rd_fn, rd_args, 1, "qir.mreset_bit");

                    LLVMValueRef rel_fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_release");
                    if (!rel_fn) {
                        LLVMTypeRef p1[] = { ptr_ty };
                        rel_fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_release",
                                                 LLVMFunctionType(void_ty, p1, 1, 0));
                    }
                    LLVMValueRef rel_args[] = { q_ptr };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rel_fn), rel_fn, rel_args, 1, "");
                    return value_info_new(NULL, bit, type_checker_get_builtin(checker, TYPE_BOOL));
                }
                if (strcmp(sel->selector, "ReadResult") == 0) {
                    if (!call->args) {
                        return NULL;
                    }
                    ValueInfo* rv = codegen_generate_expression(codegen, checker, call->args);
                    if (!rv) return NULL;
                    LLVMValueRef r_loaded = rv->llvm_value;
                    if (rv->is_lvalue && rv->goo_type) {
                        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
                        if (rt) {
                            r_loaded = LLVMBuildLoad2(codegen->builder, rt, r_loaded, "qir.r_load");
                        }
                    }
                    value_info_free(rv);
                    LLVMValueRef r_ptr = LLVMBuildExtractValue(codegen->builder, r_loaded, 0, "qir.r_ptr");
                    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__read_result");
                    if (!fn) {
                        LLVMTypeRef params[] = { ptr_ty };
                        LLVMTypeRef fn_ty = LLVMFunctionType(i1_ty, params, 1, 0);
                        fn = LLVMAddFunction(codegen->module, "__quantum__rt__read_result", fn_ty);
                    }
                    LLVMValueRef args1[] = { r_ptr };
                    LLVMValueRef bit = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                                      fn, args1, 1, "qir.read_res");
                    return value_info_new(NULL, bit, type_checker_get_builtin(checker, TYPE_BOOL));
                }
                if (strcmp(sel->selector, "Rx") == 0 ||
                    strcmp(sel->selector, "Ry") == 0 ||
                    strcmp(sel->selector, "Rz") == 0) {
                    if (!call->args || !call->args->next) {
                        return NULL;
                    }
                    const char* qis_sym = (strcmp(sel->selector, "Rx") == 0) ? "__quantum__qis__rx__body"
                                        : (strcmp(sel->selector, "Ry") == 0) ? "__quantum__qis__ry__body"
                                                                             : "__quantum__qis__rz__body";
                    ValueInfo* tv = codegen_generate_expression(codegen, checker, call->args);
                    if (!tv) {
                        return NULL;
                    }
                    LLVMValueRef theta = tv->llvm_value;
                    if (tv->is_lvalue && tv->goo_type) {
                        LLVMTypeRef tt = codegen_type_to_llvm(codegen, tv->goo_type);
                        if (tt) {
                            theta = LLVMBuildLoad2(codegen->builder, tt, theta, "qir.theta_load");
                        }
                    }
                    value_info_free(tv);

                    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args->next);
                    if (!qv) {
                        return NULL;
                    }
                    LLVMValueRef q_loaded = qv->llvm_value;
                    if (qv->is_lvalue && qv->goo_type) {
                        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
                        if (qt) {
                            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
                        }
                    }
                    value_info_free(qv);
                    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");

                    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, qis_sym);
                    if (!fn) {
                        LLVMTypeRef params[] = { f64_ty, ptr_ty };
                        fn = LLVMAddFunction(codegen->module, qis_sym, LLVMFunctionType(void_ty, params, 2, 0));
                    }
                    LLVMValueRef args2[] = { theta, q_ptr };
                    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args2, 2, "");
                    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
                }
                {
                    // Single-, two-, and three-handle QIS operations (all args are Qubit/Result structs).
                    const char* qis_sym = NULL;
                    unsigned arity = 0;
                    if      (strcmp(sel->selector, "H") == 0)     { qis_sym = "__quantum__qis__h__body";     arity = 1; }
                    else if (strcmp(sel->selector, "X") == 0)     { qis_sym = "__quantum__qis__x__body";     arity = 1; }
                    else if (strcmp(sel->selector, "Y") == 0)     { qis_sym = "__quantum__qis__y__body";     arity = 1; }
                    else if (strcmp(sel->selector, "Z") == 0)     { qis_sym = "__quantum__qis__z__body";     arity = 1; }
                    else if (strcmp(sel->selector, "S") == 0)     { qis_sym = "__quantum__qis__s__body";     arity = 1; }
                    else if (strcmp(sel->selector, "SAdj") == 0)  { qis_sym = "__quantum__qis__s__adj";      arity = 1; }
                    else if (strcmp(sel->selector, "T") == 0)     { qis_sym = "__quantum__qis__t__body";     arity = 1; }
                    else if (strcmp(sel->selector, "TAdj") == 0)  { qis_sym = "__quantum__qis__t__adj";      arity = 1; }
                    else if (strcmp(sel->selector, "Reset") == 0) { qis_sym = "__quantum__qis__reset__body"; arity = 1; }
                    else if (strcmp(sel->selector, "CX") == 0)    { qis_sym = "__quantum__qis__cnot__body";  arity = 2; }
                    else if (strcmp(sel->selector, "CZ") == 0)    { qis_sym = "__quantum__qis__cz__body";    arity = 2; }
                    else if (strcmp(sel->selector, "Swap") == 0)  { qis_sym = "__quantum__qis__swap__body";  arity = 2; }
                    else if (strcmp(sel->selector, "Mz") == 0)    { qis_sym = "__quantum__qis__mz__body";    arity = 2; }
                    else if (strcmp(sel->selector, "CCX") == 0)   { qis_sym = "__quantum__qis__ccx__body";   arity = 3; }
                    else { /* not a gate selector: qis_sym stays NULL and the arity guard below skips it */ }

                    if (qis_sym && arity >= 1U && arity <= 3U) {
                        LLVMTypeRef param_tys[3] = { ptr_ty, ptr_ty, ptr_ty };
                        LLVMValueRef arg_vals[3];
                        ASTNode* cur = call->args;
                        for (unsigned k = 0; k < arity; k++) {
                            if (!cur) {
                                return NULL;
                            }
                            ValueInfo* vi = codegen_generate_expression(codegen, checker, cur);
                            if (!vi) return NULL;
                            LLVMValueRef loaded = vi->llvm_value;
                            if (vi->is_lvalue && vi->goo_type) {
                                LLVMTypeRef lt = codegen_type_to_llvm(codegen, vi->goo_type);
                                if (lt) {
                                    loaded = LLVMBuildLoad2(codegen->builder, lt, loaded, "qir.arg_load");
                                }
                            }
                            value_info_free(vi);
                            arg_vals[k] = LLVMBuildExtractValue(codegen->builder, loaded, 0, "qir.arg_ptr");
                            cur = cur->next;
                        }
                        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, qis_sym);
                        if (!fn) {
                            fn = LLVMAddFunction(codegen->module, qis_sym,
                                                 LLVMFunctionType(void_ty, param_tys, arity, 0));
                        }
                        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, arg_vals, arity, "");
                        return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
                    }
                }
            }
        }
    }

    // Method call: `recv.method(args)` where recv is a (pointer-to-)struct
    // value. Lowered to a direct call to the mangled function "T__method"
    // with the receiver prepended as the first argument. Non-method
    // selectors (unmatched packages) leave fn NULL and fall through to the
    // generic path below.
    if (call->function->type == AST_SELECTOR_EXPR) {
        SelectorExprNode* msel = (SelectorExprNode*)call->function;
        Type* recv_type = type_check_expression(checker, msel->expr);

        // error.Error(): nil-guarded read of the boxed message (Phase 6 Task 3).
        // The error type is a tagged nullable handle, not a struct — it has no
        // method set, so it must be special-cased before the struct/interface
        // dispatch below (which would resolve "error__Error", find nothing, and
        // fall through to the generic call path's "Undefined identifier").
        if (type_is_error(recv_type) &&
            strcmp(msel->selector, "Error") == 0) {
            ValueInfo* rv = codegen_generate_expression(codegen, checker, msel->expr);
            if (!rv) return NULL;
            LLVMValueRef recv_val = rv->llvm_value;
            if (rv->is_lvalue) {
                LLVMTypeRef rt = codegen_type_to_llvm(codegen, recv_type);
                if (rt) {
                    recv_val = LLVMBuildLoad2(codegen->builder, rt, recv_val, "err.recv");
                }
            }
            value_info_free(rv);

            // recv_val is the loaded nullable {i1 has_value, i8* handle}.
            LLVMValueRef is_null = codegen_check_nullable_null(codegen, recv_val);
            LLVMValueRef handle  = LLVMBuildExtractValue(codegen->builder, recv_val, 1, "err.handle");
            // ADR 0001: error(nil).Error() PANICS (Go parity: method call
            // on a nil interface value). Replaces the former select()'d
            // empty-string guard — the probe matrix's one silent-wrong-value
            // cell. goo_error_message is now only ever called on the
            // non-null arm.
            codegen_emit_nil_check_cond(codegen, is_null, expr);
            LLVMValueRef msgfn = LLVMGetNamedFunction(codegen->module, "goo_error_message");
            if (!msgfn) {
                codegen_error(codegen, expr->pos, "goo_error_message not found in module");
                return NULL;
            }
            LLVMTypeRef msgfn_ty = LLVMGlobalGetValueType(msgfn);
            LLVMValueRef cargs[] = { handle };
            LLVMValueRef msg = LLVMBuildCall2(codegen->builder, msgfn_ty, msgfn, cargs, 1, "err.msg");
            return value_info_new(NULL, msg, type_checker_get_builtin(checker, TYPE_STRING));
        }

        // Interface dispatch (P4-5): when the receiver is an interface value,
        // lower the call to a vtable dispatch instead of a direct mangled call.
        if (recv_type && recv_type->kind == TYPE_INTERFACE) {
            ValueInfo* iv = codegen_generate_expression(codegen, checker, msel->expr);
            if (!iv) return NULL;
            LLVMValueRef iface_val = iv->llvm_value;
            // A selector/index receiver (h.sh, shapes[0]) is returned as an
            // lvalue — the field/element address. Load the {vtable, data}
            // value before dispatch (which ExtractValues it); an identifier
            // receiver is already a loaded rvalue.
            if (iv->is_lvalue) {
                LLVMTypeRef ity = codegen_type_to_llvm(codegen, recv_type);
                if (ity) {
                    iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val,
                                               "ifc.recv");
                }
            }
            value_info_free(iv);

            // The interface method's own signature. Resolved here by name —
            // codegen_interface_dispatch repeats this lookup for the vtable
            // SLOT INDEX, but the argument shape has to be known before the
            // arguments are evaluated, and evaluation must stay on this side of
            // the call (see the ADR 0001 note below). A NULL isig means the
            // method does not exist on the interface: leave the arguments
            // uncoerced and let dispatch emit its own diagnostic rather than
            // duplicating the error here.
            Type* isig = NULL;
            for (InterfaceMethod* im = recv_type->data.interface.methods; im; im = im->next) {
                if (im->name && strcmp(im->name, msel->selector) == 0) {
                    isig = im->type;
                    break;
                }
            }
            // Interface method types carry NO receiver (the boxed data pointer
            // is prepended inside codegen_interface_dispatch), so params index
            // from 0 with no offset — unlike the concrete method loop, whose
            // receiver occupies param_types[0].
            size_t isig_params = (isig && isig->kind == TYPE_FUNCTION)
                                 ? isig->data.function.param_count : 0;
            int iface_is_variadic = isig && isig->kind == TYPE_FUNCTION
                                    && isig->data.function.is_variadic
                                    && isig->data.function.param_types
                                    && isig_params > 0;
            // Variadic: one arg per FIXED param plus exactly ONE packed slice,
            // never a 1:1 mapping with the actual argument count. Driving argc
            // off the SIGNATURE is what makes `ad.AddAll(1, 2, 3)` pass a single
            // []int rather than three i64s.
            size_t argc = 0;
            if (iface_is_variadic) {
                argc = isig_params;
            } else {
                for (ASTNode* a = call->args; a; a = a->next) argc++;
            }
            size_t ifixed_end = iface_is_variadic ? isig_params - 1 : (size_t)-1;
            LLVMValueRef* dargs = argc ? malloc(argc * sizeof(LLVMValueRef)) : NULL;
            if (argc && !dargs) return NULL;
            int iok = 1;
            size_t i = 0;
            ASTNode* a = call->args;
            for (; a; a = a->next, i++) {
                // Stop at the first trailing actual once the fixed params are
                // filled — everything from here packs into one slice below.
                // Leaves `a` pointing at that first trailing node (or NULL if
                // none were given), exactly as the other two loops do.
                if (iface_is_variadic && i >= ifixed_end) break;
                if (i >= argc) break;
                Type* param_type = (isig && i < isig_params)
                                   ? isig->data.function.param_types[i] : NULL;
                // Shared with the plain-call and method-call loops. This loop
                // previously had NONE of these five steps — it was a bare 1:1
                // positional walk, so an lvalue argument arrived as a raw
                // element address, a concrete into an `...any`/interface
                // parameter arrived unboxed, and a `?T` parameter arrived
                // unwrapped, each failing module verification.
                if (!codegen_emit_fixed_call_arg(codegen, checker, a, param_type,
                        param_type ? codegen_type_to_llvm(codegen, param_type) : NULL,
                        &dargs[i])) {
                    iok = 0;
                    break;
                }
            }
            if (iok && iface_is_variadic) {
                // `a` points at the first trailing actual, or NULL if none were
                // given (`ad.AddAll()` — the empty-slice case the pack helper
                // already handles). Shared with the other two loops.
                ValueInfo* packed = codegen_emit_variadic_pack(
                    codegen, checker, a, call->has_spread,
                    isig->data.function.param_types[isig_params - 1], expr->pos);
                if (!packed) {
                    iok = 0;
                } else {
                    dargs[isig_params - 1] = packed->llvm_value;
                    value_info_free(packed);
                }
            }
            if (!iok) { free(dargs); return NULL; }
            // ADR 0001 (T3 review): the nil-vtable check lives INSIDE
            // codegen_interface_dispatch, at its own vtable extraction —
            // not here — so it runs after the argument evaluation above,
            // matching Go's evaluate-args-then-panic order (see that
            // function's doc comment, interface_codegen.c).
            ValueInfo* r = codegen_interface_dispatch(codegen, checker, iface_val,
                                                      recv_type, msel->selector, dargs, argc,
                                                      expr);
            free(dargs);
            return r;
        }

        // Function generics Tier B: if the receiver's static type is a type
        // parameter, resolve it through the active monomorphization subst env
        // so `T.M()` dispatches to the concrete `C__M` (not the never-emitted
        // `T__M`). Identity on the non-generic path (active_subst is NULL).
        recv_type = (Type*)codegen_resolve_type(codegen, recv_type);

        // P4.7 (packages-B, B3): sync.Mutex / sync.WaitGroup methods have no
        // goo_pkg__sync__ symbol to resolve — sync has no Goo source body
        // (is_stdlib_shim_import), so the generic mangled-symbol lookup and
        // its P4.3 package-prefix retry below would both miss and this call
        // would misdiagnose through the embedding-promotion fallback as "no
        // such method". Intercept before any of that.
        {
            Package* sync_owner = type_receiver_owner_package(recv_type);
            // import_path, not ->name: ->name is the call-site identifier
            // (`import s "sync"` sets it to "s"), which would silently miss
            // this check under an alias. import_path is the canonical
            // path, alias-independent (mirrors the checker-side guard in
            // expression_checker.c's method-value rejection).
            if (sync_owner && sync_owner->import_path && strcmp(sync_owner->import_path, "sync") == 0) {
                return codegen_generate_sync_method_call(codegen, checker, expr, call, msel, recv_type);
            }
            if (sync_owner && sync_owner->import_path &&
                strcmp(sync_owner->import_path, "testing") == 0) {
                return codegen_generate_testing_method_call(codegen, checker, expr, call, msel, recv_type);
            }
        }

        // P4.6 (packages-C, C1): time.Time methods (UnixNano) have no
        // goo_pkg__time__ symbol either, for the same reason sync's don't —
        // "time" is a bespoke shim package (is_stdlib_shim_import), never
        // source-compiled. Intercept before the generic owner-routed path
        // for the same reason as the sync block just above.
        {
            Package* time_owner = type_receiver_owner_package(recv_type);
            if (time_owner && time_owner->import_path && strcmp(time_owner->import_path, "time") == 0) {
                return codegen_generate_time_method_call(codegen, checker, expr, call, msel, recv_type);
            }
        }

        const char* tn = type_receiver_name(recv_type);
        char* mangled = tn ? type_method_mangled_name(tn, msel->selector) : NULL;

        // P4.3 (packages-B, review-fix CRITICAL): the emitted symbol is
        // decided by the receiver type's OWNER, never by whichever module
        // symbol happens to exist under the bare name. A package-owned
        // receiver (e.g. shapes.Point) resolves the goo_pkg__<pkg>__
        // prefixed symbol ONLY — the DEFINITION side always emits package
        // methods under that prefix (function_codegen.c), for intra- and
        // cross-package callers alike — while a main-owned receiver
        // (owner NULL) resolves the bare symbol ONLY. The pre-fix
        // bare-first-with-prefix-retry order let a same-named MAIN method
        // (`func (p *Point) Scale` on main's own Point) silently hijack
        // cross-package dispatch: pointer receivers ran the wrong body,
        // value receivers died in the LLVM verifier — see
        // pkg_method_hijack_probe. `mangled` itself stays the BARE "T__m"
        // string throughout — it doubles as the checker-Variable lookup
        // key further down (never prefixed; type_checker_lookup_method
        // applies the same owner-routing there). `method_owner_type`
        // tracks which type's owner applies to that lookup — recv_type
        // here, or the embedded owner below.
        Type* method_owner_type = recv_type;
        LLVMValueRef fn = NULL;
        if (mangled) {
            Package* owner_pkg = type_receiver_owner_package(recv_type);
            if (owner_pkg) {
                char* pkg_sym = codegen_pkg_mangled_symbol(owner_pkg->name, mangled);
                if (pkg_sym) {
                    fn = LLVMGetNamedFunction(codegen->module, pkg_sym);
                    free(pkg_sym);
                }
            } else {
                fn = LLVMGetNamedFunction(codegen->module, mangled);
            }
        }

        // A SEEDED SHIM method (os.Stdout.Write) has no compiled function: the
        // checker exports it, and no Goo source implements it. Emit its adapter
        // under the very symbol just looked for, so from here on it behaves
        // exactly like an ordinary package method — receiver handling,
        // argument coercion and all. Same helper the interface thunk builder
        // uses, so the two paths cannot drift.
        if (!fn && mangled && recv_type) {
            Package* sowner = type_receiver_owner_package(recv_type);
            const char* stn = type_receiver_name(recv_type);
            Variable* smv = type_checker_lookup_method(checker, recv_type,
                                                       msel->selector, mangled);
            if (sowner && sowner->import_path && stn && smv && smv->type) {
                fn = codegen_get_or_emit_shim_method_adapter(
                    codegen, sowner->import_path, stn, msel->selector, smv->type);
            }
        }

        // Function generics Tier B: a bound method PROMOTED through an
        // embedded field (e.g. `Wrap` embeds `Base`, which declares
        // `Label`) has no direct `Wrap__Label` symbol — methods are only
        // ever emitted under their DECLARING type's mangled name. The
        // ordinary (non-generic) call path never hits this: the type
        // checker rewrites a promoted call's receiver expression to the
        // owning embedded field at type-check time (embed_wrap_base,
        // expression_checker.c's struct-selector path), so by codegen
        // recv_type is already the owner. A bounded T's method call is
        // checked differently — type_check_selector_expr's TYPE_PARAM
        // branch resolves directly against the interface bound with no AST
        // rewrite (expression_checker.c ~3628) — so after substitution the
        // receiver here is still the OUTER struct. Fall back to the same
        // embedding-resolve BFS the interface-thunk codegen already uses
        // (interface_codegen.c's build_thunk) to find the owning type, and
        // remember the hop path in `promo` so the receiver-address
        // construction below can walk it with GEPs (mirroring build_thunk's
        // own hop-walking loop) instead of the ordinary single-level
        // receiver logic.
        EmbedResult promo;
        memset(&promo, 0, sizeof(promo));
        if (!fn && recv_type && recv_type->kind == TYPE_STRUCT) {
            EmbedResult er = embedding_resolve(checker, recv_type, msel->selector);
            if (er.kind == EMBED_METHOD) {
                const char* otn = type_receiver_name(er.owner);
                char* omangled = otn ? type_method_mangled_name(otn, msel->selector) : NULL;
                // P4.3 (review-fix CRITICAL): same owner-routed symbol
                // choice as the direct (non-embedded) lookup above — a
                // method promoted from a package-owned embedded field
                // (e.g. `Wrap` embeds shapes.Point) resolves the prefixed
                // symbol ONLY, a main-owned one the bare symbol ONLY.
                LLVMValueRef ofn = NULL;
                if (omangled) {
                    Package* oowner_pkg = type_receiver_owner_package(er.owner);
                    if (oowner_pkg) {
                        char* opkg_sym = codegen_pkg_mangled_symbol(oowner_pkg->name, omangled);
                        if (opkg_sym) {
                            ofn = LLVMGetNamedFunction(codegen->module, opkg_sym);
                            free(opkg_sym);
                        }
                    } else {
                        ofn = LLVMGetNamedFunction(codegen->module, omangled);
                    }
                }
                if (ofn) {
                    free(mangled);
                    mangled = omangled;
                    fn = ofn;
                    promo = er;
                    method_owner_type = er.owner;
                } else {
                    free(omangled);
                }
            }
        }

        if (fn) {
            // Receiver kind comes from the method's registered type: a pointer
            // receiver (`func (c *T) m()`) takes params[0] as a pointer. For an
            // addressable value call `c.m()`, Go (and Goo as a Go superset)
            // auto-takes the address `(&c).m()` — pass the lvalue's storage
            // address, not a loaded struct value (which would mismatch the
            // signature and fail LLVM verification). When the receiver
            // expression is already a pointer, pass it through unchanged.
            // P4.3: mangled is bare; fall back to method_owner_type's
            // package exports if it isn't visible in main's own scope.
            Variable* mvar = type_checker_lookup_method(checker, method_owner_type,
                                                         msel->selector, mangled);
            Type* recv_param = (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION
                                && mvar->type->data.function.param_count > 0)
                ? mvar->type->data.function.param_types[0] : NULL;
            int ptr_recv = recv_param && recv_param->kind == TYPE_POINTER;
            int recv_is_ptr_value = recv_type && recv_type->kind == TYPE_POINTER;

            // Invariant: a registered method always carries its receiver as
            // params[0] (the parser splices it in; type_check_function_decl
            // records it). If we can't see it, the receiver kind is unknown
            // and any guess (value vs pointer) risks passing a mismatched
            // argument into the call — which the LLVM verifier rejects with a
            // crash and no diagnostic. Fail cleanly on the broken invariant
            // instead of degrading to a verifier abort.
            if (!recv_param) {
                codegen_error(codegen, expr->pos,
                    "internal: cannot resolve receiver type for method '%s'",
                    msel->selector);
                free(mangled);
                return NULL;
            }

            LLVMValueRef recv_arg = NULL;
            if (promo.kind == EMBED_METHOD) {
                // Promoted-through-embedding receiver: address the outer
                // struct, then GEP through each hop field (mirrors
                // build_thunk's hop-walking loop in interface_codegen.c),
                // following pointer indirection when a hop field is itself
                // an embedded pointer, landing on the owner's address. Then
                // pointer receivers take that address directly; value
                // receivers load through it.
                ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, msel->expr);
                if (!addr || !addr->is_lvalue) {
                    codegen_error(codegen, expr->pos,
                        "cannot call promoted method '%s' on non-addressable value",
                        msel->selector);
                    free(mangled);
                    return NULL;
                }
                // Identifier lvalues alias the value table; do not free addr
                // (mirrors the `&x` address-of path below and in
                // expression_codegen.c).
                LLVMValueRef recv_ptr = addr->llvm_value;
                Type* cur = recv_type;
                for (size_t h = 0; h < promo.len; h++) {
                    unsigned fidx = 0;
                    int found = 0;
                    for (size_t fi = 0; fi < cur->data.struct_type.field_count; fi++) {
                        if (strcmp(cur->data.struct_type.fields[fi].name, promo.path[h]) == 0) {
                            fidx = (unsigned)fi;
                            found = 1;
                            break;
                        }
                    }
                    if (!found) {
                        codegen_error(codegen, expr->pos,
                            "internal: embedding hop '%s' not found resolving promoted method '%s'",
                            promo.path[h], msel->selector);
                        free(mangled);
                        return NULL;
                    }
                    LLVMTypeRef cur_llvm = codegen_get_struct_type(codegen, cur);
                    recv_ptr = LLVMBuildStructGEP2(codegen->builder, cur_llvm, recv_ptr, fidx, "embed.hop");
                    Type* ft = cur->data.struct_type.fields[fidx].type;
                    if (ft->kind == TYPE_POINTER) {
                        recv_ptr = LLVMBuildLoad2(codegen->builder,
                            LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
                            recv_ptr, "embed.load");
                        cur = ft->data.pointer.pointee_type;
                    } else {
                        cur = ft;
                    }
                }
                if (ptr_recv) {
                    recv_arg = recv_ptr;
                } else {
                    LLVMTypeRef owner_llvm = codegen_type_to_llvm(codegen, cur);
                    recv_arg = owner_llvm
                        ? LLVMBuildLoad2(codegen->builder, owner_llvm, recv_ptr, "recv_load")
                        : recv_ptr;
                }
            } else if (ptr_recv && !recv_is_ptr_value) {
                // Auto-address-of: the receiver must be an addressable lvalue.
                ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, msel->expr);
                if (!addr || !addr->is_lvalue) {
                    codegen_error(codegen, expr->pos,
                        "cannot call pointer-receiver method '%s' on non-addressable value",
                        msel->selector);
                    free(mangled);
                    return NULL;
                }
                // Identifier lvalues alias the value table; do not free addr
                // (mirrors the `&x` address-of path in expression_codegen.c).
                recv_arg = addr->llvm_value;
            } else if (!ptr_recv && recv_is_ptr_value) {
                // Auto-deref: a value-receiver method called on a pointer
                // value `p.m()` is `(*p).m()` in Go (and Goo). Load the
                // pointed-to struct and pass it by value to match the
                // value-receiver signature. Without this, the raw pointer
                // would be handed to a value param and fail LLVM verification.
                ValueInfo* pv = codegen_generate_expression(codegen, checker, msel->expr);
                if (!pv) { free(mangled); return NULL; }
                LLVMValueRef ptr = pv->llvm_value;
                // A selector-expression receiver (e.g. `o.P.m()`) arrives as
                // an lvalue: llvm_value is the ADDRESS of the pointer-typed
                // field slot, not the pointer value itself. Load the pointer
                // out of the slot first, then dereference it below. An
                // identifier receiver (`p.m()`) is already the loaded
                // pointer value (is_lvalue=0) and needs no extra load here.
                if (pv->is_lvalue && pv->goo_type) {
                    LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
                    if (pt) ptr = LLVMBuildLoad2(codegen->builder, pt, ptr, "recv_load");
                }
                value_info_free(pv);
                LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, recv_param);
                if (!val_llvm) {
                    codegen_error(codegen, expr->pos,
                        "cannot lower receiver type for method '%s'",
                        msel->selector);
                    free(mangled);
                    return NULL;
                }
                // Go panics on `(*p).m()` with a nil p. Without this check the
                // copy below reads from address 0 (SIGSEGV, rc 139), and from
                // a large offset for a big struct.
                codegen_emit_nil_check(codegen, ptr, expr);
                recv_arg = LLVMBuildLoad2(codegen->builder, val_llvm, ptr, "recv_deref");
            } else {
                // Value receiver on a value, or pointer receiver on a
                // pointer. codegen_generate_expression auto-loads
                // IDENTIFIER lvalues to a value, but a selector-expression
                // receiver (e.g. `oo.P.Bump()`) arrives as an lvalue whose
                // llvm_value is the field's storage ADDRESS (is_lvalue=1) —
                // consumers own that load. Without it, the field's address
                // itself gets passed as the receiver: a pointer-receiver
                // call would then read/write through the field slot as if
                // it held a struct, corrupting the field (e.g. incrementing
                // the pointer's bit pattern in place); a value-receiver call
                // would load garbage starting at that address.
                ValueInfo* recv = codegen_generate_expression(codegen, checker, msel->expr);
                if (!recv) { free(mangled); return NULL; }
                LLVMValueRef rv = recv->llvm_value;
                if (recv->is_lvalue && recv->goo_type) {
                    LLVMTypeRef rt = codegen_type_to_llvm(codegen, recv->goo_type);
                    if (rt) rv = LLVMBuildLoad2(codegen->builder, rt, rv, "recv_load");
                }
                recv_arg = rv;
                value_info_free(recv);
            }
            // Variadic methods (`func (a *Acc) AddAll(ns ...int)`) take one
            // arg per FIXED param plus exactly ONE packed slice, never a 1:1
            // mapping with the actual argument count. Driving margc off the
            // SIGNATURE rather than off the AST arg count is the whole fix:
            // counting actuals passed `a.AddAll(1, 2, 3)` as three separate
            // i64 arguments and failed module verification.
            //
            // Indices line up with no offset arithmetic because the receiver
            // occupies slot 0 on both sides — it is param_types[0] and
            // margs[0] — so the packed slice lands at param_count - 1 in both.
            // msig is also what the nullable/interface coercion arms below
            // read (PR #220): the LLVM parameter types alone cannot
            // reconstruct a `?T` or interface shape from a lowered
            // `{i1, T}`/`{ptr, ptr}`.
            Type* msig = (mvar && mvar->type && mvar->type->kind == TYPE_FUNCTION)
                         ? mvar->type : NULL;
            size_t msig_params = msig ? msig->data.function.param_count : 0;
            int method_is_variadic = msig
                                     && msig->data.function.is_variadic
                                     && msig->data.function.param_types
                                     && msig_params > 1;
            // Fixed args occupy margs[1 .. fixed_end-1]; the packed slice
            // lands at margs[msig_params - 1].
            size_t mfixed_end = method_is_variadic ? msig_params - 1 : (size_t)-1;
            size_t margc;
            if (method_is_variadic) {
                margc = msig_params;
            } else {
                margc = 1;
                for (ASTNode* a = call->args; a; a = a->next) margc++;
            }
            LLVMValueRef* margs = malloc(sizeof(LLVMValueRef) * margc);
            if (!margs) { free(mangled); return NULL; }
            margs[0] = recv_arg;
            // Arc 10 (o): coerce each numeric argument to the callee's
            // declared LLVM parameter width, mirroring the plain user-call
            // arg loop (T4) — this path had NO coercion, so a checker-
            // admitted representable constant (`b.Set(K)`, K = 5, int8
            // param) arrived as a raw i64 and failed LLVM verification.
            // Param types come from the method's own signature; the shared
            // helper no-ops on matching/non-numeric kinds.
            LLVMTypeRef mfn_ty = LLVMGlobalGetValueType(fn);
            unsigned mfn_params = LLVMCountParamTypes(mfn_ty);
            LLVMTypeRef* mparam_tys = NULL;
            if (mfn_params > 0) {
                mparam_tys = malloc(sizeof(LLVMTypeRef) * mfn_params);
                if (mparam_tys) LLVMGetParamTypes(mfn_ty, mparam_tys);
            }
            // msig / msig_params are computed above, alongside margc.
            int ok = 1;
            size_t i = 1;
            ASTNode* a = call->args;
            for (; a; a = a->next, i++) {
                // Stop at the first trailing actual once the fixed params are
                // filled — everything from here is packed into one slice
                // below, not passed positionally. `a` is left pointing at
                // that first trailing node (or NULL if none were given),
                // exactly as the plain-call loop leaves its own `arg`.
                if (method_is_variadic && i >= mfixed_end) break;
                Type* param_type = (msig && i < msig_params)
                                   ? msig->data.function.param_types[i] : NULL;

                // All five per-argument steps live in
                // codegen_emit_fixed_call_arg, shared with the plain-call and
                // interface-dispatch loops. This loop's width coercion targets
                // the REAL LLVM function type (mparam_tys) rather than the
                // lowered declared param type — see that helper's doc comment.
                if (!codegen_emit_fixed_call_arg(codegen, checker, a, param_type,
                        (mparam_tys && i < mfn_params) ? mparam_tys[i] : NULL,
                        &margs[i])) {
                    ok = 0;
                    break;
                }
            }
            free(mparam_tys);
            if (ok && method_is_variadic) {
                // `a` points at the first trailing actual, or NULL if none
                // were given (`a.AddAll()` — the empty-slice case the pack
                // helper already handles). Shared with the plain-call loop.
                ValueInfo* packed = codegen_emit_variadic_pack(
                    codegen, checker, a, call->has_spread,
                    msig->data.function.param_types[msig_params - 1], expr->pos);
                if (!packed) {
                    ok = 0;
                } else {
                    margs[msig_params - 1] = packed->llvm_value;
                    value_info_free(packed);
                }
            }
            if (!ok) { free(margs); free(mangled); return NULL; }
            LLVMValueRef result = LLVMBuildCall2(codegen->builder,
                LLVMGlobalGetValueType(fn), fn, margs, (unsigned)margc, "");
            free(margs);
            free(mangled);
            return value_info_new(NULL, result, type_check_call_expr(checker, expr));
        }
        free(mangled);
    }

    // Function-generics Task 10 (Part B — call rewiring): a generic call
    // site (call->type_arg_count > 0, stamped by type_check_generic_call in
    // expression_checker.c only when the callee resolves to a generic
    // Variable) must dispatch to its MONOMORPHIZED INSTANCE symbol, never
    // the template's own bare name — codegen_generate_declaration
    // (codegen.c) skips emitting the generic template itself (Task 4), so
    // e.g. `Id` was never registered in this module; only instances like
    // `Id__int64` were, by codegen_monomorphize's worklist (Part A,
    // monomorphize.c) which ran to completion BEFORE any function body
    // (including this one) was emitted. This takes precedence over the
    // ordinary bare-name resolution below.
    //
    // type_substitute resolves each call->type_args[i] through
    // codegen->active_subst/active_subst_n: identity when this call site is
    // itself concrete (e.g. a call inside main — active_subst is NULL,
    // active_subst_n is 0, so the TYPE_PARAM case's bounds check never
    // fires and every arg is returned unchanged), or a full recursive
    // rewrite (TYPE_PARAM -> the enclosing instance's concrete binding, and
    // composite shapes like TYPE_SLICE/TYPE_POINTER/TYPE_FUNCTION rewritten
    // element-wise) when this call is being emitted INSIDE a generic body
    // that codegen_generate_function_instance is currently stamping (Part
    // A's nested-call discovery always pre-stamps that nested callee before
    // this body is ever emitted, so the instance looked up below is
    // guaranteed to already exist — this path only looks it up, it never
    // stamps). This MUST be the same recursive substitution Part A's
    // mono_instantiate uses to stamp the nested instance's mangled name
    // (monomorphize.c) — the single-level codegen_resolve_type only
    // rewrites a bare top-level TYPE_PARAM, so a composite type-arg like
    // `[]T` would keep its unbound element (`[]T` instead of `[]int`) and
    // mangle to a symbol Part A never stamped.
    // Comptime+generic composition (sub-project 2, Task 3): a call site can
    // carry BOTH axes at once (call->type_arg_count > 0 AND
    // call->comptime_value_arg_count > 0), e.g. `kernel[int64](4, arr)` where
    // `kernel` is declared `func kernel[T](comptime n int, arr [n]T)`. That
    // combined instance was stamped by the monomorphizer under
    // codegen_mangle_combined_instance's name (types first, then `__n<v>`
    // segments — monomorphize.c), NOT under either single-axis mangling, so
    // it must be looked up FIRST, before either single-axis branch below gets
    // a chance to mangle-and-miss (a per-type-only or per-value-only lookup
    // against a combined symbol always fails, which is exactly the
    // `Undefined identifier` regression this three-way replaces). This is a
    // genuine three-way dispatch (if / else-if / else-if): combined, then
    // generic-only, then comptime-only — never more than one branch can fire
    // for a given call, so `func_val` is unambiguous going into the fallback
    // below.
    ValueInfo* func_val = NULL;
    IdentifierNode* gid_base = codegen_call_ident_callee(call->function);
    if (call->type_arg_count > 0 && call->comptime_value_arg_count > 0 &&
        gid_base) {
        IdentifierNode* gid = gid_base;
        Type** concrete_args = malloc(sizeof(Type*) * call->type_arg_count);
        if (!concrete_args) return NULL;
        // Same substitution discipline as the generic-only branch below:
        // when this call site sits inside an enclosing generic instance
        // currently being stamped, its own type_args are still expressed in
        // terms of the ENCLOSING instance's type params and must be resolved
        // through codegen->active_subst before mangling, or the lookup below
        // targets a symbol Part A (monomorphize.c) never stamped.
        for (size_t i = 0; i < call->type_arg_count; i++) {
            concrete_args[i] = type_substitute(call->type_args[i],
                codegen->active_subst, codegen->active_subst_n);
        }
        char* sym = codegen_mangle_combined_instance(gid->name, concrete_args,
            call->type_arg_count, call->comptime_value_args,
            call->comptime_value_arg_count);
        LLVMValueRef inst = sym ? LLVMGetNamedFunction(codegen->module, sym) : NULL;
        free(sym);
        if (inst) {
            // Mirror the generic-only branch's substituted-signature
            // discipline: downstream nullable-wrap / interface-box /
            // numeric-width-coercion logic needs the concrete
            // (post-type-substitution) parameter/return types the emitted
            // LLVM function actually has, not the template's TYPE_PARAM-
            // bearing signature. The comptime axis never changes the
            // callee's TYPE (only which literal a `comptime` param resolves
            // to inside the body), so only the type args need substituting
            // here — exactly like the generic-only branch.
            Variable* gvar = type_checker_lookup_variable(checker, gid->name);
            Type* concrete_sig = gvar
                ? type_substitute(gvar->type, concrete_args, call->type_arg_count)
                : NULL;
            func_val = value_info_new(gid->name, inst, concrete_sig);
        }
        free(concrete_args);
    } else if (call->type_arg_count > 0 && gid_base) {
        IdentifierNode* gid = gid_base;
        Type** concrete_args = malloc(sizeof(Type*) * call->type_arg_count);
        if (!concrete_args) return NULL;
        for (size_t i = 0; i < call->type_arg_count; i++) {
            concrete_args[i] = type_substitute(call->type_args[i],
                codegen->active_subst, codegen->active_subst_n);
        }
        char* sym = codegen_mangle_instance(gid->name, concrete_args, call->type_arg_count);
        LLVMValueRef inst = LLVMGetNamedFunction(codegen->module, sym);
        free(sym);
        if (inst) {
            // The instance's REAL (post-substitution) signature — downstream
            // nullable-wrap / interface-box / numeric-width-coercion logic
            // below needs the concrete parameter/return types the emitted
            // LLVM function actually has, not the template's own
            // TYPE_PARAM-bearing signature.
            Variable* gvar = type_checker_lookup_variable(checker, gid->name);
            Type* concrete_sig = gvar
                ? type_substitute(gvar->type, concrete_args, call->type_arg_count)
                : NULL;
            func_val = value_info_new(gid->name, inst, concrete_sig);
        }
        free(concrete_args);
    } else if (call->comptime_value_arg_count > 0 &&
               call->function->type == AST_IDENTIFIER) {
        // Comptime value params Task 3 (call rewiring): a comptime call site
        // (call->comptime_value_arg_count > 0, stamped by type_check_call_expr
        // in expression_checker.c only for a plain identifier callee — see that
        // function's recording-site doc comment) must dispatch to its
        // MONOMORPHIZED INSTANCE symbol, never the template's own bare name:
        // codegen_generate_declaration (codegen.c) skips emitting a plain
        // comptime-param function's template directly, so e.g. `fill` is never
        // registered in this module under its bare name — only instances like
        // `fill__n4` are, by codegen_monomorphize's comptime worklist
        // (monomorphize.c), which runs to completion BEFORE any function body
        // (including this one) is emitted. Mirrors the generic-call rewiring
        // above, one axis over: no type_substitute needed here, since a
        // comptime value doesn't change the callee's TYPE (only which literal
        // `n` resolves to inside its body) — the signature is just the plain
        // Variable's own type, unchanged. Reached only when the combined
        // branch above did NOT fire (call->type_arg_count == 0 here), by
        // construction of this if/else-if/else-if chain.
        IdentifierNode* cid = (IdentifierNode*)call->function;
        char* sym = codegen_mangle_comptime_instance(cid->name,
            call->comptime_value_args, call->comptime_value_arg_count);
        LLVMValueRef inst = sym ? LLVMGetNamedFunction(codegen->module, sym) : NULL;
        free(sym);
        if (inst) {
            Variable* cvar = type_checker_lookup_variable(checker, cid->name);
            func_val = value_info_new(cid->name, inst, cvar ? cvar->type : NULL);
        }
    }

    if (!func_val) {
        // See codegen_resolve_callee's comment: a bare identifier not
        // shadowed by a local variable/parameter resolves to the BARE LLVM
        // global function (the unconditionally-unchanged direct-call path);
        // anything else evaluates through the ordinary expression path and
        // may yield the universal `{ fn_ptr, env_ptr }` function-VALUE pair.
        func_val = codegen_resolve_callee(codegen, checker, call->function);
    }
    if (!func_val) return NULL;

    // The callee's declared parameter types drive nullable auto-wrapping:
    // a bare `T` or the nil literal passed to a `?T` parameter must be
    // lowered to the {i1,T} nullable struct, not stored raw.
    Type* func_goo_type = func_val->goo_type;

    // Generate arguments
    size_t arg_count = 0;
    ASTNode* arg = call->args;
    while (arg) {
        arg_count++;
        arg = arg->next;
    }

    // Task 2 (variadic ...T params, pack-only — Go's slice-sugar model, NOT
    // C varargs): a variadic callee's LLVM call site has one arg per FIXED
    // (non-variadic) param plus exactly ONE packed-slice arg built from
    // however many trailing actuals were given (0 or more) — never a 1:1
    // mapping with arg_count like the ordinary path below. param_types is
    // guaranteed non-NULL and param_count >= 1 here: is_variadic is only
    // ever set (declare_function_signature) alongside a real signature whose
    // last entry is the TYPE_SLICE element wrapper; the NULL-param
    // println/print/panic builtins are user-callable only by their own
    // dedicated codegen paths (dispatched earlier in this function), never
    // reaching this generic call path.
    int callee_is_variadic = func_goo_type && func_goo_type->kind == TYPE_FUNCTION
                              && func_goo_type->data.function.is_variadic
                              && func_goo_type->data.function.param_types
                              && func_goo_type->data.function.param_count > 0;
    size_t fixed_count = callee_is_variadic
        ? func_goo_type->data.function.param_count - 1 : arg_count;
    size_t llvm_argc = callee_is_variadic
        ? func_goo_type->data.function.param_count : arg_count;

    LLVMValueRef* args = NULL;
    if (llvm_argc > 0) {
        args = malloc(sizeof(LLVMValueRef) * llvm_argc);
        if (!args) {
            value_info_free(func_val);
            return NULL;
        }

        arg = call->args;
        for (size_t i = 0; i < fixed_count; i++) {
            Type* param_type = NULL;
            if (func_goo_type && func_goo_type->kind == TYPE_FUNCTION &&
                i < func_goo_type->data.function.param_count) {
                param_type = func_goo_type->data.function.param_types[i];
            }

            // All five per-argument steps (nil literal, evaluate, comptime
            // array-length enforcement, nullable-wrap/interface-box, lvalue
            // load + width coercion) live in codegen_emit_fixed_call_arg,
            // shared with the method-call and interface-dispatch loops. The
            // width coercion targets the LOWERED declared param type here; see
            // that helper's doc comment for why the loops differ on that.
            if (!codegen_emit_fixed_call_arg(codegen, checker, arg, param_type,
                                             param_type ? codegen_type_to_llvm(codegen, param_type) : NULL,
                                             &args[i])) {
                free(args);
                value_info_free(func_val);
                return NULL;
            }
            arg = arg->next;
        }

        // Task 2: pack every remaining trailing actual (0 or more — `arg`
        // now points at the first trailing node, or NULL if none were
        // given) into the variadic param's slice. Reuses the SAME
        // construction helper the `[]T{...}` literal path uses
        // (codegen_build_slice_from_elems, exposed non-static in codegen.h
        // for this call site) instead of duplicating the alloca/store/
        // insertvalue sequence: it evaluates each trailing arg expression
        // itself (once — not double-evaluated here), applying the identical
        // nullable-wrap / interface-box / constant-width-normalize /
        // slice_coerce_elem rules a `[]int{...}` literal's elements get.
        // Zero trailing args (`sum()`) is exactly the `first_elem == NULL`
        // case that path already handles for an empty literal.
        if (callee_is_variadic) {
            // `arg` now points at the first trailing actual, or NULL if none
            // were given. See codegen_emit_variadic_pack (shared with the
            // method-call loop) for the pack-vs-spread split.
            ValueInfo* packed = codegen_emit_variadic_pack(
                codegen, checker, arg, call->has_spread,
                func_goo_type->data.function.param_types[fixed_count], expr->pos);
            if (!packed) {
                free(args);
                value_info_free(func_val);
                return NULL;
            }
            args[fixed_count] = packed->llvm_value;
            value_info_free(packed);
        }
    }

    // Generate the call. A direct callee (LLVMIsAFunction — the bare-call
    // path codegen_resolve_callee preserves above) calls unconditionally
    // unchanged: `call @F(args...)`. Anything else is a function VALUE: the
    // universal fat pointer `{ fn_ptr, env_ptr }` (env FIRST — see
    // docs/superpowers/specs/2026-07-03-closures-design.md
    // "Representation", a change-together contract Branch B's closures build
    // on unseen). codegen_generate_selector_expr / codegen_generate_
    // index_expr both return a func-typed field/element as its ADDRESS
    // (is_lvalue=1) — load it through the goo type before extracting; a
    // local var/param is the same shape. Extract fn_ptr (idx 0) / env_ptr
    // (idx 1) and call `fn_ptr(env_ptr, args...)` — the exact ABI
    // codegen_get_func_thunk's thunks and codegen_get_funcval_call_type
    // both build (function_codegen.c / type_mapping.c).
    LLVMValueRef callee_val = func_val->llvm_value;
    LLVMValueRef result;

    if (callee_val && LLVMIsAFunction(callee_val)) {
        // Unchanged bare-call path. LLVMGetElementType doesn't work with
        // LLVM 22 opaque pointers — use LLVMGlobalGetValueType which
        // returns the underlying function type directly for any global
        // value (functions are globals). Use an empty result name for void
        // functions (invalid to name a void value).
        LLVMTypeRef func_llvm_type = LLVMGlobalGetValueType(callee_val);
        const char* result_name = (LLVMGetTypeKind(LLVMGetReturnType(func_llvm_type)) == LLVMVoidTypeKind)
                                  ? "" : "call";
        result = LLVMBuildCall2(codegen->builder, func_llvm_type, callee_val, args, (unsigned)llvm_argc, result_name);
    } else {
        if (func_val->is_lvalue && func_goo_type) {
            LLVMTypeRef pair_ty = codegen_type_to_llvm(codegen, func_goo_type);
            if (pair_ty) {
                callee_val = LLVMBuildLoad2(codegen->builder, pair_ty, callee_val, "funcval_load");
            }
        }
        if (!callee_val || !func_goo_type || func_goo_type->kind != TYPE_FUNCTION) {
            codegen_error(codegen, expr->pos,
                          "internal: indirect call target is not a function value");
            free(args);
            value_info_free(func_val);
            return NULL;
        }

        LLVMValueRef fn_ptr  = LLVMBuildExtractValue(codegen->builder, callee_val, 0, "funcval_fn");
        LLVMValueRef env_ptr = LLVMBuildExtractValue(codegen->builder, callee_val, 1, "funcval_env");

        // Task 3: guard the indirect call only — a nil func VALUE (zero-
        // valued `var f func(...)...`, never assigned) has fn_ptr == NULL.
        codegen_emit_funcnil_check(codegen, fn_ptr, expr);

        LLVMTypeRef call_type = codegen_get_funcval_call_type(codegen, func_goo_type);
        if (!call_type) {
            codegen_error(codegen, expr->pos, "internal: cannot build indirect-call type");
            free(args);
            value_info_free(func_val);
            return NULL;
        }

        LLVMValueRef* full_args = malloc(sizeof(LLVMValueRef) * (llvm_argc + 1));
        if (!full_args) {
            free(args);
            value_info_free(func_val);
            return NULL;
        }
        full_args[0] = env_ptr;
        for (size_t i = 0; i < llvm_argc; i++) full_args[i + 1] = args[i];

        const char* result_name = (LLVMGetTypeKind(LLVMGetReturnType(call_type)) == LLVMVoidTypeKind)
                                  ? "" : "call";
        result = LLVMBuildCall2(codegen->builder, call_type, fn_ptr, full_args,
                                (unsigned)(llvm_argc + 1), result_name);
        free(full_args);
    }

    free(args);

    // Get return type
    Type* return_type = type_check_call_expr(checker, expr);
    value_info_free(func_val);

    if (!return_type) {
        return NULL;
    }

    return value_info_new(NULL, result, return_type);
#endif
}

ValueInfo* codegen_generate_make_chan_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if LLVM_AVAILABLE
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    
    CallExprNode* call = (CallExprNode*)expr;
    
    // Count arguments: make_chan(type, buffer_size)
    size_t arg_count = 0;
    ASTNode* arg = call->args;
    while (arg) {
        arg_count++;
        arg = arg->next;
    }
    
    if (arg_count < 1 || arg_count > 2) {
        codegen_error(codegen, expr->pos, "make_chan requires 1 or 2 arguments: make_chan(type) or make_chan(type, buffer_size)");
        return NULL;
    }
    
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);

    // Derive elem_size from the channel's element type (Task 2).
    // We must use the LLVM ABI size (with alignment padding) rather than
    // Type.size (a sequential field sum that ignores padding). For a struct
    // like {int8, int64} Goo computes Type.size=9 while the LLVM ABI size
    // is 16 (7 bytes of padding follow the int8 field so int64 is aligned).
    // Using Type.size would make goo_make_chan allocate 9-byte ring slots,
    // causing goo_chan_send/recv to memcpy only 9 of the 16 bytes and silently
    // truncate the int64 field.
    //
    // target_machine is NULL here — it is only set inside codegen_emit_to_file,
    // which runs after all expression lowering. The previous fallback via
    // codegen->target_machine was therefore permanently dead code.
    //
    // Instead: the module's target triple is set by codegen_initialize_target
    // before any expression lowering, so we can derive the correct ABI layout
    // by spinning up a temporary TargetMachine from that triple.
    size_t elem_bytes = sizeof(int);
    if (expr->node_type && expr->node_type->kind == TYPE_CHANNEL &&
        expr->node_type->data.channel.element_type) {
        Type* elem_t = expr->node_type->data.channel.element_type;
        LLVMTypeRef llvm_elem = codegen_type_to_llvm(codegen, elem_t);
        int got_abi_size = 0;
        if (llvm_elem) {
            // Build a throw-away TargetMachine purely to get the ABI data
            // layout for this platform.  The module triple is always non-empty
            // at this point (codegen_initialize_target guarantees it).
            const char* mod_triple = LLVMGetTarget(codegen->module);
            if (mod_triple && *mod_triple) {
                LLVMTargetRef tgt = NULL;
                char* err = NULL;
                if (!LLVMGetTargetFromTriple(mod_triple, &tgt, &err)) {
                    LLVMTargetMachineRef tmp_tm = LLVMCreateTargetMachine(
                        tgt, mod_triple, "generic", "",
                        LLVMCodeGenLevelNone, LLVMRelocDefault,
                        LLVMCodeModelDefault);
                    if (tmp_tm) {
                        LLVMTargetDataRef td = LLVMCreateTargetDataLayout(tmp_tm);
                        if (td) {
                            uint64_t abi_sz = LLVMABISizeOfType(td, llvm_elem);
                            if (abi_sz > 0) {
                                elem_bytes = (size_t)abi_sz;
                                got_abi_size = 1;
                            }
                            LLVMDisposeTargetData(td);
                        }
                        LLVMDisposeTargetMachine(tmp_tm);
                    }
                } else {
                    if (err) LLVMDisposeMessage(err);
                }
            }
        }
        if (!got_abi_size && elem_t->size > 0) {
            // LLVM path unavailable (no registered target for the triple).
            // Type.size is correct for primitives and aligned structs; it
            // under-counts padded structs, but there is no better option here.
            elem_bytes = elem_t->size;
        }
    }
    LLVMValueRef elem_size = LLVMConstInt(i64, elem_bytes, 0);

    // Get buffer size (default to 0 for unbuffered channel)
    LLVMValueRef buffer_size = LLVMConstInt(i64, 0, 0);
    if (arg_count == 2) {
        // Generate the buffer size argument
        ASTNode* size_arg = call->args->next;  // Second argument
        ValueInfo* size_val = codegen_generate_expression(codegen, checker, size_arg);
        if (!size_val) return NULL;

        // Load through the address first when the capacity is an lvalue
        // (e.g. a struct-field selector `p.count`) — otherwise the pointer
        // itself reaches the ZExt below and fails verification. Mirrors the
        // load-if-lvalue idiom the make(slice) length/capacity path uses.
        if (size_val->is_lvalue && size_val->goo_type) {
            LLVMTypeRef st = codegen_type_to_llvm(codegen, size_val->goo_type);
            if (st) {
                size_val->llvm_value = LLVMBuildLoad2(codegen->builder, st,
                                                      size_val->llvm_value,
                                                      "make_chan_cap_load");
                size_val->is_lvalue = 0;
            }
        }

        // Convert to size_t if needed
        buffer_size = size_val->llvm_value;
        if (LLVMTypeOf(buffer_size) != i64) {
            buffer_size = LLVMBuildZExt(codegen->builder, buffer_size, i64, "buffer_size_ext");
        }
        value_info_free(size_val);
    }

    // Get the goo_make_chan function — build all types in codegen->context
    LLVMTypeRef param_types[] = { i64, i64 };
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef make_chan_func_type = LLVMFunctionType(void_ptr_type, param_types, 2, 0);

    LLVMValueRef make_chan_func = LLVMGetNamedFunction(codegen->module, "goo_make_chan");
    if (!make_chan_func) {
        // Declare goo_make_chan if not already declared
        make_chan_func = LLVMAddFunction(codegen->module, "goo_make_chan", make_chan_func_type);
    }

    // Call goo_make_chan(elem_size, buffer_size)
    LLVMValueRef args[] = { elem_size, buffer_size };
    LLVMValueRef channel = LLVMBuildCall2(codegen->builder, make_chan_func_type, make_chan_func, args, 2, "new_channel");

    // Create result value info
    ValueInfo* result_info = xmalloc(sizeof(ValueInfo));
    result_info->name = NULL;
    result_info->llvm_value = channel;
    result_info->goo_type = expr->node_type;  // resolved TYPE_CHANNEL from type checker (Task 2 uses this)
    result_info->is_lvalue = 0;
    result_info->is_moved = 0;
    result_info->is_initialized = 1;

    return result_info;
#else
    codegen_error(codegen, expr->pos, "Channel creation requires LLVM");
    return NULL;
#endif
}

// strconv.Atoi(string) -> !int
// Calls the runtime goo_string_to_int(goo_string_t s, int64_t* out) -> int.
// On success (ok!=0) wraps *out as a !int success union; on failure wraps
// "strconv.Atoi: invalid syntax" as the error string.
static ValueInfo* codegen_generate_atoi_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for strconv.Atoi");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;
    if (!call->args) {
        codegen_error(codegen, expr->pos, "strconv.Atoi: expected one string argument");
        return NULL;
    }

    // The !int result type is in expr->node_type (set by type_check_call_expr).
    Type* result_type = expr->node_type;
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "strconv.Atoi: no !int type context");
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    // Locate the pre-declared runtime function.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_to_int");
    if (!fn) {
        codegen_error(codegen, expr->pos, "goo_string_to_int not found in module");
        return NULL;
    }

    // Evaluate the string argument; load through lvalue if needed.
    ValueInfo* str_vi = codegen_generate_expression(codegen, checker, call->args);
    if (!str_vi) return NULL;
    LLVMValueRef str_val = str_vi->llvm_value;
    if (str_vi->is_lvalue && str_vi->goo_type) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, str_vi->goo_type);
        if (st) str_val = LLVMBuildLoad2(codegen->builder, st, str_val, "atoi_str");
    }
    value_info_free(str_vi);

    // alloca i64 out — receives the parsed value on success.
    LLVMTypeRef i64_type = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef out_ptr = codegen_create_entry_alloca(codegen, i64_type, "atoi_out");

    // ok = goo_string_to_int(str_val, out_ptr)
    LLVMValueRef call_args[] = { str_val, out_ptr };
    LLVMValueRef ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                     fn, call_args, 2, "atoi_ok");

    // Branch on ok != 0.
    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "atoi_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "atoi.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "atoi.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "atoi.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    // Success block: load *out, wrap in !int success union.
    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef int_val = LLVMBuildLoad2(codegen->builder, i64_type, out_ptr, "atoi_val");
    Type* int_type = result_type->data.error_union.value_type;
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, int_val, int_type);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    // Error block: build a goo_string_t from the literal message and wrap in !int error union.
    codegen_set_insert_point(codegen, error_block);
    const char* err_msg = "strconv.Atoi: invalid syntax";
    LLVMValueRef msg_ptr = LLVMBuildGlobalStringPtr(codegen->builder, err_msg, "atoi_err_ptr");
    LLVMTypeRef str_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef msg_val = LLVMGetUndef(str_llvm);
    msg_val = LLVMBuildInsertValue(codegen->builder, msg_val, msg_ptr, 0, "atoi_err_data");
    LLVMValueRef msg_len = LLVMConstInt(i64_type,
                                        (unsigned long long)strlen(err_msg), 0);
    msg_val = LLVMBuildInsertValue(codegen->builder, msg_val, msg_len, 1, "atoi_err_len");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, msg_val);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    // Merge block: PHI the two !int union values.
    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "atoi_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}

// os.ReadFile(string) -> ![]byte / os.ReadLine() -> !string (P4.8).
// Both runtime functions (goo_os_read_file, goo_os_read_line) share the
// SAME ok-flag + goo_string_t* out-param shape as goo_string_to_int above
// (see codegen_generate_atoi_call) — an i32 ok return plus one out-param
// that the callee fills with EITHER the success value OR the error message,
// so both branches below load the same out_ptr rather than needing two
// separate value sources (Atoi's error branch instead builds a compile-time
// literal, since strconv's error text never depends on runtime state; P4.8's
// errors do — "os.ReadFile <path>: <strerror>" — so the message has to come
// from the runtime call itself). Shared between the two P4.8 call sites
// (rather than one bespoke function per site, Atoi-style) because they are
// otherwise IDENTICAL beyond the runtime symbol name and the presence of a
// path argument; path_arg is NULL for ReadLine (no arguments), non-NULL for
// ReadFile's single string argument.
static ValueInfo* codegen_generate_string_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                       ASTNode* expr, const char* runtime_symbol,
                                                       ASTNode* path_arg) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for %s", runtime_symbol);
    return NULL;
#else
    if (!codegen || !checker || !expr) return NULL;

    // The !string or ![]byte result type is in expr->node_type (set by
    // shim_signature_lookup via SHIM_RET_STRING_RESULT / SHIM_RET_BYTES_RESULT).
    Type* result_type = expr->node_type;
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "%s: no error-union type context", runtime_symbol);
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!fn) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    // alloca goo_string_t out — receives EITHER the success value or the
    // error message, decided by the ok flag below.
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef out_ptr = codegen_create_entry_alloca(codegen, string_llvm, "str_result_out");

    LLVMValueRef ok;
    if (path_arg) {
        LLVMValueRef path_ptr = NULL;
        LLVMValueRef path_len = NULL;
        if (!codegen_arg_as_ptr_len(codegen, checker, path_arg, &path_ptr, &path_len)) {
            return NULL;
        }
        LLVMValueRef call_args[] = { path_ptr, path_len, out_ptr };
        ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, call_args, 3, "str_result_ok");
    } else {
        LLVMValueRef call_args[] = { out_ptr };
        ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, call_args, 1, "str_result_ok");
    }

    // Branch on ok != 0.
    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "str_result_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "str_result.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "str_result.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "str_result.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    // Success block: load *out (the success content), wrap in the success union.
    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef success_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_ptr, "str_result_val");
    Type* value_type = result_type->data.error_union.value_type;
    LLVMValueRef success_val = success_str;
    if (value_type && value_type->kind == TYPE_SLICE) {
        // os.ReadFile's ![]byte: the runtime read the file into a fresh
        // goo_alloc block that nothing else holds, which is exactly a slice's
        // backing array, so the slice takes the buffer over as {data, len,
        // cap=len}. No copy, and no second owner.
        // The slice adopts a byte buffer, so only []byte may take this arm.
        GOO_ASSERT((value_type->data.slice.element_type != NULL) &&
                   (value_type->data.slice.element_type->kind == TYPE_UINT8));
        LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, value_type);
        if (!slice_llvm) {
            codegen_error(codegen, expr->pos, "%s: cannot lower the []byte result type",
                          runtime_symbol);
            return NULL;
        }
        LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, success_str, 0, "bytes_result_data");
        LLVMValueRef len = LLVMBuildExtractValue(codegen->builder, success_str, 1, "bytes_result_len");
        success_val = LLVMGetUndef(slice_llvm);
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, data, 0, "bytes_result_sl_data");
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, len, 1, "bytes_result_sl_len");
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, len, 2, "bytes_result_sl_cap");
    }
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, success_val, value_type);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    // Error block: load *out (the error message the SAME runtime call wrote
    // on the ok=0 path), wrap in !string error union.
    codegen_set_insert_point(codegen, error_block);
    LLVMValueRef error_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_ptr, "str_result_err");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, error_str);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    // Merge block: PHI the two !string union values.
    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "str_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}

// far.Listen/Dial (!int) and far.RecvF64 (!float64), M2-B1. Same ok-flag
// shape as codegen_generate_string_result_call above, but with TWO
// out-params (typed value slot + goo_string_t error slot) because the
// success type is not a string: ok=1 -> load *out_val, wrap success;
// ok=0 -> load *out_err, wrap error. `arg` is the single ASTNode* argument
// (the caller passes call->args directly, ReadFile-arm style); arg_is_string
// selects codegen_arg_as_ptr_len (Listen/Dial's url) vs a plain
// codegen_generate_expression + lvalue-load (RecvF64's int handle).
// FarResultKind and this signature are forward-declared near the top of the
// file (see comment there for why).
static ValueInfo* codegen_generate_far_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                    ASTNode* expr, const char* runtime_symbol,
                                                    FarResultKind kind, ASTNode* arg,
                                                    int arg_is_string) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for %s", runtime_symbol);
    return NULL;
#else
    if (!codegen || !checker || !expr) return NULL;

    Type* result_type = expr->node_type; // !int64 or !float64 via shim table
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "%s: no error-union type context", runtime_symbol);
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!fn) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    LLVMTypeRef val_llvm = (kind == FAR_RESULT_I64)
        ? LLVMInt64TypeInContext(codegen->context)
        : LLVMDoubleTypeInContext(codegen->context);
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef out_val_ptr = codegen_create_entry_alloca(codegen, val_llvm, "far_result_val_out");
    LLVMValueRef out_err_ptr = codegen_create_entry_alloca(codegen, string_llvm, "far_result_err_out");

    LLVMValueRef first;
    LLVMValueRef first_len = NULL;  // the url length, for a string argument only
    if (arg_is_string) {
        if (!codegen_arg_as_ptr_len(codegen, checker, arg, &first, &first_len)) {
            return NULL;
        }
    } else {
        ValueInfo* vi = codegen_generate_expression(codegen, checker, arg);
        if (!vi) {
            return NULL;
        }
        first = vi->llvm_value;
        if (vi->is_lvalue && vi->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, vi->goo_type);
            if (at) first = LLVMBuildLoad2(codegen->builder, at, first, "far_arg_val");
        }
        value_info_free(vi);
    }
    LLVMValueRef call_args[4] = { first, NULL, NULL, NULL };
    unsigned call_argc = 0;
    if (first_len) {
        call_args[1] = first_len;
        call_args[2] = out_val_ptr;
        call_args[3] = out_err_ptr;
        call_argc = 4;
    } else {
        call_args[1] = out_val_ptr;
        call_args[2] = out_err_ptr;
        call_argc = 3;
    }
    LLVMValueRef ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn,
                                     call_args, call_argc, "far_result_ok");

    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "far_result_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "far_result.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "far_result.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "far_result.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef success_val = LLVMBuildLoad2(codegen->builder, val_llvm, out_val_ptr, "far_result_v");
    Type* value_type = result_type->data.error_union.value_type;
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, success_val, value_type);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, error_block);
    LLVMValueRef error_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_err_ptr, "far_result_e");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, error_str);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "far_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}

// Built-in function implementations
// codegen_generate_stdlib_call lowers a stdlib package call (e.g.
// os.Exit, math.Sqrt) to a direct LLVM call against a pre-declared
// runtime function. unused_extra exists so future stub flags fit
// into the signature without a refactor; pass 0 for now.
//
// Behaviour notes:
//   - A TYPE_STRING argument is passed as TWO values, its pointer and its
//     length (goo_strings_contains, goo_os_getenv, ...). See issue #529.
//   - The return-type kind drives the LLVM result. Callers that want a
//     non-primitive return (e.g. a string-builder) need their own path.
static ValueInfo* codegen_generate_stdlib_call(CodeGenerator* codegen, TypeChecker* checker,
                                               ASTNode* expr, const char* runtime_symbol,
                                               TypeKind return_kind, int unused_extra) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    (void)unused_extra;
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    // Every arm names its runtime function with a literal; LLVM would read a
    // NULL name as a C string.
    GOO_ASSERT(runtime_symbol != NULL);

    CallExprNode* call = (CallExprNode*)expr;
    LLVMValueRef func = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!func) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    // Count + materialise args. A string argument takes TWO runtime
    // parameters, (pointer, length): the runtime must not find its end with
    // strlen, because a substring has no NUL byte after it (issue #529).
    size_t arg_count = 0;
    for (ASTNode* a = call->args; a; a = a->next) arg_count++;

    // Declared param types drive int→double coercion below: stdlib args
    // are unchecked by the type checker (type_function(NULL, 0, ret)),
    // so `math.Pow(2, 10)` would otherwise emit verifier-invalid IR.
    LLVMTypeRef fn_type = LLVMGlobalGetValueType(func);
    unsigned param_count = LLVMCountParamTypes(fn_type);
    LLVMTypeRef param_types[8] = {0};
    if (param_count > 8) param_count = 8;
    if (param_count) LLVMGetParamTypes(fn_type, param_types);

    // A string argument adds one value, so the vector holds up to 2x.
    LLVMValueRef* args = arg_count ? malloc(sizeof(LLVMValueRef) * arg_count * 2U) : NULL;
    size_t argc = 0;
    ASTNode* a = call->args;
    for (size_t i = 0; i < arg_count; i++, a = a->next) {
        ValueInfo* v = codegen_generate_expression(codegen, checker, a);
        if (!v) {
            free(args);
            codegen_error(codegen, expr->pos, "Failed to generate arg %zu for %s", i, runtime_symbol);
            return NULL;
        }
        // Selector/index args arrive as lvalues (field address) — load
        // the value before use, same as the Println arg loop does.
        if (v->is_lvalue && v->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, v->goo_type);
            if (at) {
                v->llvm_value = LLVMBuildLoad2(codegen->builder, at, v->llvm_value, "argval");
                v->is_lvalue = 0;
            }
        }
        LLVMValueRef val = v->llvm_value;
        if (v->goo_type && v->goo_type->kind == TYPE_STRING) {
            LLVMValueRef str_len = NULL;
            codegen_string_parts(codegen, val, &val, &str_len);
            args[argc++] = val;
            args[argc++] = str_len;
            value_info_free(v);
            continue;
        }
        const size_t pi = argc;  // the runtime parameter this value fills
        if (pi < param_count &&
            LLVMGetTypeKind(param_types[pi]) == LLVMDoubleTypeKind &&
            LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMIntegerTypeKind) {
            val = LLVMBuildSIToFP(codegen->builder, val, param_types[pi], "sitofp");
        }
        // Coerce an integer arg to the runtime param's width. Now that untyped
        // literals default to i64, a literal like the offset in
        // os.ReadByte(path, 0) must narrow to a runtime fn's i32 param (and a
        // narrow value widens with the arg's signedness).
        else if (pi < param_count &&
                 LLVMGetTypeKind(param_types[pi]) == LLVMIntegerTypeKind &&
                 LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMIntegerTypeKind) {
            unsigned pw = LLVMGetIntTypeWidth(param_types[pi]);
            unsigned vw = LLVMGetIntTypeWidth(LLVMTypeOf(val));
            if (vw > pw) {
                val = LLVMBuildTrunc(codegen->builder, val, param_types[pi], "arg_trunc");
            } else if (vw < pw) {
                val = (v->goo_type && !type_is_signed(v->goo_type))
                    ? LLVMBuildZExt(codegen->builder, val, param_types[pi], "arg_zext")
                    : LLVMBuildSExt(codegen->builder, val, param_types[pi], "arg_sext");
            }
        }
        args[argc++] = val;
        value_info_free(v);
    }

    LLVMValueRef result = LLVMBuildCall2(codegen->builder,
                                         LLVMGlobalGetValueType(func),
                                         func, args, (unsigned)argc,
                                         return_kind == TYPE_VOID ? "" : "stdlib_ret");
    free(args);

    // Bool-returning shims (e.g. goo_strings_contains) return an i32 0/1 from
    // the C runtime, but TYPE_BOOL is i1 — so the raw result can't drive a
    // branch (`if strings.Contains(...)` emitted `br i32`). Coerce to i1.
    if (return_kind == TYPE_BOOL &&
        LLVMGetTypeKind(LLVMTypeOf(result)) == LLVMIntegerTypeKind &&
        LLVMGetIntTypeWidth(LLVMTypeOf(result)) != 1) {
        LLVMValueRef zero = LLVMConstInt(LLVMTypeOf(result), 0, 0);
        result = LLVMBuildICmp(codegen->builder, LLVMIntNE, result, zero, "shim_bool_i1");
    }

    // Non-builtin returns (e.g. []string from strings.Split) can't be
    // expressed as a TypeKind — carry the type checker's resolved call
    // type instead. Builtin returns keep the explicit kind so codegen
    // doesn't depend on the checker having run a specific path.
    Type* ret_type = (return_kind == TYPE_SLICE && expr->node_type)
        ? expr->node_type
        : type_checker_get_builtin(checker, return_kind);
    return value_info_new(NULL, result, ret_type);
#endif
}

#if LLVM_AVAILABLE
// codegen_emit_fmt_value: recursive fmt.Println value formatter (struct /
// pointer-to-struct formatting task). Emits the no-newline print call(s) for
// ONE already-loaded value `val` of goo type `ty`. Moved verbatim from the
// Println arg loop's inline per-kind dispatch (string/int/uint/bool/float/
// error/interface — byte-identical behavior), plus two new recursive cases:
//
//   - TYPE_STRUCT: "{" field0 " " field1 ... "}" (Go-style struct format),
//     each field value extracted with LLVMBuildExtractValue and recursed on.
//   - TYPE_POINTER to TYPE_STRUCT: a nil check (icmp eq null, branch to a
//     nil/nonnil block, both joining a cont block — no phi needed, this is
//     print side effects only) — nil prints "<nil>", non-nil prints "&" then
//     loads the struct and recurses on the pointee at depth+1.
//   - TYPE_SLICE (P3.8): "[" e0 " " e1 ... "]", an IR loop over the
//     RUNTIME-dynamic length extracted from the {ptr,len,cap} aggregate,
//     each element GEP'd and recursed on at depth+1.
//   - TYPE_ARRAY (P3.8): same "[...]" shape as TYPE_SLICE, but unrolled
//     like the struct arm (compile-time-known length, no address needed).
//
// `depth` starts at 0 for a top-level Println argument. A depth past FMT_MAX_DEPTH prints
// "..." and stops WITHOUT recursing further: this formatter recurses over
// TYPES at codegen time (there is no runtime value to bottom out on, only
// the static type shape), so a self-referential struct
// (`type Node struct { v int; next *Node }`) would otherwise send the
// compiler into unbounded recursion emitting IR forever — this cap is
// required for the compiler to terminate on such a type, not merely a
// nicety for deeply-nested output.
//
// Pointer-to-non-struct (e.g. *int), maps, and functions stay out of scope
// (existing clean codegen_error) — Go prints raw addresses for those, which
// is non-deterministic and not needed here.
//
// Returns 1 on success, 0 after emitting a source-located codegen_error.

// The precision a float is printed at: 32 for float32 (widened to double at the
// call), else 64. goo_format_float uses it to pick the shortest text that reads
// back as the same value at that precision.
static LLVMValueRef fmt_float_bits(CodeGenerator* codegen, TypeKind kind) {
    return LLVMConstInt(LLVMInt32TypeInContext(codegen->context),
                        kind == TYPE_FLOAT32 ? 32 : 64, 0);
}

static int codegen_emit_fmt_value(CodeGenerator* codegen, TypeChecker* checker,
                                   LLVMValueRef val, Type* declared, int depth, Position pos,
                                   int stringer_ok) {
    // An element of a `[]T` in a generic function has the type of the instance.
    Type* ty = codegen_instance_type(codegen, declared);
    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, pos, "goo_print function not found in module");
        return 0;
    }

    // A value with `String() string` prints through that method (Go's
    // Stringer rule). A caller passes stringer_ok = 0 for an unexported struct
    // field, where Go cannot call the method, and for a pointer's pointee.
    if (stringer_ok) {
        LLVMValueRef disp = codegen_stringer_string(codegen, checker, val, ty, pos);
        if (disp) {
            LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
            if (!str_fn) {
                codegen_error(codegen, pos, "goo_print_string not found in module");
                return 0;
            }
            LLVMValueRef sargs[] = { disp };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(str_fn),
                           str_fn, sargs, 1, "");
            return 1;
        }
    }

    // Recursion cap (REQUIRED, see doc comment above): a self-referential
    // struct type recurses over TYPES at codegen time, not over a bounded
    // runtime value, so without this the compiler itself would never
    // terminate on `type Node struct { next *Node }`.
    if (depth > FMT_MAX_DEPTH) {
        LLVMValueRef dots = LLVMBuildGlobalStringPtr(codegen->builder, "...", "fmt_depth_cap");
        LLVMValueRef dargs[] = { dots };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, dargs, 1, "");
        return 1;
    }

    TypeKind kind = (ty ? ty->kind : TYPE_VOID);

    // error (Phase 6 Task 4): tagged nullable, not one of fmt's primitive
    // kinds, so it must be special-cased before the kind switch below (it
    // would otherwise fall into the "unsupported argument type" error).
    // Print "<nil>" when null, else the boxed message — same nil-guard/
    // extract/goo_error_message shape as .Error() (Task 3, ~line 495).
    if (type_is_error(ty)) {
        LLVMValueRef to_print = codegen_error_display_string(codegen, val, pos);
        if (!to_print) return 0;

        LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
        if (!str_fn) {
            codegen_error(codegen, pos, "goo_print_string not found in module");
            return 0;
        }
        LLVMValueRef pargs[] = { to_print };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(str_fn),
                      str_fn, pargs, 1, "");
    } else if (kind == TYPE_STRING) {
        // Pass the whole goo_string struct to the length-aware printer.
        // Extracting just the data ptr and calling goo_print (strlen) is
        // wrong for a substring (F5): a shared-buffer slice like
        // "hello"[1:3] has no '\0' after "el", so strlen would read past
        // the logical length. goo_print_string honours the length field.
        LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
        if (!str_fn) {
            codegen_error(codegen, pos, "goo_print_string not found in module");
            return 0;
        }
        LLVMValueRef args[] = { val };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(str_fn),
                      str_fn, args, 1, "");
    } else if (kind == TYPE_INT8 || kind == TYPE_INT16 || kind == TYPE_INT32 || kind == TYPE_INT64) {
        LLVMValueRef int_fn = LLVMGetNamedFunction(codegen->module, "goo_print_int");
        LLVMValueRef widened = LLVMBuildSExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "sext");
        LLVMValueRef args[] = { widened };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(int_fn),
                      int_fn, args, 1, "");
    } else if (kind == TYPE_UINT8 || kind == TYPE_UINT16 || kind == TYPE_UINT32 || kind == TYPE_UINT64) {
        // Unsigned: zero-extend (not sign-extend) to u64 and use the unsigned
        // printer so large values print correctly (uint64 above INT64_MAX
        // would show negative through goo_print_int).
        LLVMValueRef uint_fn = LLVMGetNamedFunction(codegen->module, "goo_print_uint");
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "zext");
        LLVMValueRef args[] = { widened };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(uint_fn),
                      uint_fn, args, 1, "");
    } else if (kind == TYPE_BOOL) {
        LLVMValueRef bool_fn = LLVMGetNamedFunction(codegen->module, "goo_print_bool");
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt32TypeInContext(codegen->context), "zext");
        LLVMValueRef args[] = { widened };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bool_fn),
                      bool_fn, args, 1, "");
    } else if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
        LLVMValueRef float_fn = LLVMGetNamedFunction(codegen->module, "goo_print_float");
        LLVMValueRef widened = (kind == TYPE_FLOAT32)
            ? LLVMBuildFPExt(codegen->builder, val,
                             LLVMDoubleTypeInContext(codegen->context), "fpext")
            : val;
        LLVMValueRef args[] = { widened, fmt_float_bits(codegen, kind) };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(float_fn),
                      float_fn, args, 2, "");
    } else if (kind == TYPE_INTERFACE) {
        // Print an interface value by its dynamic type: {vtable,data} ->
        // goo_iface_format (runtime helper: nil vtable -> "<nil>", else
        // vtable[0]=desc, desc.fmt_fn(data)) -> goo_print_string.
        LLVMValueRef ival = val;   // {ptr vtable, ptr data}
        LLVMValueRef vtab = LLVMBuildExtractValue(codegen->builder, ival, 0, "ifvt");
        LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, ival, 1, "ifdata");

        LLVMValueRef fmtcall = LLVMGetNamedFunction(codegen->module, "goo_iface_format");
        if (!fmtcall) {
            codegen_error(codegen, pos, "goo_iface_format not found");
            return 0;
        }
        LLVMValueRef fargs[] = { vtab, data };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fmtcall),
                                        fmtcall, fargs, 2, "ifstr");

        LLVMValueRef str_fn = LLVMGetNamedFunction(codegen->module, "goo_print_string");
        if (!str_fn) {
            codegen_error(codegen, pos, "goo_print_string not found in module");
            return 0;
        }
        LLVMValueRef pargs[] = { s };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(str_fn), str_fn, pargs, 1, "");
    } else if (kind == TYPE_STRUCT) {
        // "{" field0 " " field1 ... "}" — Go-style struct formatting.
        LLVMValueRef brace_open = LLVMBuildGlobalStringPtr(codegen->builder, "{", "fmt_struct_open");
        LLVMValueRef oargs[] = { brace_open };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, oargs, 1, "");

        size_t fcount = ty->data.struct_type.field_count;
        StructField* fields = ty->data.struct_type.fields;
        for (size_t i = 0; i < fcount; i++) {
            if (i > 0) {
                LLVMValueRef sp = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_struct_sp");
                LLVMValueRef spargs[] = { sp };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                              print_func, spargs, 1, "");
            }
            LLVMValueRef fv = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "fmt_struct_field");
            if (!codegen_emit_fmt_value(codegen, checker, fv, fields[i].type, depth + 1, pos,
                                              fmt_field_exported(fields[i].name))) {
                return 0;
            }
        }

        LLVMValueRef brace_close = LLVMBuildGlobalStringPtr(codegen->builder, "}", "fmt_struct_close");
        LLVMValueRef cargs[] = { brace_close };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, cargs, 1, "");
    } else if (kind == TYPE_POINTER && ty->data.pointer.pointee_type &&
               ty->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        // Pointer-to-struct: nil check -> "<nil>", else "&" + the pointee
        // struct's own formatting (no phi — both arms just emit print side
        // effects and fall through to a shared continuation block).
        LLVMValueRef null_ptr = LLVMConstNull(LLVMTypeOf(val));
        LLVMValueRef is_null = LLVMBuildICmp(codegen->builder, LLVMIntEQ, val, null_ptr, "fmt_ptr_isnull");
        LLVMBasicBlockRef nil_bb    = codegen_create_block(codegen, "fmt.nil");
        LLVMBasicBlockRef nonnil_bb = codegen_create_block(codegen, "fmt.nonnil");
        LLVMBasicBlockRef cont_bb   = codegen_create_block(codegen, "fmt.cont");
        LLVMBuildCondBr(codegen->builder, is_null, nil_bb, nonnil_bb);

        codegen_set_insert_point(codegen, nil_bb);
        LLVMValueRef nil_str = LLVMBuildGlobalStringPtr(codegen->builder, "<nil>", "fmt_ptr_nilstr");
        LLVMValueRef nargs[] = { nil_str };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, nargs, 1, "");
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, nonnil_bb);
        LLVMValueRef amp = LLVMBuildGlobalStringPtr(codegen->builder, "&", "fmt_ptr_amp");
        LLVMValueRef aargs[] = { amp };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, aargs, 1, "");

        Type* pointee = ty->data.pointer.pointee_type;
        LLVMTypeRef struct_llvm = codegen_type_to_llvm(codegen, pointee);
        if (!struct_llvm) {
            codegen_error(codegen, pos, "fmt.Println: cannot lower pointee struct type");
            return 0;
        }
        LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, struct_llvm, val, "fmt_ptr_load");
        if (!codegen_emit_fmt_value(codegen, checker, loaded, pointee, depth + 1, pos, 0)) {
            return 0;
        }
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, cont_bb);
    } else if (kind == TYPE_SLICE) {
        // "[" e0 " " e1 ... "]" — Go's %v slice shape. Length is a RUNTIME
        // value (extracted from the {ptr,len,cap} aggregate), unlike a
        // struct's compile-time field count, so — unlike the struct/array
        // arms — this needs a real IR loop (cond/body/post blocks) rather
        // than an unrolled C loop. []byte recurses into the TYPE_UINT8 arm
        // above and so prints as NUMBERS ("[104 105]"), matching Go's %v
        // (only %s strings a []byte) — no special-casing needed here.
        LLVMValueRef bracket_open = LLVMBuildGlobalStringPtr(codegen->builder, "[", "fmt_slice_open");
        LLVMValueRef boargs[] = { bracket_open };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, boargs, 1, "");

        Type* elem_type = ty->data.slice.element_type;
        LLVMTypeRef llvm_elem = elem_type ? codegen_type_to_llvm(codegen, elem_type) : NULL;
        if (!llvm_elem) {
            codegen_error(codegen, pos, "fmt.Println: cannot lower slice element type");
            return 0;
        }
        LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, val, 0, "fmt_slice_data");
        LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, val, 1, "fmt_slice_len");

        LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
        LLVMValueRef idx_alloca = codegen_create_entry_alloca(codegen, i32, "fmt_slice_i");
        LLVMBuildStore(codegen->builder, LLVMConstInt(i32, 0, 0), idx_alloca);

        LLVMBasicBlockRef cond_bb = codegen_create_block(codegen, "fmt.slice.cond");
        LLVMBasicBlockRef body_bb = codegen_create_block(codegen, "fmt.slice.body");
        LLVMBasicBlockRef post_bb = codegen_create_block(codegen, "fmt.slice.post");
        LLVMBasicBlockRef exit_bb = codegen_create_block(codegen, "fmt.slice.exit");
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, cond_bb);
        LLVMValueRef i_loaded = LLVMBuildLoad2(codegen->builder, i32, idx_alloca, "fmt_slice_i_ld");
        LLVMValueRef i64w = LLVMBuildSExt(codegen->builder, i_loaded,
                                          LLVMInt64TypeInContext(codegen->context), "fmt_slice_i64");
        LLVMValueRef loop_cond = LLVMBuildICmp(codegen->builder, LLVMIntSLT, i64w, len64, "fmt_slice_cond");
        LLVMBuildCondBr(codegen->builder, loop_cond, body_bb, exit_bb);

        codegen_set_insert_point(codegen, body_bb);
        // Separator: a runtime SELECT between "" (first element) and " "
        // (all others) rather than a branch on i==0 — just a choice of
        // which literal to print, so it doesn't need its own block.
        LLVMValueRef is_first = LLVMBuildICmp(codegen->builder, LLVMIntEQ, i_loaded,
                                              LLVMConstInt(i32, 0, 0), "fmt_slice_first");
        LLVMValueRef sep_space = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_slice_sp");
        LLVMValueRef sep_empty = LLVMBuildGlobalStringPtr(codegen->builder, "", "fmt_slice_nosp");
        LLVMValueRef sep = LLVMBuildSelect(codegen->builder, is_first, sep_empty, sep_space, "fmt_slice_sep");
        LLVMValueRef separgs[] = { sep };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, separgs, 1, "");

        LLVMValueRef indices[] = { i_loaded };
        LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, llvm_elem, data_ptr, indices, 1, "fmt_slice_elem_ptr");
        LLVMValueRef elem_val = LLVMBuildLoad2(codegen->builder, llvm_elem, elem_ptr, "fmt_slice_elem");
        if (!codegen_emit_fmt_value(codegen, checker, elem_val, elem_type, depth + 1, pos, 1)) {
            return 0;
        }
        LLVMBuildBr(codegen->builder, post_bb);

        codegen_set_insert_point(codegen, post_bb);
        LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_loaded, LLVMConstInt(i32, 1, 0), "fmt_slice_inc");
        LLVMBuildStore(codegen->builder, i_next, idx_alloca);
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, exit_bb);
        LLVMValueRef bracket_close = LLVMBuildGlobalStringPtr(codegen->builder, "]", "fmt_slice_close");
        LLVMValueRef bcargs[] = { bracket_close };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, bcargs, 1, "");
    } else if (kind == TYPE_ARRAY) {
        // Static length (known at compile time): unrolled exactly like the
        // struct arm above rather than an IR loop. `val` here is already a
        // loaded raw [N x T] LLVM aggregate value — every call site
        // auto-loads an lvalue before reaching this helper (see e.g.
        // Println's arg-load block) — not an address, so extractvalue at
        // each constant index is both simpler and correct (LLVM arrays
        // support extractvalue the same as structs).
        LLVMValueRef bracket_open = LLVMBuildGlobalStringPtr(codegen->builder, "[", "fmt_array_open");
        LLVMValueRef boargs[] = { bracket_open };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, boargs, 1, "");

        size_t n = ty->data.array.length;
        Type* elem_type = ty->data.array.element_type;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) {
                LLVMValueRef sp = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_array_sp");
                LLVMValueRef spargs[] = { sp };
                LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                              print_func, spargs, 1, "");
            }
            LLVMValueRef ev = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "fmt_array_elem");
            if (!codegen_emit_fmt_value(codegen, checker, ev, elem_type, depth + 1, pos, 1)) {
                return 0;
            }
        }

        LLVMValueRef bracket_close = LLVMBuildGlobalStringPtr(codegen->builder, "]", "fmt_array_close");
        LLVMValueRef bcargs[] = { bracket_close };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                      print_func, bcargs, 1, "");
    } else {
        // P0-3: an unsupported argument type is a clean source-located
        // codegen error, not a type-mismatched goo_print call that only
        // surfaces (as invalid IR) at the LLVM verifier.
        codegen_error(codegen, pos,
                      "fmt.Println: unsupported argument type (only string, integer, "
                      "bool, float, struct, pointer-to-struct, slice, and array "
                      "are supported in v1)");
        return 0;
    }

    return 1;
}

// fmt_sprintf_lit: build a literal goo_string_t {data, len} from a C string
// constant. Used by codegen_build_fmt_value_string for the punctuation it
// concatenates around struct/pointer values ("{", "}", "&", " ", "<nil>",
// "..."). Mirrors the literal-chunk construction fmt_emit_segments does for
// each literal format-string chunk (~line 2589-2598 below).
static LLVMValueRef fmt_sprintf_lit(CodeGenerator* codegen, LLVMTypeRef string_llvm, const char* s) {
    LLVMValueRef ptr = LLVMBuildGlobalStringPtr(codegen->builder, s, "sp_lit");
    LLVMValueRef len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context), strlen(s), 0);
    LLVMValueRef str = LLVMGetUndef(string_llvm);
    str = LLVMBuildInsertValue(codegen->builder, str, ptr, 0, "sp_lit_ptr");
    str = LLVMBuildInsertValue(codegen->builder, str, len, 1, "sp_lit_len");
    return str;
}

// codegen_build_fmt_value_string: fmt.Sprintf %v value formatter (struct /
// pointer-to-struct formatting task). String-building counterpart to
// codegen_emit_fmt_value directly above: identical recursive per-kind
// dispatch (error/string/int/uint/bool/float/interface/struct/pointer-to-
// struct) and the same depth>6 termination cap (required for the same
// reason — a self-referential struct type recurses over TYPES at codegen
// time, not a bounded runtime value, so without the cap the compiler itself
// would never terminate on `type Node struct { next *Node }`). The
// difference: instead of calling goo_print for side effects, each case
// concatenates its piece onto a goo_string accumulator via
// goo_string_concat and returns the new accumulator.
//
// This is also why pointer-to-struct needs a phi where codegen_emit_fmt_value
// didn't: printing has no data dependency between the nil/non-nil arms (both
// just emit side-effecting print calls and fall through to a shared
// continuation block), but building a STRING value does — the result differs
// per arm, so the cont block must phi the two arms' produced accumulators.
//
// Returns the new accumulator goo_string, or NULL after emitting a
// source-located codegen_error.
static LLVMValueRef codegen_build_fmt_value_string(CodeGenerator* codegen, TypeChecker* checker,
                                                    LLVMValueRef acc, LLVMValueRef val,
                                                    Type* declared, int depth, Position pos,
                                                    int stringer_ok) {
    Type* ty = codegen_instance_type(codegen, declared);
    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) {
        codegen_error(codegen, pos, "goo_string_concat function not found in module");
        return NULL;
    }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    // Recursion cap (REQUIRED, see codegen_emit_fmt_value's doc comment
    // above for why): mirrors that cap exactly so Sprintf agrees with
    // Println/Printf on where a deeply-nested/self-referential type gets
    // truncated.
    if (depth > FMT_MAX_DEPTH) {
        LLVMValueRef dots = fmt_sprintf_lit(codegen, string_llvm, "...");
        LLVMValueRef cargs[] = { acc, dots };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    }

    TypeKind kind = (ty ? ty->kind : TYPE_VOID);

    // Stringer rule (see codegen_emit_fmt_value for stringer_ok).
    if (stringer_ok) {
        LLVMValueRef sdisp = codegen_stringer_string(codegen, checker, val, ty, pos);
        if (sdisp) {
            LLVMValueRef sargs[] = { acc, sdisp };
            return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                  concat_fn, sargs, 2, "sp_acc");
        }
    }

    if (type_is_error(ty)) {
        LLVMValueRef disp = codegen_error_display_string(codegen, val, pos);
        if (!disp) return NULL;
        LLVMValueRef cargs[] = { acc, disp };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_STRING) {
        LLVMValueRef cargs[] = { acc, val };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_INT8 || kind == TYPE_INT16 || kind == TYPE_INT32 || kind == TYPE_INT64) {
        LLVMValueRef int_fn = LLVMGetNamedFunction(codegen->module, "goo_int_to_string");
        if (!int_fn) { codegen_error(codegen, pos, "goo_int_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildSExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "sext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(int_fn),
                                        int_fn, sargs, 1, "sp_int");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_UINT8 || kind == TYPE_UINT16 || kind == TYPE_UINT32 || kind == TYPE_UINT64) {
        LLVMValueRef uint_fn = LLVMGetNamedFunction(codegen->module, "goo_uint_to_string");
        if (!uint_fn) { codegen_error(codegen, pos, "goo_uint_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt64TypeInContext(codegen->context), "zext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(uint_fn),
                                        uint_fn, sargs, 1, "sp_uint");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_BOOL) {
        LLVMValueRef bool_fn = LLVMGetNamedFunction(codegen->module, "goo_bool_to_string");
        if (!bool_fn) { codegen_error(codegen, pos, "goo_bool_to_string not found in module"); return NULL; }
        LLVMValueRef widened = LLVMBuildZExt(codegen->builder, val,
                                             LLVMInt32TypeInContext(codegen->context), "zext");
        LLVMValueRef sargs[] = { widened };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(bool_fn),
                                        bool_fn, sargs, 1, "sp_bool");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
        LLVMValueRef float_fn = LLVMGetNamedFunction(codegen->module, "goo_float_to_string");
        if (!float_fn) { codegen_error(codegen, pos, "goo_float_to_string not found in module"); return NULL; }
        LLVMValueRef widened = (kind == TYPE_FLOAT32)
            ? LLVMBuildFPExt(codegen->builder, val,
                             LLVMDoubleTypeInContext(codegen->context), "fpext")
            : val;
        LLVMValueRef sargs[] = { widened, fmt_float_bits(codegen, kind) };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(float_fn),
                                        float_fn, sargs, 2, "sp_float");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_INTERFACE) {
        LLVMValueRef vtab = LLVMBuildExtractValue(codegen->builder, val, 0, "ifvt");
        LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, val, 1, "ifdata");
        LLVMValueRef fmtcall = LLVMGetNamedFunction(codegen->module, "goo_iface_format");
        if (!fmtcall) { codegen_error(codegen, pos, "goo_iface_format not found"); return NULL; }
        LLVMValueRef fargs[] = { vtab, data };
        LLVMValueRef s = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fmtcall),
                                        fmtcall, fargs, 2, "ifstr");
        LLVMValueRef cargs[] = { acc, s };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs, 2, "sp_acc");
    } else if (kind == TYPE_STRUCT) {
        // "{" field0 " " field1 ... "}" — Go-style struct formatting,
        // threaded through the accumulator (same shape as
        // codegen_emit_fmt_value's TYPE_STRUCT case, but concatenating
        // instead of printing).
        LLVMValueRef brace_open = fmt_sprintf_lit(codegen, string_llvm, "{");
        LLVMValueRef oargs[] = { acc, brace_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, oargs, 2, "sp_acc");

        size_t fcount = ty->data.struct_type.field_count;
        StructField* fields = ty->data.struct_type.fields;
        for (size_t i = 0; i < fcount; i++) {
            if (i > 0) {
                LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
                LLVMValueRef spargs[] = { acc, sp };
                acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, spargs, 2, "sp_acc");
            }
            LLVMValueRef fv = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "fmt_struct_field");
            acc = codegen_build_fmt_value_string(codegen, checker, acc, fv, fields[i].type, depth + 1, pos,
                                              fmt_field_exported(fields[i].name));
            if (!acc) return NULL;
        }

        LLVMValueRef brace_close = fmt_sprintf_lit(codegen, string_llvm, "}");
        LLVMValueRef cargs2[] = { acc, brace_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs2, 2, "sp_acc");
    } else if (kind == TYPE_POINTER && ty->data.pointer.pointee_type &&
               ty->data.pointer.pointee_type->kind == TYPE_STRUCT) {
        // Pointer-to-struct: nil check -> "<nil>", else "&" + the pointee
        // struct's own formatting. Unlike codegen_emit_fmt_value's twin
        // case, the two arms here produce DIFFERENT VALUES (not just side
        // effects), so the cont block needs a phi over the two arms'
        // accumulators.
        LLVMValueRef null_ptr = LLVMConstNull(LLVMTypeOf(val));
        LLVMValueRef is_null = LLVMBuildICmp(codegen->builder, LLVMIntEQ, val, null_ptr, "fmt_ptr_isnull");
        LLVMBasicBlockRef nil_bb    = codegen_create_block(codegen, "spfmt.nil");
        LLVMBasicBlockRef nonnil_bb = codegen_create_block(codegen, "spfmt.nonnil");
        LLVMBasicBlockRef cont_bb   = codegen_create_block(codegen, "spfmt.cont");
        LLVMBuildCondBr(codegen->builder, is_null, nil_bb, nonnil_bb);

        codegen_set_insert_point(codegen, nil_bb);
        LLVMValueRef nil_lit = fmt_sprintf_lit(codegen, string_llvm, "<nil>");
        LLVMValueRef nargs[] = { acc, nil_lit };
        LLVMValueRef acc_nil = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                              concat_fn, nargs, 2, "sp_acc_nil");
        // Capture the block we're actually leaving from — flushing the
        // chunk above can't branch, so this is still nil_bb here, but we
        // capture it the same way as the non-nil arm below for symmetry
        // and so a future edit that adds control flow to this arm can't
        // silently invalidate the phi's incoming block.
        LLVMBasicBlockRef nil_end = LLVMGetInsertBlock(codegen->builder);
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, nonnil_bb);
        LLVMValueRef amp_lit = fmt_sprintf_lit(codegen, string_llvm, "&");
        LLVMValueRef aargs[] = { acc, amp_lit };
        LLVMValueRef acc1 = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                           concat_fn, aargs, 2, "sp_acc_amp");

        Type* pointee = ty->data.pointer.pointee_type;
        LLVMTypeRef struct_llvm = codegen_type_to_llvm(codegen, pointee);
        if (!struct_llvm) {
            codegen_error(codegen, pos, "fmt.Sprintf: cannot lower pointee struct type");
            return NULL;
        }
        LLVMValueRef loaded = LLVMBuildLoad2(codegen->builder, struct_llvm, val, "fmt_ptr_load");
        LLVMValueRef acc_nn = codegen_build_fmt_value_string(codegen, checker, acc1, loaded,
                                                              pointee, depth + 1, pos, 0);
        if (!acc_nn) return NULL;
        // Captured AFTER the recursive call, NOT nonnil_bb: recursing into
        // a nested struct/pointer field can itself append basic blocks
        // (e.g. a nested pointer field runs this same nil-check), so the
        // block the builder is actually in now is the true predecessor for
        // the phi below — using nonnil_bb here would build a phi with a
        // stale/wrong incoming block and fail the LLVM verifier.
        LLVMBasicBlockRef nn_end = LLVMGetInsertBlock(codegen->builder);
        LLVMBuildBr(codegen->builder, cont_bb);

        codegen_set_insert_point(codegen, cont_bb);
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, string_llvm, "sp_ptr_phi");
        LLVMValueRef incoming_vals[]   = { acc_nil, acc_nn };
        LLVMBasicBlockRef incoming_blocks[] = { nil_end, nn_end };
        LLVMAddIncoming(phi, incoming_vals, incoming_blocks, 2);
        return phi;
    } else if (kind == TYPE_SLICE) {
        // Same shape as codegen_emit_fmt_value's TYPE_SLICE arm (dynamic
        // runtime length -> a real IR loop, not the struct arm's unrolled
        // C loop), but threading a STRING ACCUMULATOR instead of printing.
        // The accumulator is carried through the loop via an alloca +
        // load/store (matching this file's index-variable convention,
        // e.g. the range loop's idx_alloca) rather than a loop-carried
        // phi: the recursive call below can itself open new basic blocks
        // (a nested slice/struct/pointer element), which would leave a
        // phi's incoming-block bookkeeping stale — exactly the failure
        // mode the pointer-to-struct arm's nn_end comment above warns
        // about. A store-then-branch from "wherever the recursive call
        // left the builder" sidesteps that class of bug entirely.
        LLVMValueRef bracket_open = fmt_sprintf_lit(codegen, string_llvm, "[");
        LLVMValueRef boargs[] = { acc, bracket_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, boargs, 2, "sp_acc");

        Type* elem_type = ty->data.slice.element_type;
        LLVMTypeRef llvm_elem = elem_type ? codegen_type_to_llvm(codegen, elem_type) : NULL;
        if (!llvm_elem) {
            codegen_error(codegen, pos, "fmt.Sprintf: cannot lower slice element type");
            return NULL;
        }
        LLVMValueRef data_ptr = LLVMBuildExtractValue(codegen->builder, val, 0, "sp_slice_data");
        LLVMValueRef len64 = LLVMBuildExtractValue(codegen->builder, val, 1, "sp_slice_len");

        LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
        LLVMValueRef idx_alloca = codegen_create_entry_alloca(codegen, i32, "sp_slice_i");
        LLVMBuildStore(codegen->builder, LLVMConstInt(i32, 0, 0), idx_alloca);
        LLVMValueRef acc_alloca = codegen_create_entry_alloca(codegen, string_llvm, "sp_slice_acc");
        LLVMBuildStore(codegen->builder, acc, acc_alloca);

        LLVMBasicBlockRef cond_bb = codegen_create_block(codegen, "spfmt.slice.cond");
        LLVMBasicBlockRef body_bb = codegen_create_block(codegen, "spfmt.slice.body");
        LLVMBasicBlockRef post_bb = codegen_create_block(codegen, "spfmt.slice.post");
        LLVMBasicBlockRef exit_bb = codegen_create_block(codegen, "spfmt.slice.exit");
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, cond_bb);
        LLVMValueRef i_loaded = LLVMBuildLoad2(codegen->builder, i32, idx_alloca, "sp_slice_i_ld");
        LLVMValueRef i64w = LLVMBuildSExt(codegen->builder, i_loaded,
                                          LLVMInt64TypeInContext(codegen->context), "sp_slice_i64");
        LLVMValueRef loop_cond = LLVMBuildICmp(codegen->builder, LLVMIntSLT, i64w, len64, "sp_slice_cond");
        LLVMBuildCondBr(codegen->builder, loop_cond, body_bb, exit_bb);

        codegen_set_insert_point(codegen, body_bb);
        LLVMValueRef is_first = LLVMBuildICmp(codegen->builder, LLVMIntEQ, i_loaded,
                                              LLVMConstInt(i32, 0, 0), "sp_slice_first");
        LLVMValueRef sep_space = fmt_sprintf_lit(codegen, string_llvm, " ");
        LLVMValueRef sep_empty = fmt_sprintf_lit(codegen, string_llvm, "");
        LLVMValueRef sep = LLVMBuildSelect(codegen->builder, is_first, sep_empty, sep_space, "sp_slice_sep");
        LLVMValueRef cur = LLVMBuildLoad2(codegen->builder, string_llvm, acc_alloca, "sp_slice_acc_ld");
        LLVMValueRef separgs[] = { cur, sep };
        LLVMValueRef with_sep = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                               concat_fn, separgs, 2, "sp_slice_acc_sep");

        LLVMValueRef indices[] = { i_loaded };
        LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, llvm_elem, data_ptr, indices, 1, "sp_slice_elem_ptr");
        LLVMValueRef elem_val = LLVMBuildLoad2(codegen->builder, llvm_elem, elem_ptr, "sp_slice_elem");
        LLVMValueRef with_elem = codegen_build_fmt_value_string(codegen, checker, with_sep, elem_val,
                                                                 elem_type, depth + 1, pos, 1);
        if (!with_elem) return NULL;
        LLVMBuildStore(codegen->builder, with_elem, acc_alloca);
        LLVMBuildBr(codegen->builder, post_bb);

        codegen_set_insert_point(codegen, post_bb);
        LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_loaded, LLVMConstInt(i32, 1, 0), "sp_slice_inc");
        LLVMBuildStore(codegen->builder, i_next, idx_alloca);
        LLVMBuildBr(codegen->builder, cond_bb);

        codegen_set_insert_point(codegen, exit_bb);
        LLVMValueRef acc_final = LLVMBuildLoad2(codegen->builder, string_llvm, acc_alloca, "sp_slice_acc_final");
        LLVMValueRef bracket_close = fmt_sprintf_lit(codegen, string_llvm, "]");
        LLVMValueRef bcargs[] = { acc_final, bracket_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, bcargs, 2, "sp_acc");
    } else if (kind == TYPE_ARRAY) {
        // Static length: unrolled exactly like the struct arm above (same
        // reasoning as codegen_emit_fmt_value's TYPE_ARRAY arm — `val` is
        // already a loaded [N x T] aggregate, not an address).
        LLVMValueRef bracket_open = fmt_sprintf_lit(codegen, string_llvm, "[");
        LLVMValueRef boargs[] = { acc, bracket_open };
        acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                             concat_fn, boargs, 2, "sp_acc");

        size_t n = ty->data.array.length;
        Type* elem_type = ty->data.array.element_type;
        for (size_t i = 0; i < n; i++) {
            if (i > 0) {
                LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
                LLVMValueRef spargs[] = { acc, sp };
                acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, spargs, 2, "sp_acc");
            }
            LLVMValueRef ev = LLVMBuildExtractValue(codegen->builder, val, (unsigned)i, "sp_array_elem");
            acc = codegen_build_fmt_value_string(codegen, checker, acc, ev, elem_type, depth + 1, pos, 1);
            if (!acc) return NULL;
        }

        LLVMValueRef bracket_close = fmt_sprintf_lit(codegen, string_llvm, "]");
        LLVMValueRef cargs2[] = { acc, bracket_close };
        return LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn),
                              concat_fn, cargs2, 2, "sp_acc");
    } else {
        codegen_error(codegen, pos,
                      "fmt.Sprintf: %%v: unsupported argument type (only string, integer, "
                      "bool, float, struct, pointer-to-struct, slice, and array "
                      "are supported in v1)");
        return NULL;
    }
}

// Must accept what codegen_build_fmt_value_string (above) formats, in the same
// order of cases, and refuse what it gives an error for.
static bool fmt_supported(CodeGenerator* codegen, TypeChecker* checker, Type* ty, int depth,
                          bool stringer_ok) {
    Type* t = codegen_instance_type(codegen, ty);
    if (!t) {
        return false;
    }
    if ((depth > FMT_MAX_DEPTH) || type_is_error(t)) {
        return true;
    }
    if (stringer_ok && codegen_has_stringer(checker, t)) {
        return true;
    }
    switch (t->kind) {
        case TYPE_STRING:
        case TYPE_BOOL:
        case TYPE_INTERFACE:
            return true;
        case TYPE_SLICE:
            return fmt_supported(codegen, checker, t->data.slice.element_type, depth + 1, true);
        case TYPE_ARRAY:
            return fmt_supported(codegen, checker, t->data.array.element_type, depth + 1, true);
        case TYPE_POINTER: {
            Type* pointee = t->data.pointer.pointee_type;
            return pointee && (pointee->kind == TYPE_STRUCT) &&
                   fmt_supported(codegen, checker, pointee, depth + 1, false);
        }
        case TYPE_STRUCT: {
            bool supported = true;
            for (size_t i = 0; supported && (i < t->data.struct_type.field_count); i++) {
                const StructField* field = &t->data.struct_type.fields[i];
                supported = fmt_supported(codegen, checker, field->type, depth + 1,
                                          fmt_field_exported(field->name));
            }
            return supported;
        }
        default:
            return type_is_numeric(t);
    }
}

bool codegen_fmt_value_supported(CodeGenerator* codegen, TypeChecker* checker, Type* ty) {
    return fmt_supported(codegen, checker, ty, 0, true);
}

// codegen_fmt_value_to_string: public one-shot entry point onto
// codegen_build_fmt_value_string (above) for callers outside this file.
// Declared in codegen.h. Currently the only cross-file caller is the
// boxed-`any` %v formatter (codegen_get_or_emit_type_fmt, interface_codegen.c):
// rather than re-implementing the format of a struct, slice or array a second
// time for the boxed path, it loads the concrete value
// out of the interface's heap-boxed `data` and routes it through the EXACT
// SAME recursive struct/pointer-to-struct/slice/array %v machinery
// fmt.Sprintf's own %v verb already uses below (line ~4203) — byte-identical
// output to the unboxed concrete print of the same value follows for free,
// since it is the same code emitting it.
//
// Seeds an empty accumulator (mirrors every top-level call site's own
// `fmt_sprintf_lit(..., "")`-then-concat start, e.g. codegen_generate_
// sprintf_call below) and threads `val`/`ty` through unchanged. Returns the
// resulting goo_string, or NULL after codegen_build_fmt_value_string (or the
// TYPE_STRING lookup here) has already emitted a source-located codegen_error.
LLVMValueRef codegen_fmt_value_to_string(CodeGenerator* codegen, TypeChecker* checker,
                                         LLVMValueRef val, Type* ty, Position pos) {
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    if (!string_llvm) return NULL;
    LLVMValueRef acc0 = fmt_sprintf_lit(codegen, string_llvm, "");
    return codegen_build_fmt_value_string(codegen, checker, acc0, val, ty, 0, pos, 1);
}
#endif

ValueInfo* codegen_generate_println_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // Get the goo_println function from the module
    LLVMValueRef println_func = LLVMGetNamedFunction(codegen->module, "goo_println");
    if (!println_func) {
        codegen_error(codegen, expr->pos, "goo_println function not found in module");
        return NULL;
    }
    
    // Variadic Println (M10-variadic-println): walk the args list,
    // emit one print-no-newline call per arg, a single-space separator
    // between adjacent args, and a single trailing newline. Empty arg
    // list still emits one newline so `fmt.Println()` prints a blank
    // line — matches Go's behavior. Each arg is type-dispatched the
    // same way M9-fmt-println-int did the single-arg case; the
    // *_println_* runtime fns are replaced here with their no-newline
    // siblings (goo_print_int/bool/float/string).
    size_t arg_count = 0;
    for (ASTNode* a = call->args; a; a = a->next) arg_count++;

    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, expr->pos, "goo_print function not found in module");
        return NULL;
    }

    size_t idx = 0;
    for (ASTNode* a = call->args; a; a = a->next, idx++) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for Println");
            return NULL;
        }

        // Selector/index args arrive as lvalues (field address) — load
        // the value before width-dispatching, same as binary_expr does.
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "argval");
                arg_val->is_lvalue = 0;
            }
        }

        // Type-dispatched value formatting (scalar/string/bool/float/error/
        // interface, plus struct and pointer-to-struct) lives in the
        // recursive codegen_emit_fmt_value helper — depth 0 for a top-level
        // Println argument.
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                     arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        value_info_free(arg_val);

        // Space separator between adjacent args (matches Go's fmt.Println).
        if (idx + 1 < arg_count) {
            LLVMValueRef space = LLVMBuildGlobalStringPtr(codegen->builder, " ", "ps");
            LLVMValueRef args[] = { space };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                          print_func, args, 1, "");
        }
    }

    // Trailing newline. Single goo_println("") call covers both the
    // 0-arg case (just a blank line) and the post-args newline.
    {
        LLVMValueRef empty_str = LLVMBuildGlobalStringPtr(codegen->builder, "", "empty");
        LLVMValueRef args[] = { empty_str };
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(println_func),
                      println_func, args, 1, "");
    }
    
    // Return void value
    ValueInfo* result = xmalloc(sizeof(ValueInfo));
    result->name = NULL;
    result->llvm_value = NULL;
    result->goo_type = type_checker_get_builtin(checker, TYPE_VOID);
    result->is_lvalue = 0;
    result->is_moved = 0;
    result->is_initialized = 1;
    
    return result;
#endif
}

// fmt.Print: variadic, no trailing newline. Go's rule: a space is written
// between two adjacent operands iff NEITHER is a string. Each operand is
// formatted by the shared recursive helper codegen_emit_fmt_value (same as
// Println/Printf %v), so structs, pointers-to-struct, and every scalar kind
// format identically here.
ValueInfo* codegen_generate_fmt_print_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef print_func = LLVMGetNamedFunction(codegen->module, "goo_print");
    if (!print_func) {
        codegen_error(codegen, expr->pos, "goo_print function not found in module");
        return NULL;
    }

    int first = 1;
    int prev_is_string = 0;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Print");
            return NULL;
        }
        // Load through an lvalue (field/index selectors arrive as an address).
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at,
                                                     arg_val->llvm_value, "fmt_print_arg");
                arg_val->is_lvalue = 0;
            }
        }
        int is_string = arg_val->goo_type && arg_val->goo_type->kind == TYPE_STRING;
        // Separator: a space between two adjacent operands only when NEITHER is
        // a string (Go's fmt.Print rule — distinct from Println's always-space).
        if (!first && !prev_is_string && !is_string) {
            LLVMValueRef sp = LLVMBuildGlobalStringPtr(codegen->builder, " ", "fmt_print_sep");
            LLVMValueRef spargs[] = { sp };
            LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(print_func),
                          print_func, spargs, 1, "");
        }
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                    arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        prev_is_string = is_string;
        first = 0;
        value_info_free(arg_val);
    }
    // fmt.Print writes no trailing newline.
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}

ValueInfo* codegen_generate_print_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // Go's builtin `print`: variadic, NO separators between operands and NO
    // trailing newline (the builtin `println` — codegen_generate_println_call —
    // is the spaces+newline variant). Each operand is formatted by the shared
    // recursive helper codegen_emit_fmt_value, so scalars, structs, and
    // pointers-to-struct all work. The previous stub took only the first
    // argument and passed its raw value straight to goo_print (which takes a
    // char*), producing invalid IR for every non-char* argument — including a
    // plain string, whose value is a goo_string struct, not a char*.
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) {
            codegen_error(codegen, expr->pos, "Failed to generate argument for print");
            return NULL;
        }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at,
                                                     arg_val->llvm_value, "print_arg");
                arg_val->is_lvalue = 0;
            }
        }
        if (!codegen_emit_fmt_value(codegen, checker, arg_val->llvm_value,
                                    arg_val->goo_type, 0, a->pos, 1)) {
            value_info_free(arg_val);
            return NULL;
        }
        value_info_free(arg_val);
    }

    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}

#if LLVM_AVAILABLE
// Given a loaded `error` value {i1 has_value, i8* handle}, produce the goo_string
// to display: "<nil>" when nil, else goo_error_message(handle). Shared by
// fmt.Println's error case and the %v verb. Returns NULL (after emitting a
// codegen_error) if a required runtime symbol is missing.
static LLVMValueRef codegen_error_display_string(CodeGenerator* codegen, LLVMValueRef err_loaded, Position pos) {
    LLVMValueRef has_value = codegen_nullable_has_value(codegen, err_loaded);
    LLVMValueRef handle  = LLVMBuildExtractValue(codegen->builder, err_loaded, 1, "edisp.handle");
    LLVMValueRef msgfn = LLVMGetNamedFunction(codegen->module, "goo_error_message");
    if (!msgfn) { codegen_error(codegen, pos, "goo_error_message not found in module"); return NULL; }
    LLVMValueRef cargs[] = { handle };
    LLVMValueRef msg = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(msgfn), msgfn, cargs, 1, "edisp.msg");
    LLVMTypeRef str_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef nil_ptr = LLVMBuildGlobalStringPtr(codegen->builder, "<nil>", "edisp.nilstr");
    LLVMValueRef nil_str = LLVMGetUndef(str_llvm);
    nil_str = LLVMBuildInsertValue(codegen->builder, nil_str, nil_ptr, 0, "edisp.nil.data");
    nil_str = LLVMBuildInsertValue(codegen->builder, nil_str,
        LLVMConstInt(LLVMInt64TypeInContext(codegen->context), 5, 0), 1, "edisp.nil.len");
    return LLVMBuildSelect(codegen->builder, has_value, msg, nil_str, "edisp.result");
}
#endif

// fmt_emit_segments: shared format-string walker used by Printf (sprintf_mode=0)
// and Sprintf (sprintf_mode=1).  For Printf mode it emits
// goo_print/goo_print_string/goo_print_int/goo_print_bool/goo_print_float calls
// for each literal text chunk and format verb.  For Sprintf mode it accumulates
// a goo_string_t result via goo_string_concat and writes it to *out_str.
//
// Parameters:
//   c            — the active CodeGenerator
//   tc           — the active TypeChecker
//   fmt_str      — the already-escape-processed format string (from LiteralNode->value)
//   args         — the ASTNode list of verb arguments (format arg NOT included)
//   sprintf_mode — 0 for Printf, 1 for Sprintf
//   out_str      — (sprintf_mode=1 only) receives the built goo_string_t
//   wrap_out     — non-NULL only for fmt.Errorf; enables the %w verb and
//                  receives the wrapped error's handle (the cause) if seen
//   call_pos     — source position of the call site, used for non-arg error messages
//
// Returns 1 on success, 0 after codegen_error on any mismatch.
#if LLVM_AVAILABLE
static int fmt_emit_segments(CodeGenerator* c, TypeChecker* tc,
                              const char* fmt_str, ASTNode* args,
                              int sprintf_mode, LLVMValueRef* out_str,
                              LLVMValueRef* wrap_out,
                              Position call_pos) {

    // -- Printf-mode runtime functions --
    LLVMValueRef print_fn       = NULL;
    LLVMValueRef print_str_fn   = NULL;
    LLVMValueRef print_int_fn   = NULL;
    LLVMValueRef print_bool_fn  = NULL;
    LLVMValueRef print_float_fn = NULL;

    // -- Sprintf-mode runtime functions + accumulator --
    LLVMValueRef concat_fn       = NULL;
    LLVMValueRef int_to_str_fn   = NULL;
    LLVMValueRef float_to_str_fn = NULL;
    LLVMValueRef bool_to_str_fn  = NULL;
    LLVMTypeRef  string_llvm     = NULL;
    LLVMValueRef acc             = NULL;  // current accumulated goo_string_t

    if (!sprintf_mode) {
        // Collect needed runtime functions for Printf once up front.
        print_fn       = LLVMGetNamedFunction(c->module, "goo_print");
        print_str_fn   = LLVMGetNamedFunction(c->module, "goo_print_string");
        print_int_fn   = LLVMGetNamedFunction(c->module, "goo_print_int");
        print_bool_fn  = LLVMGetNamedFunction(c->module, "goo_print_bool");
        print_float_fn = LLVMGetNamedFunction(c->module, "goo_print_float");

        if (!print_fn || !print_str_fn || !print_int_fn ||
            !print_bool_fn || !print_float_fn) {
            codegen_error(c, call_pos,
                          "fmt.Printf: required runtime print functions not found in module");
            return 0;
        }
    } else {
        // Collect to_string helpers and concat for Sprintf.
        concat_fn       = LLVMGetNamedFunction(c->module, "goo_string_concat");
        int_to_str_fn   = LLVMGetNamedFunction(c->module, "goo_int_to_string");
        float_to_str_fn = LLVMGetNamedFunction(c->module, "goo_float_to_string");
        bool_to_str_fn  = LLVMGetNamedFunction(c->module, "goo_bool_to_string");

        if (!concat_fn || !int_to_str_fn || !float_to_str_fn || !bool_to_str_fn) {
            codegen_error(c, call_pos,
                          "fmt.Sprintf: required runtime to_string functions not found in module");
            return 0;
        }

        // Initialize accumulator to an empty goo_string_t { "", 0 }.
        string_llvm = codegen_get_basic_type(c, TYPE_STRING);
        LLVMValueRef empty_ptr = LLVMBuildGlobalStringPtr(c->builder, "", "sp_empty");
        LLVMValueRef zero64 = LLVMConstInt(LLVMInt64TypeInContext(c->context), 0, 0);
        acc = LLVMGetUndef(string_llvm);
        acc = LLVMBuildInsertValue(c->builder, acc, empty_ptr, 0, "sp_acc_ptr");
        acc = LLVMBuildInsertValue(c->builder, acc, zero64, 1, "sp_acc_len");
    }

    size_t fmt_len = strlen(fmt_str);
    // chunk accumulates consecutive literal (non-verb) characters.
    // Escapes are already processed by the lexer so this is pure byte-copy.
    char* chunk = malloc(fmt_len + 1);
    if (!chunk) {
        codegen_error(c, call_pos,
                      sprintf_mode ? "fmt.Sprintf: out of memory"
                                   : "fmt.Printf: out of memory");
        return 0;
    }
    size_t chunk_len = 0;

    ASTNode* arg_cursor = args;  // next verb argument to consume
    int ok = 1;

    for (size_t i = 0; i <= fmt_len && ok; i++) {
        char ch = (i < fmt_len) ? fmt_str[i] : '\0';

        // Accumulate non-verb characters into the current literal chunk.
        if (ch != '%' && ch != '\0') {
            chunk[chunk_len++] = ch;
            continue;
        }

        // Flush the current literal chunk (if any).
        if (chunk_len > 0) {
            chunk[chunk_len] = '\0';
            if (!sprintf_mode) {
                // Printf: emit goo_print(cstr)
                LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, chunk, "pf_chunk");
                LLVMValueRef pargs[] = { cstr };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_fn),
                               print_fn, pargs, 1, "");
            } else {
                // Sprintf: build a goo_string_t from the literal chunk and concat.
                LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, chunk, "sp_chunk");
                LLVMValueRef clen = LLVMConstInt(LLVMInt64TypeInContext(c->context),
                                                  chunk_len, 0);
                LLVMValueRef chunk_str = LLVMGetUndef(string_llvm);
                chunk_str = LLVMBuildInsertValue(c->builder, chunk_str, cstr, 0, "");
                chunk_str = LLVMBuildInsertValue(c->builder, chunk_str, clen, 1, "");
                LLVMValueRef cargs[] = { acc, chunk_str };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }
            chunk_len = 0;
        }

        if (ch == '\0') break;  // end of format string

        // ch == '%': consume the verb character.
        i++;
        if (i >= fmt_len) {
            codegen_error(c, call_pos,
                          sprintf_mode
                          ? "fmt.Sprintf: trailing '%%' with no verb at end of format string"
                          : "fmt.Printf: trailing '%%' with no verb at end of format string");
            ok = 0;
            break;
        }
        char verb = fmt_str[i];

        if (verb == '%') {
            // %% → emit a literal '%'.
            if (!sprintf_mode) {
                LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, "%", "pf_pct");
                LLVMValueRef pargs[] = { cstr };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_fn),
                               print_fn, pargs, 1, "");
            } else {
                LLVMValueRef cstr = LLVMBuildGlobalStringPtr(c->builder, "%", "sp_pct");
                LLVMValueRef one64 = LLVMConstInt(LLVMInt64TypeInContext(c->context), 1, 0);
                LLVMValueRef pct_str = LLVMGetUndef(string_llvm);
                pct_str = LLVMBuildInsertValue(c->builder, pct_str, cstr, 0, "");
                pct_str = LLVMBuildInsertValue(c->builder, pct_str, one64, 1, "");
                LLVMValueRef cargs[] = { acc, pct_str };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }
            continue;
        }

        // Every other verb consumes one argument from the caller's list.
        if (!arg_cursor) {
            codegen_error(c, call_pos,
                          sprintf_mode
                          ? "fmt.Sprintf: too few arguments for format string"
                          : "fmt.Printf: too few arguments for format string");
            ok = 0;
            break;
        }

        ValueInfo* arg_val = codegen_generate_expression(c, tc, arg_cursor);
        if (!arg_val) { ok = 0; break; }

        // Load through lvalue (field/index selectors arrive as address + is_lvalue).
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(c, arg_val->goo_type);
            if (at) {
                arg_val->llvm_value = LLVMBuildLoad2(c->builder, at,
                                                      arg_val->llvm_value, "pf_load");
                arg_val->is_lvalue = 0;
            }
        }

        TypeKind kind = arg_val->goo_type ? arg_val->goo_type->kind : TYPE_VOID;

        // %v and %s call String() on a Stringer (Go's handleMethods).
        if (verb == 'v' || verb == 's') {
            LLVMValueRef sdisp = codegen_stringer_string(c, tc, arg_val->llvm_value,
                                                         arg_val->goo_type, arg_cursor->pos);
            if (sdisp) {
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { sdisp };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                                   print_str_fn, pargs, 1, "");
                } else {
                    LLVMValueRef cargs[] = { acc, sdisp };
                    acc = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
                value_info_free(arg_val);
                arg_cursor = arg_cursor->next;
                continue;
            }
        }

        if (verb == 'd') {
            // %d — decimal integer, signed or unsigned as Go prints it. An
            // unsigned value is zero-extended and printed unsigned: through
            // the signed printer the uint64 maximum would read as -1.
            const bool is_unsigned = (kind == TYPE_UINT8) || (kind == TYPE_UINT16) ||
                                     (kind == TYPE_UINT32) || (kind == TYPE_UINT64);
            const bool is_signed = (kind == TYPE_INT8) || (kind == TYPE_INT16) ||
                                   (kind == TYPE_INT32) || (kind == TYPE_INT64);
            if (!is_signed && !is_unsigned) {
                codegen_error(c, arg_cursor->pos,
                              sprintf_mode ? "fmt.Sprintf: %%d requires an integer argument"
                                           : "fmt.Printf: %%d requires an integer argument");
                value_info_free(arg_val);
                ok = 0;
                break;
            }
            LLVMTypeRef i64 = LLVMInt64TypeInContext(c->context);
            LLVMValueRef w = is_unsigned
                                 ? LLVMBuildZExt(c->builder, arg_val->llvm_value, i64, "zext")
                                 : LLVMBuildSExt(c->builder, arg_val->llvm_value, i64, "sext");
            LLVMValueRef dec_print_fn = print_int_fn;
            LLVMValueRef dec_str_fn = int_to_str_fn;
            if (is_unsigned) {
                dec_print_fn = LLVMGetNamedFunction(c->module, "goo_print_uint");
                dec_str_fn = LLVMGetNamedFunction(c->module, "goo_uint_to_string");
                if (!dec_print_fn || !dec_str_fn) {
                    codegen_error(c, arg_cursor->pos,
                                  "fmt: goo_print_uint or goo_uint_to_string not found in module");
                    value_info_free(arg_val);
                    ok = 0;
                    break;
                }
            }
            if (!sprintf_mode) {
                LLVMValueRef pargs[] = { w };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(dec_print_fn),
                               dec_print_fn, pargs, 1, "");
            } else {
                LLVMValueRef s_args[] = { w };
                LLVMValueRef s = LLVMBuildCall2(c->builder,
                                                LLVMGlobalGetValueType(dec_str_fn),
                                                dec_str_fn, s_args, 1, "sp_int");
                LLVMValueRef cargs[] = { acc, s };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }

        } else if (verb == 's') {
            // %s — string (length-aware, safe for substrings). An interface
            // argument is also accepted (v1: routed through goo_iface_format
            // identically to %v — no Stringer/%!s(...) semantics yet).
            if (kind == TYPE_INTERFACE) {
                LLVMValueRef ival = arg_val->llvm_value;   // {ptr vtable, ptr data}
                LLVMValueRef vtab = LLVMBuildExtractValue(c->builder, ival, 0, "ifvt");
                LLVMValueRef data = LLVMBuildExtractValue(c->builder, ival, 1, "ifdata");

                LLVMValueRef fmtcall = LLVMGetNamedFunction(c->module, "goo_iface_format");
                if (!fmtcall) {
                    codegen_error(c, arg_cursor->pos, "goo_iface_format not found");
                    value_info_free(arg_val);
                    ok = 0;
                    break;
                }
                LLVMValueRef fargs[] = { vtab, data };
                LLVMValueRef s = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(fmtcall),
                                                fmtcall, fargs, 2, "ifstr");
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { s };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                                   print_str_fn, pargs, 1, "");
                } else {
                    LLVMValueRef cargs[] = { acc, s };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
                value_info_free(arg_val);
                arg_cursor = arg_cursor->next;
                continue;
            }
            if (kind != TYPE_STRING) {
                codegen_error(c, arg_cursor->pos,
                              sprintf_mode ? "fmt.Sprintf: %%s requires a string argument"
                                           : "fmt.Printf: %%s requires a string argument");
                value_info_free(arg_val);
                ok = 0;
                break;
            }
            if (!sprintf_mode) {
                LLVMValueRef pargs[] = { arg_val->llvm_value };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                               print_str_fn, pargs, 1, "");
            } else {
                // %s: the arg is already a goo_string_t — concat directly.
                LLVMValueRef cargs[] = { acc, arg_val->llvm_value };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }

        } else if (verb == 'f') {
            // %f — floating-point
            if (kind != TYPE_FLOAT32 && kind != TYPE_FLOAT64) {
                codegen_error(c, arg_cursor->pos,
                              sprintf_mode ? "fmt.Sprintf: %%f requires a float argument"
                                           : "fmt.Printf: %%f requires a float argument");
                value_info_free(arg_val);
                ok = 0;
                break;
            }
            LLVMValueRef w = (kind == TYPE_FLOAT32)
                ? LLVMBuildFPExt(c->builder, arg_val->llvm_value,
                                  LLVMDoubleTypeInContext(c->context), "fpext")
                : arg_val->llvm_value;
            // %f is six digits after the point, as in Go.
            LLVMValueRef format_fn = LLVMGetNamedFunction(c->module, "goo_format_float");
            if (!format_fn) {
                codegen_error(c, arg_cursor->pos, "goo_format_float not found in module");
                value_info_free(arg_val);
                ok = 0;
                break;
            }
            LLVMTypeRef i32t = LLVMInt32TypeInContext(c->context);
            LLVMValueRef f_args[] = { w, LLVMConstInt(i32t, 'f', 0), LLVMConstInt(i32t, 6, 0),
                                      fmt_float_bits(c, kind) };
            LLVMValueRef f_str = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(format_fn),
                                                format_fn, f_args, 4, "pf_float");
            if (!sprintf_mode) {
                LLVMValueRef pargs[] = { f_str };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                               print_str_fn, pargs, 1, "");
            } else {
                LLVMValueRef s = f_str;
                LLVMValueRef cargs[] = { acc, s };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }

        } else if (verb == 't') {
            // %t — boolean ("true"/"false")
            if (kind != TYPE_BOOL) {
                codegen_error(c, arg_cursor->pos,
                              sprintf_mode ? "fmt.Sprintf: %%t requires a bool argument"
                                           : "fmt.Printf: %%t requires a bool argument");
                value_info_free(arg_val);
                ok = 0;
                break;
            }
            LLVMValueRef w = LLVMBuildZExt(c->builder, arg_val->llvm_value,
                                            LLVMInt32TypeInContext(c->context), "zext");
            if (!sprintf_mode) {
                LLVMValueRef pargs[] = { w };
                LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_bool_fn),
                               print_bool_fn, pargs, 1, "");
            } else {
                LLVMValueRef s_args[] = { w };
                LLVMValueRef s = LLVMBuildCall2(c->builder,
                                                LLVMGlobalGetValueType(bool_to_str_fn),
                                                bool_to_str_fn, s_args, 1, "sp_bool");
                LLVMValueRef cargs[] = { acc, s };
                acc = LLVMBuildCall2(c->builder,
                                     LLVMGlobalGetValueType(concat_fn),
                                     concat_fn, cargs, 2, "sp_acc");
            }

        } else if (verb == 'v') {
            // %v — default format: dispatch on arg kind, matching Println's dispatch.
            if (type_is_error(arg_val->goo_type)) {
                // error: not one of the primitive kinds below, so it must be
                // special-cased first — same display shape as Println's error
                // case (Task 4), shared via codegen_error_display_string.
                LLVMValueRef disp = codegen_error_display_string(c, arg_val->llvm_value, arg_cursor->pos);
                if (!disp) { value_info_free(arg_val); ok = 0; break; }
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { disp };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                                   print_str_fn, pargs, 1, "");
                } else {
                    LLVMValueRef cargs[] = { acc, disp };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_STRING) {
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { arg_val->llvm_value };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                                   print_str_fn, pargs, 1, "");
                } else {
                    LLVMValueRef cargs[] = { acc, arg_val->llvm_value };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_INT8 || kind == TYPE_INT16 ||
                       kind == TYPE_INT32 || kind == TYPE_INT64) {
                LLVMValueRef w = LLVMBuildSExt(c->builder, arg_val->llvm_value,
                                                LLVMInt64TypeInContext(c->context), "sext");
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { w };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_int_fn),
                                   print_int_fn, pargs, 1, "");
                } else {
                    LLVMValueRef s_args[] = { w };
                    LLVMValueRef s = LLVMBuildCall2(c->builder,
                                                    LLVMGlobalGetValueType(int_to_str_fn),
                                                    int_to_str_fn, s_args, 1, "sp_int");
                    LLVMValueRef cargs[] = { acc, s };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_BOOL) {
                LLVMValueRef w = LLVMBuildZExt(c->builder, arg_val->llvm_value,
                                                LLVMInt32TypeInContext(c->context), "zext");
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { w };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_bool_fn),
                                   print_bool_fn, pargs, 1, "");
                } else {
                    LLVMValueRef s_args[] = { w };
                    LLVMValueRef s = LLVMBuildCall2(c->builder,
                                                    LLVMGlobalGetValueType(bool_to_str_fn),
                                                    bool_to_str_fn, s_args, 1, "sp_bool");
                    LLVMValueRef cargs[] = { acc, s };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64) {
                LLVMValueRef w = (kind == TYPE_FLOAT32)
                    ? LLVMBuildFPExt(c->builder, arg_val->llvm_value,
                                      LLVMDoubleTypeInContext(c->context), "fpext")
                    : arg_val->llvm_value;
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { w, fmt_float_bits(c, kind) };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_float_fn),
                                   print_float_fn, pargs, 2, "");
                } else {
                    LLVMValueRef s_args[] = { w, fmt_float_bits(c, kind) };
                    LLVMValueRef s = LLVMBuildCall2(c->builder,
                                                    LLVMGlobalGetValueType(float_to_str_fn),
                                                    float_to_str_fn, s_args, 2, "sp_float");
                    LLVMValueRef cargs[] = { acc, s };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_INTERFACE) {
                // Interface value: {vtable,data} -> goo_iface_format (runtime
                // helper: nil vtable -> "<nil>", else vtable[0]=desc,
                // desc.fmt_fn(data)) — same extraction as Task 2's Println arm.
                LLVMValueRef ival = arg_val->llvm_value;   // {ptr vtable, ptr data}
                LLVMValueRef vtab = LLVMBuildExtractValue(c->builder, ival, 0, "ifvt");
                LLVMValueRef data = LLVMBuildExtractValue(c->builder, ival, 1, "ifdata");

                LLVMValueRef fmtcall = LLVMGetNamedFunction(c->module, "goo_iface_format");
                if (!fmtcall) {
                    codegen_error(c, arg_cursor->pos, "goo_iface_format not found");
                    value_info_free(arg_val);
                    ok = 0;
                    break;
                }
                LLVMValueRef fargs[] = { vtab, data };
                LLVMValueRef s = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(fmtcall),
                                                fmtcall, fargs, 2, "ifstr");
                if (!sprintf_mode) {
                    LLVMValueRef pargs[] = { s };
                    LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(print_str_fn),
                                   print_str_fn, pargs, 1, "");
                } else {
                    LLVMValueRef cargs[] = { acc, s };
                    acc = LLVMBuildCall2(c->builder,
                                         LLVMGlobalGetValueType(concat_fn),
                                         concat_fn, cargs, 2, "sp_acc");
                }
            } else if (kind == TYPE_STRUCT ||
                       (kind == TYPE_POINTER && arg_val->goo_type &&
                        arg_val->goo_type->data.pointer.pointee_type &&
                        arg_val->goo_type->data.pointer.pointee_type->kind == TYPE_STRUCT) ||
                       kind == TYPE_SLICE || kind == TYPE_ARRAY) {
                // %v of a struct / pointer-to-struct / slice / array. Printf
                // mode reuses the recursive print-based formatter shared
                // with fmt.Println (codegen_emit_fmt_value -> {f0 f1} /
                // &{...} / [e0 e1]). Sprintf mode uses the string-building
                // counterpart (codegen_build_fmt_value_string) since that
                // helper PRINTS rather than accumulating a goo_string.
                if (sprintf_mode) {
                    acc = codegen_build_fmt_value_string(c, tc, acc, arg_val->llvm_value,
                                                          arg_val->goo_type, 0, arg_cursor->pos, 1);
                    if (!acc) {
                        value_info_free(arg_val);
                        ok = 0;
                        break;
                    }
                } else if (!codegen_emit_fmt_value(c, tc, arg_val->llvm_value,
                                            arg_val->goo_type, 0, arg_cursor->pos, 1)) {
                    value_info_free(arg_val);
                    ok = 0;
                    break;
                }
            } else {
                codegen_error(c, arg_cursor->pos,
                              sprintf_mode
                              ? "fmt.Sprintf: %%v: unsupported argument type "
                                "(only string, integer, bool, float, struct, "
                                "pointer-to-struct, slice, array supported in v1)"
                              : "fmt.Printf: %%v: unsupported argument type "
                                "(only string, integer, bool, float, struct, "
                                "pointer-to-struct, slice, array supported in v1)");
                value_info_free(arg_val);
                ok = 0;
                break;
            }

        } else if (verb == 'w') {
            // %w — wrap an error (fmt.Errorf only). Renders the wrapped error's
            // message like %v AND records its handle as the cause via wrap_out.
            if (!wrap_out) {
                codegen_error(c, arg_cursor->pos, "fmt: %%w is only valid in fmt.Errorf");
                value_info_free(arg_val); ok = 0; break;
            }
            if (!type_is_error(arg_val->goo_type)) {
                codegen_error(c, arg_cursor->pos, "fmt.Errorf: %%w requires an error argument");
                value_info_free(arg_val); ok = 0; break;
            }
            if (*wrap_out) {
                codegen_error(c, arg_cursor->pos, "fmt.Errorf: multiple %%w not supported (v1)");
                value_info_free(arg_val); ok = 0; break;
            }
            LLVMValueRef disp = codegen_error_display_string(c, arg_val->llvm_value, arg_cursor->pos);
            if (!disp) { value_info_free(arg_val); ok = 0; break; }
            LLVMValueRef cargs[] = { acc, disp };
            acc = LLVMBuildCall2(c->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, cargs, 2, "sp_acc");
            // Record the wrapped error's handle (field 1 of the loaded nullable) as the cause.
            *wrap_out = LLVMBuildExtractValue(c->builder, arg_val->llvm_value, 1, "w.cause");

        } else {
            codegen_error(c, call_pos,
                          sprintf_mode
                          ? "fmt.Sprintf: unknown format verb '%%%c'"
                          : "fmt.Printf: unknown format verb '%%%c'",
                          verb);
            value_info_free(arg_val);
            ok = 0;
            break;
        }

        value_info_free(arg_val);
        arg_cursor = arg_cursor->next;
    }

    free(chunk);

    if (!ok) return 0;

    // Reject excess arguments not consumed by any verb.
    if (arg_cursor) {
        codegen_error(c, arg_cursor->pos,
                      sprintf_mode
                      ? "fmt.Sprintf: too many arguments for format string"
                      : "fmt.Printf: too many arguments for format string");
        return 0;
    }

    if (sprintf_mode) *out_str = acc;
    return 1;
}
#endif  /* LLVM_AVAILABLE */

// codegen_generate_printf_call: entry point for fmt.Printf.  Validates that the
// first argument is a compile-time string literal, then delegates to the shared
// fmt_emit_segments walker (sprintf_mode=0) to emit goo_print* calls for each
// literal chunk and format verb.
static ValueInfo* codegen_generate_printf_call(CodeGenerator* codegen,
                                                TypeChecker* checker,
                                                ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // First argument must be a string literal — Printf is a compile-time
    // format walker, not a runtime sprintf.
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg ||
        fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos,
                      "fmt.Printf: format must be a string literal");
        return NULL;
    }

    const char* fmt_str = ((LiteralNode*)fmt_arg)->value;

    // Walk the format string, emitting print calls for each segment.
    // Pass fmt_arg->next so the walker sees only the verb arguments.
    if (!fmt_emit_segments(codegen, checker, fmt_str, fmt_arg->next, 0, NULL, NULL, expr->pos)) {
        return NULL;
    }

    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
#endif
}

// codegen_generate_sprintf_call: entry point for fmt.Sprintf.  Validates that
// the first argument is a compile-time string literal, then delegates to the
// shared fmt_emit_segments walker (sprintf_mode=1) to accumulate a goo_string_t
// result via goo_string_concat.  Returns a ValueInfo of TYPE_STRING.
static ValueInfo* codegen_generate_sprintf_call(CodeGenerator* codegen,
                                                 TypeChecker* checker,
                                                 ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;

    CallExprNode* call = (CallExprNode*)expr;

    // First argument must be a string literal — Sprintf is a compile-time
    // format walker that builds the string at codegen time, not at runtime.
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg ||
        fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos,
                      "fmt.Sprintf: format must be a string literal");
        return NULL;
    }

    const char* fmt_str = ((LiteralNode*)fmt_arg)->value;

    // Walk the format string, accumulating a goo_string_t in sprintf_mode=1.
    LLVMValueRef result = NULL;
    if (!fmt_emit_segments(codegen, checker, fmt_str, fmt_arg->next, 1, &result, NULL, expr->pos)) {
        return NULL;
    }

    return value_info_new(NULL, result, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// fmt.Sprint(args...) -> string. The string-returning counterpart to fmt.Print:
// operands are formatted via the string-building helper
// codegen_build_fmt_value_string (scalars, structs, pointers-to-struct), with
// Go's Sprint spacing rule — a space is inserted between two adjacent operands
// only when NEITHER is a string — and no trailing newline.
static ValueInfo* codegen_generate_fmt_sprint_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) { codegen_error(codegen, expr->pos, "goo_string_concat not found in module"); return NULL; }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    LLVMValueRef acc = fmt_sprintf_lit(codegen, string_llvm, "");  // empty goo_string
    int first = 1, prev_is_string = 0;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) { codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Sprint"); return NULL; }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) { arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "sprint_arg"); arg_val->is_lvalue = 0; }
        }
        int is_string = arg_val->goo_type && arg_val->goo_type->kind == TYPE_STRING;
        if (!first && !prev_is_string && !is_string) {
            LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
            LLVMValueRef ca[] = { acc, sp };
            acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprint_sep");
        }
        acc = codegen_build_fmt_value_string(codegen, checker, acc, arg_val->llvm_value, arg_val->goo_type, 0, a->pos, 1);
        if (!acc) { value_info_free(arg_val); return NULL; }
        prev_is_string = is_string; first = 0;
        value_info_free(arg_val);
    }
    return value_info_new(NULL, acc, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// fmt.Sprintln(args...) -> string. The string-returning counterpart to
// fmt.Println: operands are ALWAYS space-separated with a trailing newline.
static ValueInfo* codegen_generate_fmt_sprintln_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;

    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) { codegen_error(codegen, expr->pos, "goo_string_concat not found in module"); return NULL; }
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);

    LLVMValueRef acc = fmt_sprintf_lit(codegen, string_llvm, "");
    int first = 1;
    for (ASTNode* a = call->args; a; a = a->next) {
        ValueInfo* arg_val = codegen_generate_expression(codegen, checker, a);
        if (!arg_val) { codegen_error(codegen, expr->pos, "Failed to generate argument for fmt.Sprintln"); return NULL; }
        if (arg_val->is_lvalue && arg_val->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, arg_val->goo_type);
            if (at) { arg_val->llvm_value = LLVMBuildLoad2(codegen->builder, at, arg_val->llvm_value, "sprintln_arg"); arg_val->is_lvalue = 0; }
        }
        if (!first) {
            LLVMValueRef sp = fmt_sprintf_lit(codegen, string_llvm, " ");
            LLVMValueRef ca[] = { acc, sp };
            acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprintln_sep");
        }
        acc = codegen_build_fmt_value_string(codegen, checker, acc, arg_val->llvm_value, arg_val->goo_type, 0, a->pos, 1);
        if (!acc) { value_info_free(arg_val); return NULL; }
        first = 0;
        value_info_free(arg_val);
    }
    LLVMValueRef nl = fmt_sprintf_lit(codegen, string_llvm, "\n");
    LLVMValueRef ca[] = { acc, nl };
    acc = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(concat_fn), concat_fn, ca, 2, "sprintln_nl");
    return value_info_new(NULL, acc, type_checker_get_builtin(checker, TYPE_STRING));
#endif
}

// os.WriteFile(name string, data []byte, perm int) error. The []byte is
// spilled to a slot and passed by address, as strings.Join passes its
// []string: a 3-field slice does not cross the C ABI by value from
// hand-emitted IR. goo_os_write_file returns NULL or a fresh goo_error, which
// becomes the nullable error {has_value = handle != NULL, handle}, as
// errors.Unwrap builds it.
static ValueInfo* codegen_generate_os_write_file(CodeGenerator* codegen,
                                                 TypeChecker* checker,
                                                 const ASTNode* expr) {
#if !LLVM_AVAILABLE
    (void)checker;
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    const CallExprNode* call = (const CallExprNode*)expr;
    ASTNode* path_arg = call->args;
    ASTNode* data_arg = path_arg ? path_arg->next : NULL;
    ASTNode* perm_arg = data_arg ? data_arg->next : NULL;
    if (!perm_arg) {
        codegen_error(codegen, expr->pos, "os.WriteFile: expected (string, []byte, int) -> error");
        return NULL;
    }
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_os_write_file");
    if (!fn) {
        codegen_error(codegen, expr->pos, "goo_os_write_file not found in module");
        return NULL;
    }

    LLVMValueRef path_ptr = NULL;
    LLVMValueRef path_len = NULL;
    if (!codegen_arg_as_ptr_len(codegen, checker, path_arg, &path_ptr, &path_len)) {
        return NULL;
    }

    ValueInfo* data = codegen_generate_expression(codegen, checker, data_arg);
    if (!data) {
        return NULL;
    }
    // The checker admits only []byte here (shim_signatures.c), and the
    // runtime reads the slot as one; any other type would be a checker bug.
    GOO_ASSERT((data->goo_type != NULL) && (data->goo_type->kind == TYPE_SLICE) &&
               (data->goo_type->data.slice.element_type != NULL) &&
               (data->goo_type->data.slice.element_type->kind == TYPE_UINT8));
    LLVMTypeRef slice_llvm = data->goo_type ? codegen_type_to_llvm(codegen, data->goo_type) : NULL;
    if (!slice_llvm) {
        value_info_free(data);
        codegen_error(codegen, expr->pos, "os.WriteFile: cannot lower the []byte argument");
        return NULL;
    }
    LLVMValueRef data_val = data->llvm_value;
    if (data->is_lvalue) {
        data_val = LLVMBuildLoad2(codegen->builder, slice_llvm, data_val, "wf_data");
    }
    value_info_free(data);
    LLVMValueRef slot = codegen_create_entry_alloca(codegen, slice_llvm, "wf_data_slot");
    LLVMBuildStore(codegen->builder, data_val, slot);

    ValueInfo* perm = codegen_generate_expression(codegen, checker, perm_arg);
    if (!perm) {
        return NULL;
    }
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef perm_val = perm->llvm_value;
    if (perm->is_lvalue) {
        perm_val = LLVMBuildLoad2(codegen->builder, i64, perm_val, "wf_perm");
    }
    value_info_free(perm);
    if (LLVMTypeOf(perm_val) != i64) {
        perm_val = LLVMBuildIntCast2(codegen->builder, perm_val, i64, 1, "wf_perm64");
    }

    LLVMValueRef args[] = { path_ptr, path_len, slot, perm_val };
    LLVMValueRef handle = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn,
                                         args, 4, "wf_err");
    LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef has_value = LLVMBuildICmp(codegen->builder, LLVMIntNE, handle,
                                           LLVMConstNull(i8pt), "wf_err.has_value");
    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, has_value, 0, "wf.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, handle, 1, "wf.ptr");
    return value_info_new(NULL, err_val, err_type);
#endif
}

// codegen_generate_errorf_call: entry point for fmt.Errorf. Mirrors
// codegen_generate_sprintf_call (compile-time format walker via
// fmt_emit_segments, sprintf_mode=1) to build a goo_string_t message, then
// boxes it into a heap goo_error via goo_error_from_string and wraps the
// resulting handle into the nullable error representation, matching the
// errors.New boxing path.
static ValueInfo* codegen_generate_errorf_call(CodeGenerator* codegen,
                                               TypeChecker* checker,
                                               ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;
    ASTNode* fmt_arg = call->args;
    if (!fmt_arg || fmt_arg->type != AST_LITERAL ||
        ((LiteralNode*)fmt_arg)->literal_type != TOKEN_STRING) {
        codegen_error(codegen, expr->pos, "fmt.Errorf: format must be a string literal");
        return NULL;
    }
    const char* fmt_str = ((LiteralNode*)fmt_arg)->value;
    LLVMValueRef msg_str = NULL;
    LLVMValueRef cause = NULL;
    if (!fmt_emit_segments(codegen, checker, fmt_str, fmt_arg->next, 1, &msg_str, &cause, expr->pos)) {
        return NULL;
    }
    LLVMValueRef handle;
    if (cause) {
        LLVMValueRef wrap_fn = LLVMGetNamedFunction(codegen->module, "goo_error_wrap");
        if (!wrap_fn) { codegen_error(codegen, expr->pos, "goo_error_wrap not found in module"); return NULL; }
        LLVMValueRef wargs[] = { msg_str, cause };
        handle = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(wrap_fn), wrap_fn, wargs, 2, "errorf_wrap");
    } else {
        LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
        if (!from_str) { codegen_error(codegen, expr->pos, "goo_error_from_string not found in module"); return NULL; }
        LLVMValueRef bargs[] = { msg_str };
        handle = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(from_str), from_str, bargs, 1, "errorf_box");
    }
    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val,
        codegen_nullable_flag_const(codegen, 0), 0, "ef.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, handle, 1, "ef.ptr");
    return value_info_new(NULL, err_val, err_type);
#endif
}
