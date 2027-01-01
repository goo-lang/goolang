// Lowers a call expression. It resolves the callee and converts the arguments. It also
// calls the functions of the program and of source packages, and the math bit casts.
// The other *_call_codegen.c files lower the remaining kinds of call.
#include "codegen.h"
#include "extern_codegen.h"
#include "goo_assert.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/instance_names.h"
#include "src/codegen/nullable.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

// Branch to a cold block that calls a no-argument noreturn runtime panic when
// `bad` is true, and continue in a fresh block otherwise. Returns 0 on a
// codegen error (already reported), 1 on success.
int codegen_make_emit_panic_branch(CodeGenerator* codegen, LLVMValueRef bad, const char* panic_name,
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
void codegen_string_parts(CodeGenerator* codegen, LLVMValueRef str_val,
                          LLVMValueRef* ptr, LLVMValueRef* len) {
    *ptr = LLVMBuildExtractValue(codegen->builder, str_val, 0, "str_ptr");
    *len = LLVMBuildExtractValue(codegen->builder, str_val, 1, "str_len");
}

// Evaluate a string-typed call argument and give its (pointer, length) pair:
// load through any lvalue, then split. Returns 0 on failure (error reported
// when the argument is not a string, NULL expression otherwise), 1 on success.
int codegen_arg_as_ptr_len(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg,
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
// module under the mangled symbol goo_pkg__<path>__<name> (see
// codegen_package_symbol_name). If that symbol exists this is a real package
// call: evaluate the args and emit a direct call. If it does NOT exist we are
// not a source-package selector — `*handled` stays 0 so the caller falls
// through to the hardcoded stdlib shim arms (fmt/os/math/...), which remain the
// per-symbol FALLBACK. `*handled` becomes 1 once we own the call (whether the
// emit succeeds or errors, in which case NULL is returned).
ValueInfo* codegen_generate_pkg_selector_call(CodeGenerator* codegen,
                                              TypeChecker* checker,
                                              ASTNode* expr,
                                              const SelectorExprNode* sel,
                                              int* handled) {
    *handled = 0;
    CallExprNode* call = (CallExprNode*)expr;
    char* sym = codegen_pkg_mangled_symbol(sel->package_path, sel->selector);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, sym);

    // P6 M1 (comptime-wall lift): a comptime-param package function has NO
    // bare `goo_pkg__<path>__<sel>` body in the module — the template is never
    // emitted directly (codegen.c skips it), only per-value monomorphized
    // INSTANCES are, under `goo_pkg__<path>__<sel>__n<v>...`
    // (comptime_instantiate, monomorphize.c). Rewire `cpkg.Fill(4, 10)` to its
    // instance symbol here — the SAME construction the emitter used, so the two
    // sites always agree. The comptime parameter stays a real ABI argument on
    // the instance (see fill__n4's (i64,i64) signature), so the arg loop below
    // passes every actual unchanged; only the callee SYMBOL differs. Runs
    // before main's body is emitted since codegen_monomorphize completes at the
    // top of the main-pass generate_file (codegen.c).
    if (!fn && call->comptime_value_arg_count > 0) {
        char* inst_sym = codegen_mangle_comptime_instance(sym, call->comptime_value_args,
                                                          call->comptime_value_arg_count);
        if (inst_sym) {
            fn = LLVMGetNamedFunction(codegen->module, inst_sym);
            free(inst_sym);
        }
    }
    free(sym);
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
// lower_function_call's direct-vs-indirect gate below).
//
// Used by BOTH lower_function_call (this file) and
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
// (binary_op_check_divisor, binary_ops.c: icmp against null,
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
// (call_arguments.c), which is precisely why this is extracted rather than copied.
ValueInfo* codegen_emit_variadic_pack(CodeGenerator* codegen, TypeChecker* checker,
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
//      (check_plain_argument's comptime_len_deferred): a genuine mismatch at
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
int codegen_emit_fixed_call_arg(CodeGenerator* codegen, TypeChecker* checker,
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

// The LLVM arguments of a call to a function of the Goo type `func_type`: one for
// each fixed parameter, then one slice for a variadic parameter. A plain call and
// a go statement share it, so that the two cannot convert an argument in
// different ways. `*args_out` is the caller's to free. It stays NULL when there
// is no argument.
bool codegen_emit_call_args(CodeGenerator* codegen, TypeChecker* checker,
                            const CallExprNode* call, Type* func_type,
                            LLVMValueRef** args_out, size_t* count_out) {
    GOO_ASSERT((codegen != NULL) && (checker != NULL) && (call != NULL));
    GOO_ASSERT((args_out != NULL) && (count_out != NULL));
    *args_out = NULL;
    *count_out = 0;

    size_t arg_count = 0;
    for (const ASTNode* a = call->args; a != NULL; a = a->next) {
        arg_count++;
    }

    // Goo variadic parameters are not C varargs. The function gets one slice, so
    // the number of LLVM arguments does not depend on the number of values.
    // Only a declared signature sets is_variadic.
    const bool is_function = (func_type != NULL) && (func_type->kind == TYPE_FUNCTION);
    const bool is_variadic = is_function && func_type->data.function.is_variadic
                             && (func_type->data.function.param_types != NULL)
                             && (func_type->data.function.param_count > 0U);
    const size_t fixed_count = is_variadic
        ? func_type->data.function.param_count - 1U : arg_count;
    const size_t llvm_argc = is_variadic
        ? func_type->data.function.param_count : arg_count;
    if (llvm_argc == 0U) {
        return true;
    }

    LLVMValueRef* args = xmalloc(sizeof(LLVMValueRef) * llvm_argc);
    ASTNode* arg = call->args;
    for (size_t i = 0; i < fixed_count; i++) {
        Type* param_type = NULL;
        if (is_function && (i < func_type->data.function.param_count)) {
            param_type = func_type->data.function.param_types[i];
        }

        // The width coercion targets the lowered declared type. See
        // codegen_emit_fixed_call_arg for the other callers.
        if (!codegen_emit_fixed_call_arg(codegen, checker, arg, param_type,
                (param_type != NULL) ? codegen_type_to_llvm(codegen, param_type) : NULL,
                &args[i])) {
            free(args);
            return false;
        }
        arg = arg->next;
    }

    // `arg` now points at the first trailing actual, or NULL if none were
    // given. See codegen_emit_variadic_pack (shared with the method-call loop)
    // for the pack-vs-spread split.
    if (is_variadic) {
        ValueInfo* packed = codegen_emit_variadic_pack(
            codegen, checker, arg, call->has_spread,
            func_type->data.function.param_types[fixed_count], call->base.pos);
        if (packed == NULL) {
            free(args);
            return false;
        }
        args[fixed_count] = packed->llvm_value;
        value_info_free(packed);
    }

    *args_out = args;
    *count_out = llvm_argc;
    return true;
}

const FloatBitsCall* codegen_find_float_bits_call(const char* name) {
    static const FloatBitsCall calls[] = {
        { "Float64bits",     TYPE_FLOAT64, TYPE_UINT64 },
        { "Float64frombits", TYPE_UINT64,  TYPE_FLOAT64 },
        { "Float32bits",     TYPE_FLOAT32, TYPE_UINT32 },
        { "Float32frombits", TYPE_UINT32,  TYPE_FLOAT32 },
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (strcmp(name, calls[i].name) == 0) {
            return &calls[i];
        }
    }
    return NULL;
}

ValueInfo* codegen_generate_float_bits_call(CodeGenerator* codegen, TypeChecker* checker,
                                            const ASTNode* expr, const FloatBitsCall* bits) {
    ASTNode* arg = ((const CallExprNode*)expr)->args;
    Type* from = type_checker_get_builtin(checker, bits->from);
    Type* to = type_checker_get_builtin(checker, bits->to);
    LLVMValueRef value = NULL;
    if (!codegen_emit_fixed_call_arg(codegen, checker, arg, from,
                                     codegen_type_to_llvm(codegen, from), &value)) {
        return NULL;
    }
    value = LLVMBuildBitCast(codegen->builder, value, codegen_type_to_llvm(codegen, to), "bits");
    return value_info_new(NULL, value, to);
}
#if LLVM_AVAILABLE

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
// ordinary bare-name resolution in lower_function_call.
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
// segments — instance_names.c), NOT under either single-axis mangling, so
// it must be looked up FIRST, before either single-axis branch below gets
// a chance to mangle-and-miss (a per-type-only or per-value-only lookup
// against a combined symbol always fails, which is exactly the
// `Undefined identifier` regression this three-way replaces). This is a
// genuine three-way dispatch (if / else-if / else-if): combined, then
// generic-only, then comptime-only — never more than one branch can fire
// for a given call, so `func_val` is unambiguous going into the fallback
// in lower_function_call.
static bool resolve_instance_callee(CodeGenerator* codegen, TypeChecker* checker,
                                    const CallExprNode* call, ValueInfo** instance) {
    ValueInfo* func_val = NULL;
    IdentifierNode* gid_base = codegen_call_ident_callee(call->function);
    if (call->type_arg_count > 0 && call->comptime_value_arg_count > 0 &&
        gid_base) {
        IdentifierNode* gid = gid_base;
        Type** concrete_args = malloc(sizeof(Type*) * call->type_arg_count);
        if (!concrete_args) {
            return false;
        }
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
        if (!concrete_args) {
            return false;
        }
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
    *instance = func_val;
    return true;
}

static ValueInfo* lower_function_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                      CallExprNode* call) {
    ValueInfo* func_val = NULL;
    if (!resolve_instance_callee(codegen, checker, call, &func_val)) {
        return NULL;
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

    LLVMValueRef* args = NULL;
    size_t llvm_argc = 0;
    if (!codegen_emit_call_args(codegen, checker, call, func_goo_type, &args, &llvm_argc)) {
        value_info_free(func_val);
        return NULL;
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
    // both build (function_values.c / type_mapping.c).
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
}
#endif


ValueInfo* codegen_generate_call_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || (expr->type != AST_CALL_EXPR)) {
        return NULL;
    }
    CallExprNode* call = (CallExprNode*)expr;
    if (call->converts_nil) {
        return codegen_generate_null_literal(codegen, checker, expr->node_type);
    }
    if (codegen_is_extern_call(call)) {
        return codegen_generate_extern_call(codegen, checker, expr);
    }

    // Check for built-in functions first
    if (call->function->type == AST_IDENTIFIER) {
        ValueInfo* result = NULL;
        if (codegen_lower_identifier_call(codegen, checker, expr, call, &result)) {
            return result;
        }
    }

    if (call->function->type == AST_SELECTOR_EXPR) {
        SelectorExprNode* sel = (SelectorExprNode*)call->function;
        ValueInfo* result = NULL;
        if (sel->package_path && codegen_lower_package_call(codegen, checker, expr, call, sel, &result)) {
            return result;
        }
    }

    if (call->function->type == AST_SELECTOR_EXPR) {
        ValueInfo* result = NULL;
        if (codegen_lower_method_call(codegen, checker, expr, call, &result)) {
            return result;
        }
    }

    return lower_function_call(codegen, checker, expr, call);
#endif
}
