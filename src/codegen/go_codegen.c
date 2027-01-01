// Lowers the go statement: the box of the arguments and the thunk.
#include "codegen.h"
#include "release_decision.h"
#include "types.h"
#include "src/codegen/alloc.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/instance_names.h"
#include "src/codegen/release_calls.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <stdio.h>
#include "src/codegen/statement_codegen_internal.h"

#if LLVM_AVAILABLE

static void go_box_push(GoBox* box, LLVMValueRef value, const char* dtor, const char* local) {
    box->items = xrealloc(box->items, (box->count + 1U) * sizeof(GoBoxItem));
    box->items[box->count].value = value;
    box->items[box->count].dtor = dtor;
    box->items[box->count].local = local;
    box->count++;
}

static LLVMTypeRef go_box_struct_type(LLVMContextRef ctx, const GoBox* box) {
    LLVMTypeRef* types = xcalloc(box->count, sizeof(LLVMTypeRef));
    for (size_t i = 0; i < box->count; i++) {
        types[i] = LLVMTypeOf(box->items[i].value);
    }
    LLVMTypeRef type = LLVMStructTypeInContext(ctx, types, (unsigned)box->count, 0);
    free(types);
    return type;
}

// Give the goroutine of `call` its own reference to every object that this
// function releases and that an argument may hold (issue #597).
//
// THE OTHER HALF OF RELEASE_OK for such a local: the plan approved a release
// that can run while the goroutine still reads, because this retain exists. So
// it walks the RECORDED release sites and not the arguments. A site that was
// never recorded has no release, and an argument alone cannot be retained: it
// can be a view with no header (`m[1:]`), a struct, or a borrowed value.
//
// The object comes from the local's slot, which holds the array that the
// argument was made from: conditions 6 and 7 refuse a local whose slot could
// have moved on, and an unexecuted declaration left NULL there.
//
// Runs after the arguments are evaluated and before goo_go. The goroutine can
// be finished before goo_go returns.
bool go_box_retain_held(CodeGenerator* codegen, const ASTNode* call, GoBox* box) {
    const FunctionInfo* fi = codegen->current_function_info;
    if (!fi) {
        return true;
    }
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef retain_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                             &ptr_ty, 1, 0);
    for (size_t i = 0; i < fi->arc_release_count; i++) {
        const ArcReleaseSite* site = &fi->arc_release_slots[i];
        if (!release_plan_go_call_holds(codegen_function_plan(codegen), call, site->name)) {
            continue;
        }
        LLVMValueRef addr = codegen_arc_site_object_addr(codegen, site);
        LLVMValueRef retain = LLVMGetNamedFunction(codegen->module, "goo_retain");
        if (!retain) retain = LLVMAddFunction(codegen->module, "goo_retain", retain_ty);
        if (!addr || !retain) {
            return false;   // the release exists, so a missing retain is a use after free
        }
        LLVMValueRef obj = LLVMBuildLoad2(codegen->builder, ptr_ty, addr, "go.held.obj");
        LLVMBuildCall2(codegen->builder, retain_ty, retain, &obj, 1, "");
        go_box_push(box, obj, site->dtor, site->name);
        if (getenv("GOO_ARC_DEBUG")) {
            fprintf(stderr, "[arc] %s: a go call holds %s\n", fi->name, site->name);
        }
    }
    return true;
}

// ---- The instance that a `go` call of a specialized function targets ----

// The type arguments of `call` under the substitution that codegen is in. The
// caller frees the array. NULL if it cannot be allocated.
static Type** go_concrete_type_args(CodeGenerator* codegen, const CallExprNode* call) {
    Type** concrete_args = malloc(sizeof(Type*) * call->type_arg_count);
    if (!concrete_args) {
        return NULL;
    }
    for (size_t i = 0; i < call->type_arg_count; i++) {
        concrete_args[i] = type_substitute(call->type_args[i],
            codegen->active_subst, codegen->active_subst_n);
    }
    return concrete_args;
}

