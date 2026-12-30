#include "src/codegen/function_values.h"
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE
// The function `<base><suffix>`, which has no body when this call made it. The name is
// the only key of a thunk, so it must be complete: a symbol holds an import path and
// has no longest length.
static LLVMValueRef get_or_add_thunk(CodeGenerator* codegen, const char* base, const char* suffix,
                                     LLVMTypeRef type) {
    char* name = xmalloc(strlen(base) + strlen(suffix) + 1U);
    (void)stpcpy(stpcpy(name, base), suffix);
    LLVMValueRef thunk = LLVMGetNamedFunction(codegen->module, name);
    if (!thunk) {
        thunk = LLVMAddFunction(codegen->module, name, type);
        LLVMSetLinkage(thunk, LLVMInternalLinkage);
    }
    free(name);
    return thunk;
}
#endif

// Get-or-create the value-thunk for named function `name` (Goo type
// `fn_type`, LLVM global `named_fn`): `<name>.__thunk(env, params...) =
// named_fn(params...)`. `env` (thunk param 0) is ignored — a named function
// captures nothing — but MUST be present and FIRST: every indirect call site
// (codegen_generate_call_expr, call_codegen.c) calls through the universal
// `{ fn_ptr, env_ptr }` pair as `fn_ptr(env_ptr, args...)`, so any callable
// stored in that pair — including a bare named function's thunk — must share
// this exact ABI (env-FIRST is a change-together contract Branch B's
// closures build on unseen; see docs/superpowers/specs/
// 2026-07-03-closures-design.md "Representation").
//
// Mirrors two established get-or-create-thunk conventions in this codebase:
// PR #30's goroutine thunk (statement_codegen.c's codegen_generate_go_stmt —
// per-call-site synthesis, block save/restore) and interface_codegen.c's
// build_thunk (the closer structural analog — a reusable, name-cached,
// get-or-create thunk). interface_codegen.c itself is not modified by this
// task (outside its file allowlist); only its convention is mirrored here.
//
// Cached via LLVMGetNamedFunction on the thunk's own symbol name — idempotent:
// a second call for the same function returns the existing thunk, matching
// the spec's "once per (function, module)" requirement. The thunk's base
// name is taken from named_fn's OWN LLVM symbol (not the bare `name` param)
// so a package-mangled function (goo_pkg__<path>__<base>) gets a correctly
// disambiguated thunk instead of colliding with a same-named function in
// another package; `name` is used only as a defensive fallback if that
// lookup is empty.
LLVMValueRef codegen_get_func_thunk(CodeGenerator* codegen, TypeChecker* checker,
                                    Type* fn_type, LLVMValueRef named_fn,
                                    const char* name) {
#if !LLVM_AVAILABLE
    (void)checker;
    (void)fn_type;
    (void)named_fn;
    (void)name;
    return NULL;
#else
    (void)checker;  // no re-type-checking needed inside a thunk body
    if (!codegen || !fn_type || fn_type->kind != TYPE_FUNCTION || !named_fn || !name) return NULL;

    size_t base_len = 0;
    const char* llvm_name = LLVMGetValueName2(named_fn, &base_len);
    const char* base_name = (llvm_name && base_len > 0) ? llvm_name : name;

    LLVMTypeRef thunk_ty = codegen_get_funcval_call_type(codegen, fn_type);
    LLVMTypeRef named_fn_ty = codegen_get_function_type(codegen, fn_type);
    if (!thunk_ty || !named_fn_ty) return NULL;

    LLVMValueRef thunk = get_or_add_thunk(codegen, base_name, ".__thunk", thunk_ty);
    if (LLVMCountBasicBlocks(thunk) > 0U) { return thunk; }

    // Emit the thunk body, saving/restoring the outer insert point.
    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, thunk, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    // Thunk param 0 is env (ignored); the wrapped function's real params
    // start at thunk param index 1.
    size_t np = fn_type->data.function.param_count;
    LLVMValueRef* call_args = np ? xmalloc(sizeof(LLVMValueRef) * np) : NULL;
    for (size_t i = 0; i < np; i++) call_args[i] = LLVMGetParam(thunk, (unsigned)(i + 1));

    LLVMTypeRef ret_llvm = LLVMGetReturnType(thunk_ty);
    int is_void = LLVMGetTypeKind(ret_llvm) == LLVMVoidTypeKind;
    LLVMValueRef call = LLVMBuildCall2(codegen->builder, named_fn_ty, named_fn,
                                       call_args, (unsigned)np, is_void ? "" : "thunk_call");
    free(call_args);

    if (is_void) {
        LLVMBuildRetVoid(codegen->builder);
    } else {
        LLVMBuildRet(codegen->builder, call);
    }

    if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return thunk;
#endif
}