// The function value of the instance `inst` of the generic function `name`.
static ValueInfo* go_instance_value(TypeChecker* checker, const char* name, LLVMValueRef inst,
                                    Type** concrete_args, size_t count) {
    Variable* gvar = type_checker_lookup_variable(checker, name);
    Type* concrete_sig = gvar ? type_substitute(gvar->type, concrete_args, count) : NULL;
    return value_info_new(name, inst, concrete_sig);
}

// Type arguments and comptime values. `*out` stays NULL if there is no instance.
static bool go_combined_instance(CodeGenerator* codegen, TypeChecker* checker,
                                 const CallExprNode* call, const IdentifierNode* gid,
                                 ValueInfo** out) {
    Type** concrete_args = go_concrete_type_args(codegen, call);
    if (!concrete_args) {
        return false;
    }
    char* sym = codegen_mangle_combined_instance(gid->name, concrete_args,
        call->type_arg_count, call->comptime_value_args,
        call->comptime_value_arg_count);
    LLVMValueRef inst = sym ? LLVMGetNamedFunction(codegen->module, sym) : NULL;
    free(sym);
    if (inst) {
        *out = go_instance_value(checker, gid->name, inst, concrete_args, call->type_arg_count);
    }
    free(concrete_args);
    return true;
}

// Type arguments only. `*out` stays NULL if there is no instance.
static bool go_generic_instance(CodeGenerator* codegen, TypeChecker* checker,
                                const CallExprNode* call, const IdentifierNode* gid,
                                ValueInfo** out) {
    Type** concrete_args = go_concrete_type_args(codegen, call);
    if (!concrete_args) {
        return false;
    }
    char* sym = codegen_mangle_instance(gid->name, concrete_args, call->type_arg_count);
    LLVMValueRef inst = LLVMGetNamedFunction(codegen->module, sym);
    free(sym);
    if (inst) {
        *out = go_instance_value(checker, gid->name, inst, concrete_args, call->type_arg_count);
    }
    free(concrete_args);
    return true;
}

// Comptime value params Task 3 (fix round 2): `go fill(4, 10)` must
// dispatch to the monomorphized instance symbol (`fill__n4`), never the
// bare name — a plain comptime-param function's template is never
// emitted under its bare name, so codegen_resolve_callee would
// fail with a misleading "Undefined identifier 'fill'". The go
// statement's call was type-checked (type_check_go_stmt), so
// comptime_value_args is established and captured per ast.h's
// invariant. The instance value is a real LLVM function
// (LLVMIsAFunction holds), so the arg-boxing/thunk path handles
// it like any other direct top-level callee — the comptime argument
// stays an ordinary boxed parameter at the call boundary (it is a
// constant only INSIDE the specialized body). Returns NULL if there is
// no instance.
static ValueInfo* go_comptime_instance(CodeGenerator* codegen, TypeChecker* checker,
                                       const CallExprNode* call) {
    const IdentifierNode* cid = (const IdentifierNode*)call->function;
    char* csym = codegen_mangle_comptime_instance(cid->name,
        call->comptime_value_args, call->comptime_value_arg_count);
    LLVMValueRef inst = csym ? LLVMGetNamedFunction(codegen->module, csym) : NULL;
    free(csym);
    if (!inst) {
        return NULL;
    }
    Variable* cvar = type_checker_lookup_variable(checker, cid->name);
    return value_info_new(cid->name, inst, cvar ? cvar->type : NULL);
}

// Comptime+generic composition (sub-project 2, Task 3): `go` targets a
// monomorphized instance's mangled symbol exactly like an ordinary call
// site (codegen_generate_call_expr, call_codegen.c) — a template is
// never emitted under its bare name for ANY axis that specializes it, so
// codegen_resolve_callee would misreport "Undefined identifier".
// This mirrors call_codegen's three-way (combined / generic-only /
// comptime-only) byte-for-byte, one call-site type over: the generic-only
// case is NEW here (pre-existing gap — `go GenericFn(...)` previously had
// no rewiring at all, only the comptime-only case existed), added
// as required substrate for the combined case. `call->function` is
// guaranteed non-NULL by the AST_CALL_EXPR check of the caller, but each
// branch still guards it defensively like the pre-existing comptime-only
// arm did.
// `*out` stays NULL when the call names no instance. False on an
// allocation failure.
static bool go_resolve_instance(CodeGenerator* codegen, TypeChecker* checker,
                                const CallExprNode* call, ValueInfo** out) {
    const IdentifierNode* gid = codegen_call_ident_callee(call->function);
    if (call->type_arg_count > 0 && call->comptime_value_arg_count > 0 && gid) {
        return go_combined_instance(codegen, checker, call, gid, out);
    }
    if (call->type_arg_count > 0 && gid) {
        return go_generic_instance(codegen, checker, call, gid, out);
    }
    if (call->comptime_value_arg_count > 0 && call->function &&
        call->function->type == AST_IDENTIFIER) {
        *out = go_comptime_instance(codegen, checker, call);
    }
    return true;
}

// ---- The spawn ----

// `void(*)(void*)`, the entry that the runtime goo_go demands.
static LLVMTypeRef go_thunk_type(LLVMContextRef ctx) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    return LLVMFunctionType(LLVMVoidTypeInContext(ctx), &void_ptr_type, 1, 0);
}

// `goo_go(entry, arg)`.
void emit_goo_go(CodeGenerator* codegen, LLVMValueRef entry, LLVMValueRef arg) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef thunk_ty = go_thunk_type(codegen->context);
    LLVMTypeRef goo_go_params[] = { LLVMPointerType(thunk_ty, 0), void_ptr_type };
    LLVMTypeRef goo_go_type = LLVMFunctionType(void_ptr_type, goo_go_params, 2, 0);
    LLVMValueRef goo_go_func = LLVMGetNamedFunction(codegen->module, "goo_go");
    if (!goo_go_func) {
        goo_go_func = LLVMAddFunction(codegen->module, "goo_go", goo_go_type);
    }
    LLVMValueRef spawn_args[] = { entry, arg };
    LLVMBuildCall2(codegen->builder, goo_go_type, goo_go_func, spawn_args, 2, "");
}