// P3.6 (method values): get-or-create the BOUND thunk for method `T__m`
// (Goo type `method_type`, receiver spliced as params[0]; `stripped_type` is
// the same signature minus that receiver — the method VALUE's own type,
// already computed by the checker's value-position selector arm,
// expression_checker.c): `<mangled>.__bound_thunk(env, args...) =
// <mangled>(<recv loaded from env>, args...)`.
//
// Unlike codegen_get_func_thunk's env-IGNORING body (a named function
// captures nothing), THIS thunk's whole purpose is to read the bound
// receiver out of env — a goo_alloc'd heap cell built at bind time
// (codegen_generate_selector_expr's method arm, composite_codegen.c) typed
// EXACTLY as the receiver parameter itself (`T` for a value receiver, `*T`
// for a pointer receiver — LLVM's opaque pointers make both a same-shaped
// `ptr` load, so one code path here covers both; which one was stored is
// entirely the bind site's concern, not this thunk's).
//
// Cached via LLVMGetNamedFunction on "<mangled>.__bound_thunk", idempotent —
// mirrors codegen_get_func_thunk's "once per (function, module)" discipline,
// scoped here to "once per (type, method)" since `mangled_name` already
// encodes the receiver type (type_method_mangled_name).
LLVMValueRef codegen_get_method_bound_thunk(CodeGenerator* codegen, Type* stripped_type,
                                            Type* method_type, LLVMValueRef named_method_fn,
                                            const char* mangled_name) {
#if !LLVM_AVAILABLE
    (void)stripped_type;
    (void)method_type;
    (void)named_method_fn;
    (void)mangled_name;
    return NULL;
#else
    if (!codegen || !stripped_type || !method_type || !named_method_fn || !mangled_name) return NULL;
    if (method_type->kind != TYPE_FUNCTION || stripped_type->kind != TYPE_FUNCTION) return NULL;
    if (method_type->data.function.param_count == 0) return NULL;  // no receiver: not a method

    LLVMTypeRef thunk_ty = codegen_get_funcval_call_type(codegen, stripped_type);
    LLVMTypeRef method_llvm_ty = codegen_get_function_type(codegen, method_type);
    if (!thunk_ty || !method_llvm_ty) return NULL;

    LLVMValueRef thunk = get_or_add_thunk(codegen, mangled_name, ".__bound_thunk", thunk_ty);
    if (LLVMCountBasicBlocks(thunk) > 0U) { return thunk; }

    LLVMBasicBlockRef saved = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(codegen->context, thunk, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, entry);

    // Thunk param 0 is env; load the bound receiver back out of it, typed
    // exactly as the method's own receiver parameter (see doc comment).
    Type* recv_type = method_type->data.function.param_types[0];
    LLVMTypeRef recv_llvm = codegen_type_to_llvm(codegen, recv_type);
    if (!recv_llvm) {
        if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
        return NULL;
    }
    LLVMValueRef env_param = LLVMGetParam(thunk, 0);
    LLVMValueRef recv_arg = LLVMBuildLoad2(codegen->builder, recv_llvm, env_param, "bound_recv");

    // The wrapped method's real params start at thunk param index 1 — same
    // shift as codegen_get_func_thunk, plus the receiver prepended.
    size_t np = stripped_type->data.function.param_count;
    LLVMValueRef* call_args = malloc(sizeof(LLVMValueRef) * (np + 1));
    if (!call_args) {
        if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
        return NULL;
    }
    call_args[0] = recv_arg;
    for (size_t i = 0; i < np; i++) call_args[i + 1] = LLVMGetParam(thunk, (unsigned)(i + 1));

    LLVMTypeRef ret_llvm = LLVMGetReturnType(thunk_ty);
    int is_void = LLVMGetTypeKind(ret_llvm) == LLVMVoidTypeKind;
    LLVMValueRef call = LLVMBuildCall2(codegen->builder, method_llvm_ty, named_method_fn,
                                       call_args, (unsigned)(np + 1), is_void ? "" : "bound_call");
    free(call_args);

    if (is_void) {
        LLVMBuildRetVoid(codegen->builder);
    } else {
        LLVMBuildRet(codegen->builder, call);
    }

    if (saved) LLVMPositionBuilderAtEnd(codegen->builder, saved);
    return thunk;
#endif
}