// Task 3: `go <zero-arg VOID function value>()`. The universal
// fat-pointer pair `{fn_ptr, env_ptr}` (call_codegen.c's
// representation for every non-direct function value, including a
// func literal's captured closure) is EXACTLY the runtime's
// required `void(*)(void*)` goroutine-thunk shape whenever the
// callee takes zero arguments and returns nothing: extract fn_ptr/
// env_ptr and spawn `goo_go(fn_ptr, env_ptr)` directly — no boxing,
// no per-call-site thunk synthesis needed (unlike the named-
// function path, which exists to ADAPT an arbitrary
// signature to that same shape). A captured variable's slot was
// already heap-promoted at its declaration site (Task 2), so it
// safely outlives this frame across the goroutine boundary.
//
// Go itself discards a go-statement's call result, so a non-void
// callee is rejected rather than silently dropping the value (see
// also `go vet`'s unused-result-style diagnostics for discarded
// calls). An argument-carrying value/literal target is a distinct,
// separately out-of-scope case (needs either boxing this
// representation's env alongside the arg box, or wrapping in an
// adapter thunk) — rejected with its own message; capturing the
// values into the closure instead is the workaround today.
static int go_function_value(CodeGenerator* codegen, const ASTNode* stmt,
                             const CallExprNode* call, const ValueInfo* func_val) {
    if (call->args) {
        codegen_error(codegen, stmt->pos,
                      "go with argument-carrying function values is not "
                      "yet supported; capture the values instead");
        return 0;
    }

    Type* callee_type = func_val->goo_type;
    if (!callee_type || callee_type->kind != TYPE_FUNCTION ||
        !callee_type->data.function.return_type ||
        callee_type->data.function.return_type->kind != TYPE_VOID) {
        codegen_error(codegen, stmt->pos,
                      "go: only void-returning function values are "
                      "supported (the result would be discarded)");
        return 0;
    }

    // codegen_generate_selector_expr / codegen_generate_index_expr (and
    // an identifier naming a local var/param) return a func-typed
    // field/element/slot as its ADDRESS (is_lvalue=1) — load the pair
    // through the goo type before extracting, mirroring the general
    // indirect-call site (call_codegen.c). A func literal's value
    // (is_lvalue=0, the common `go func(){...}()` shape) is already the
    // pair itself and needs no load.
    LLVMValueRef pair_val = func_val->llvm_value;
    if (func_val->is_lvalue) {
        LLVMTypeRef pair_ty = codegen_type_to_llvm(codegen, callee_type);
        if (!pair_ty) {
            codegen_error(codegen, stmt->pos,
                          "internal: cannot lower go target's function-value type");
            return 0;
        }
        pair_val = LLVMBuildLoad2(codegen->builder, pair_ty, pair_val, "go_funcval_load");
    }

    LLVMValueRef fn_ptr  = LLVMBuildExtractValue(codegen->builder, pair_val, 0, "go_funcval_fn");
    LLVMValueRef env_ptr = LLVMBuildExtractValue(codegen->builder, pair_val, 1, "go_funcval_env");
    emit_goo_go(codegen, fn_ptr, env_ptr);
    return 1;
}

// Evaluate the call arguments (in the caller's block), with the conversions
// of a plain call. Each one is a value, taken now (Go semantics). A variadic
// pack is on the heap, because the goroutine can live longer than this
// function. The box also keeps the objects that only this statement holds, with one
// more reference each. The caller owns box->items, also after a failure.
static bool go_collect_box(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                           const ValueInfo* func_val, GoBox* box) {
    const GoStmtNode* go_stmt = (const GoStmtNode*)stmt;
    CallExprNode* call = (CallExprNode*)go_stmt->call;
    LLVMValueRef* args = NULL;
    size_t argc = 0;
    if (!codegen_hold_args(codegen, checker, call) ||
        !codegen_emit_call_args(codegen, checker, call, func_val->goo_type, &args, &argc)) {
        return false;
    }
    for (size_t i = 0; i < argc; i++) {
        go_box_push(box, args[i], NULL, NULL);
    }
    free(args);
    box->arg_count = box->count;
    if (!go_box_retain_held(codegen, go_stmt->call, box)) {
        codegen_error(codegen, stmt->pos,
                      "internal: cannot retain the arguments of a go statement");
        return false;
    }
    return true;
}

// Heap-box the values. Returns null when there is nothing to carry, and then
// leaves `*box_struct` as it was.
static LLVMValueRef go_box_store(CodeGenerator* codegen, const GoBox* box,
                                 LLVMTypeRef* box_struct) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef boxed = LLVMConstNull(void_ptr_type);
    if (box->count == 0) {
        return boxed;
    }
    *box_struct = go_box_struct_type(codegen->context, box);

    LLVMValueRef box_size = LLVMSizeOf(*box_struct);  // i64 target-size constant
    boxed = codegen_emit_alloc(codegen, box_size, ALLOC_KIND_DEFAULT, NULL);

    for (size_t i = 0; i < box->count; i++) {
        LLVMValueRef field = LLVMBuildStructGEP2(codegen->builder, *box_struct, boxed,
                                                 (unsigned)i, "go_arg_ptr");
        LLVMBuildStore(codegen->builder, box->items[i].value, field);
    }
    return boxed;
}

// In the thunk: load the values from the box and call the real function. The
// values in `box` become the thunk's own loads, not the caller's.
static void go_thunk_call(CodeGenerator* codegen, LLVMValueRef callee, LLVMValueRef box_param,
                          LLVMTypeRef box_struct, GoBox* box) {
    // One more than the values: `go f()` has none, and calloc(0) may answer NULL. The
    // call takes only the first arg_count of them.
    LLVMValueRef* call_args = xcalloc(box->count + 1U, sizeof(LLVMValueRef));
    for (size_t i = 0; i < box->count; i++) {
        LLVMValueRef field = LLVMBuildStructGEP2(codegen->builder, box_struct, box_param,
                                                 (unsigned)i, "ld_arg_ptr");
        LLVMTypeRef fty = LLVMStructGetTypeAtIndex(box_struct, (unsigned)i);
        call_args[i] = LLVMBuildLoad2(codegen->builder, fty, field, "ld_arg");
        box->items[i].value = call_args[i];
    }
    // Call the real function; any return value is discarded (Go semantics).
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(callee), callee, call_args,
                   (unsigned)box->arg_count, "");
    free(call_args);
}

// `goo_free(cell)`, for the heap cell that carried the values to the goroutine.
void go_emit_free(CodeGenerator* codegen, LLVMValueRef cell) {
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef free_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                           &void_ptr_type, 1, 0);
    LLVMValueRef free_fn = LLVMGetNamedFunction(codegen->module, "goo_free");
    if (!free_fn) {
        free_fn = LLVMAddFunction(codegen->module, "goo_free", free_ty);
    }
    LLVMBuildCall2(codegen->builder, free_ty, free_fn, &cell, 1, "");
}

// In the thunk, after the call: drop the held references and free the box.
static void go_thunk_cleanup(CodeGenerator* codegen, LLVMValueRef box_param, const GoBox* box) {
    // The function kept nothing (ESCAPE_REASON_GO_SHARED), so the goroutine's
    // references end here. A failed release is a leak, never a free too many.
    for (size_t i = box->arg_count; i < box->count; i++) {
        (void)codegen_call_release(
            codegen, box->items[i].value, box->items[i].dtor,
            (ReleaseNote){ .kind = RELEASE_GOROUTINE_BOX, .local = box->items[i].local });
    }

    if (box->count > 0) {
        go_emit_free(codegen, box_param);
    }
}

void go_thunk_name(char* name, size_t size) {
    static unsigned thunk_counter = 0;
    snprintf(name, size, "__goo_thunk_%u", thunk_counter++);
}

// Emit the per-call-site thunk in its own function, saving/restoring the
// shared builder's insert position so the caller's IR stream is untouched.
static LLVMValueRef go_emit_thunk(CodeGenerator* codegen, LLVMValueRef callee,
                                  LLVMTypeRef box_struct, GoBox* box) {
    char thunk_name[32];
    go_thunk_name(thunk_name, sizeof(thunk_name));

    LLVMValueRef thunk_fn = LLVMAddFunction(codegen->module, thunk_name,
                                            go_thunk_type(codegen->context));
    LLVMSetLinkage(thunk_fn, LLVMInternalLinkage);

    LLVMBasicBlockRef saved_block = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef thunk_entry =
        LLVMAppendBasicBlockInContext(codegen->context, thunk_fn, "entry");
    LLVMPositionBuilderAtEnd(codegen->builder, thunk_entry);

    LLVMValueRef box_param = LLVMGetParam(thunk_fn, 0);  // i8*
    go_thunk_call(codegen, callee, box_param, box_struct, box);
    go_thunk_cleanup(codegen, box_param, box);
    LLVMBuildRetVoid(codegen->builder);

    // Back to the caller's block to emit the spawn.
    LLVMPositionBuilderAtEnd(codegen->builder, saved_block);
    return thunk_fn;
}

// Is this a call of a selector of a package, `fmt.Println(x)`? The package has no
// value, and the function can have none: the code of many of them is generated in
// place.
static bool call_is_of_package(const CallExprNode* call) {
    if (!call->function || call->function->type != AST_SELECTOR_EXPR) {
        return false;
    }
    const ASTNode* base = ((const SelectorExprNode*)call->function)->expr;
    return base && base->node_type && base->node_type->kind == TYPE_PACKAGE;
}

// A direct top-level function: box the arguments, and spawn a thunk that calls it.
static int go_named_function(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                             const ValueInfo* func_val) {
    GoBox box = {0};
    if (!go_collect_box(codegen, checker, stmt, func_val, &box)) {
        free(box.items);
        return 0;
    }
    LLVMTypeRef box_struct = NULL;
    LLVMValueRef boxed = go_box_store(codegen, &box, &box_struct);
    LLVMValueRef thunk_fn = go_emit_thunk(codegen, func_val->llvm_value, box_struct, &box);
    free(box.items);
    emit_goo_go(codegen, thunk_fn, boxed);
    return 1;
}
#endif

int codegen_generate_go_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for go statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_GO_STMT) {
        return 0;
    }

    // `go f(a, b)` lowers to: heap-box the evaluated arguments into an anonymous
    // struct, generate a per-call-site thunk `void __goo_thunk_N(i8*)` that
    // unboxes the args, calls the real function, releases the references that the
    // box holds for the goroutine, frees the box, and returns; then
    // spawn the goroutine with goo_go(thunk, box). The runtime goo_go demands a
    // uniform void(*)(void*) entry, so the thunk adapts the user function's
    // arbitrary signature. All LLVM types are built in codegen->context (the
    // same context fix M7 applied to channels) so the module verifies.
    GoStmtNode* go_stmt = (GoStmtNode*)stmt;
    if (go_stmt->call->type != AST_CALL_EXPR) {
        codegen_error(codegen, stmt->pos, "Go statement must contain a function call");
        return 0;
    }
    CallExprNode* call = (CallExprNode*)go_stmt->call;

    if (call_is_of_package(call)) {
        return go_package_function(codegen, checker, stmt, call);
    }

    ValueInfo* func_val = NULL;
    if (!go_resolve_instance(codegen, checker, call, &func_val)) {
        return 0;
    }
    // Resolve the target function value and its type. Task 2 (universal
    // fat-pointer function values): MUST go through codegen_resolve_callee
    // (call_codegen.c), NOT codegen_generate_expression directly. A bare
    // identifier naming an unshadowed top-level function must resolve to
    // the BARE LLVM global here — the M8 LLVMIsAFunction check right below
    // requires it. Calling codegen_generate_expression directly would hit
    // codegen_generate_identifier's fat-pointer VALUE-wrapping fallback for
    // ANY bare function name, breaking every `go namedFunc(...)` golden.
    // This keeps the arg-boxing path byte-for-byte unchanged for the
    // one shape it supports; anything else still yields a function VALUE
    // and is still cleanly rejected by the LLVMIsAFunction check (pre-Task-2
    // this could crash instead — see the Task 2 report's crash-site #1).
    if (!func_val) {
        func_val = codegen_resolve_callee(codegen, checker, call->function);
    }
    if (!func_val) {
        return 0;
    }
    LLVMValueRef callee = func_val->llvm_value;

    // M8 restriction (relaxed by Task 3): a direct top-level function
    // target calls unconditionally unchanged via the arg-boxing/thunk path.
    // Anything else — a func literal or a local
    // variable/param/selector/index holding a function VALUE — is handled
    // by the shape-equivalence spawn instead of being rejected
    // outright (bound methods still fall through to codegen_resolve_
    // callee's own "not found" error before ever reaching here — see the
    // task report).
    int ok;
    if (!callee || !LLVMIsAFunction(callee)) {
        ok = go_function_value(codegen, stmt, call, func_val);
    } else {
        ok = go_named_function(codegen, checker, stmt, func_val);
    }
    value_info_free(func_val);
    return ok;
#endif
}
