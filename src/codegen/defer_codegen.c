// Lowers the defer statement: the record of the call and its thunk. A `go`
// statement of a package function uses the same record.
#include "codegen.h"
#include "types.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/defer_frame.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/instance_names.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <stdio.h>
#include "src/codegen/statement_codegen_internal.h"

// Defined in src/types/type_checker.c. Registers a synthetic defer-snapshot
// binding so the deferred call re-type-checked at function exit resolves its
// rewritten `__goo_deferN_argM` arguments instead of erroring. Forward-declared
// here (rather than in the shared types.h) to keep this change scoped.
void type_checker_declare_synthetic(TypeChecker* checker, const char* name, Type* type);

#if LLVM_AVAILABLE

// Defer statement codegen (P3.4, #528): called once per LEXICAL defer
// statement (per codegen pass). Snapshots the receiver/args at
// the CURRENT insert point (defer-TIME evaluation, Go semantics — NOT
// entry-hoisted, so a loop body re-runs this on every iteration and each
// dynamic execution captures its own values), stores them in an env cell,
// synthesizes a private per-statement thunk that unpacks the
// env and re-emits the original call, and pushes {thunk, env, env_heap} onto
// this function's defer frame. Executing this statement at runtime IS
// the registration, so LIFO + per-iteration snapshots fall out for free.
//
// WHERE THE ENV LIVES. When no defer of the function can run twice in one call
// (fi->defer_inline_env: no loop, no goto) the env is an entry-block alloca of
// THIS function: no allocation, and each active call of a recursive function
// has its own slot. Otherwise it is a goo_alloc'd cell that goo_defer_run
// frees. The push records which one, so the runtime never frees a stack slot.
//
// The thunk body reuses codegen_generate_expression on the ORIGINAL call
// AST node (transient-splice-and-restore, exactly like
// the old inline-emission path did — the splice must be transactional, because
// the call node is shared template AST) rather
// than hand-rolling a raw LLVMBuildCall2: that is what makes this path
// correct for every call shape — builtins
// like fmt.Println, user functions, methods — for free, instead of
// reimplementing call_codegen.c's builtin/method/vararg resolution here.
//
// CALLEE SNAPSHOT (review 2026-07-10): a callee that is itself a VALUE — a
// func literal (capturing or not), a local variable holding a func value, a
// method value, a call returning a func — cannot be re-emitted inside the
// thunk: re-emission would resolve it against the OUTER function's
// allocas/instructions (codegen's value table is flat), producing LLVM's
// "Referring to an instruction in another function" verifier ICE. Go's own
// rule decides the fix ("each time a defer statement executes, the function
// value and parameters are evaluated as usual and saved anew"): the callee
// is just one more defer-time value, so it is snapshotted into the env like
// any argument — evaluated NOW in the outer function (it lowers to the
// universal {fn_ptr, env_ptr} funcval pair; TYPE_FUNCTION's LLVM lowering,
// type_mapping.c), stored as the env's leading field, and rebound in the
// thunk to a synthetic identifier spliced into call->function for the
// emission — call_codegen's indirect-funcval path then handles the actual
// call (nil check, env-first ABI, variadic packing) unchanged. Callees that
// resolve to module-global symbols from any function (package selectors,
// named top-level functions, method selectors — the receiver, not the
// method, is the value there) keep the plain re-emit, which also keeps the
// the exact capability envelope the inline emission had for them.

// What one defer statement of `call` stores when it runs. The callee, when it
// is stored, is the first value, or else the receiver, when it is stored; the
// arguments follow. Owns vals, types and field_types: defer_snapshot_free
// releases the three.
//
// A `go` statement of a package function uses it too: that call also runs later, in
// a thunk that emits the original call.
typedef struct {
    CallExprNode* call;
    const char* statement;     // "defer" or "go", for a message
    size_t number;             // in the names of the synthetic identifiers
    ASTNode* callee;           // the callee expression to store, or NULL
    ASTNode* recv;             // the receiver expression to store, or NULL
    size_t total;              // the count of stored values
    LLVMValueRef* vals;
    Type** types;
    LLVMTypeRef* field_types;  // the fields of env_ty
    LLVMTypeRef env_ty;        // NULL when total is 0
    LLVMValueRef env_ptr;
    int env_heap;              // the environment is a heap cell, and not in the frame
    bool thunk_frees_env;      // else goo_defer_run frees it
} DeferSnapshot;

static void defer_snapshot_free(DeferSnapshot* snap) {
    free(snap->field_types);
    free(snap->vals);
    free(snap->types);
}

// Set the callee or the receiver that the statement must store, or neither.
//
// Receiver detection: `defer x.m(args)` snapshots the selector base at defer-time
// UNLESS it's a package selector (fmt.Println) whose base has no
// runtime value.
//
// snap->callee: non-NULL when the callee itself must be snapshotted (see
// the CALLEE SNAPSHOT doc block above). Mutually exclusive with
// snap->recv by construction — a selector callee takes the recv arm, a
// non-selector callee the value-classification arm.
static void defer_choose_snapshot(CodeGenerator* codegen, DeferSnapshot* snap) {
    CallExprNode* call = snap->call;
    const IdentifierNode* named = codegen_call_ident_callee(call->function);
    if (call->function && call->function->type == AST_SELECTOR_EXPR) {
        ASTNode* base = ((SelectorExprNode*)call->function)->expr;
        if (base && base->node_type && base->node_type->kind != TYPE_PACKAGE) {
            snap->recv = base;
        }
        return;
    }
    if (named && ((call->function->type == AST_IDENTIFIER) || (call->type_arg_count > 0))) {
        // Identifier callee (bare `f(...)`, or Task C's explicit-
        // instantiation `f[int](...)`). The `call->type_arg_count > 0`
        // guard on the IndexExpr leg is load-bearing, not redundant: an
        // ORDINARY index expression callee (`arr[i]()`, calling a
        // function-slice element) is also IndexExpr-wrapping-an-identifier
        // shaped, and MUST still fall to the function-typed-expression arm
        // below to be snapshotted by VALUE (`arr` is a local whose slot
        // does not exist inside the thunk — re-emitting it there unsnapshotted
        // is exactly the "instruction in another function" ICE the CALLEE
        // SNAPSHOT doc block above warns about) — only a checker-validated
        // explicit generic instantiation ever sets call->type_arg_count > 0
        // this way, and codegen_call_ident_callee unwraps straight to the
        // base identifier without evaluating anything.
        //
        // A NAMED top-level function is not in codegen's value table (it
        // lives in the type-checker's function registry and resolves to a
        // module-global symbol from any function — safe to re-emit in the
        // thunk, including the explicit-instantiation shape, which
        // call_codegen's own mirrored dispatch resolves identically to a
        // bare call). A value-table hit whose type is a function is a
        // func-typed local/param — a value that must be snapshotted; a
        // generic function is never such a local (is_generic is set only
        // for a top-level FuncDecl, declare_function_signature), so this
        // lookup always misses for an explicit-instantiation callee.
        ValueInfo* cv = codegen_lookup_value(codegen, named->name);
        if (cv && cv->goo_type && cv->goo_type->kind == TYPE_FUNCTION) {
            snap->callee = call->function;
        }
        return;
    }
    if (call->function && call->function->node_type &&
        call->function->node_type->kind == TYPE_FUNCTION) {
        // Any other function-typed callee expression: func literal
        // (capturing or not), call returning a func, indexed func slot, ...
        snap->callee = call->function;
    }
}

// A text literal stays in the call, and the statement does not store it. Its value is
// always the same, and the lowering of Printf reads its format from the literal: it
// cannot read it from the synthetic identifier of a stored value.
static bool defer_arg_stays(const ASTNode* arg) {
    return arg->type == AST_LITERAL && ((const LiteralNode*)arg)->literal_type == TOKEN_STRING;
}

// The value of an operand that a defer statement stores, loaded when the
// operand is an lvalue of a known type. Frees `info`.
static LLVMValueRef defer_take_value(CodeGenerator* codegen, ValueInfo* info, Type* type,
                                     const char* name) {
    LLVMValueRef value = info->llvm_value;
    if (info->is_lvalue && type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, type);
        if (lt) {
            value = LLVMBuildLoad2(codegen->builder, lt, value, name);
        }
    }
    value_info_free(info);
    return value;
}

// Evaluate the callee to its funcval pair (Go: the function value is evaluated
// when the defer statement executes). A capturing literal builds its capture
// env HERE, in the outer function, where the captured slots are legal to
// reference.
static bool defer_store_callee(CodeGenerator* codegen, TypeChecker* checker, DeferSnapshot* snap) {
    ValueInfo* cvv = codegen_generate_expression(codegen, checker, snap->callee);
    if (!cvv) {
        codegen_error(codegen, snap->callee->pos, "failed to evaluate deferred callee");
        return false;
    }
    Type* ct = cvv->goo_type ? cvv->goo_type : snap->callee->node_type;
    LLVMValueRef cval = defer_take_value(codegen, cvv, ct, "sdefer_fn");
    if (!ct || ct->kind != TYPE_FUNCTION) {
        codegen_error(codegen, snap->callee->pos,
                      "internal: deferred callee did not resolve to a function type");
        return false;
    }
    snap->vals[0] = cval;
    snap->types[0] = ct;
    return true;
}

static bool defer_store_receiver(CodeGenerator* codegen, TypeChecker* checker,
                                 DeferSnapshot* snap) {
    ValueInfo* rv = codegen_generate_expression(codegen, checker, snap->recv);
    if (!rv) {
        codegen_error(codegen, snap->recv->pos, "failed to evaluate defer receiver");
        return false;
    }
    Type* rt = rv->goo_type;
    snap->vals[0] = defer_take_value(codegen, rv, rt, "sdefer_recv");
    snap->types[0] = rt;
    return true;
}

static bool defer_store_args(CodeGenerator* codegen, TypeChecker* checker, DeferSnapshot* snap) {
    size_t idx = (snap->callee || snap->recv) ? 1 : 0;
    for (ASTNode* a = snap->call->args; a; a = a->next) {
        if (defer_arg_stays(a)) {
            continue;
        }
        ValueInfo* av = codegen_generate_expression(codegen, checker, a);
        if (!av) {
            codegen_error(codegen, a->pos, "failed to evaluate %s argument", snap->statement);
            return false;
        }
        Type* gt = av->goo_type;
        LLVMValueRef val = defer_take_value(codegen, av, gt, "sdefer_arg");
        GOO_ASSERT(idx < snap->total);
        snap->vals[idx] = val;
        snap->types[idx] = gt;
        idx++;
    }
    return true;
}

// Evaluate every snapshot value now, in ORIGINAL-function context, at
// the current (possibly loop-body) insert point. `pos` is that of the statement.
static bool defer_store_values(CodeGenerator* codegen, TypeChecker* checker, Position pos,
                               DeferSnapshot* snap) {
    size_t argc = 0;
    for (const ASTNode* a = snap->call->args; a; a = a->next) {
        argc += defer_arg_stays(a) ? 0 : 1;
    }
    snap->total = argc + (snap->recv ? 1 : 0) + (snap->callee ? 1 : 0);

    snap->vals = snap->total ? calloc(snap->total, sizeof(LLVMValueRef)) : NULL;
    snap->types = snap->total ? calloc(snap->total, sizeof(Type*)) : NULL;
    if (snap->total && (!snap->vals || !snap->types)) {
        codegen_error(codegen, pos, "out of memory snapshotting defer args");
        return false;
    }

    if (!codegen_hold_calls(codegen, checker, snap->callee ? snap->callee : snap->recv) ||
        !codegen_hold_args(codegen, checker, snap->call)) {
        return false;
    }

    if (snap->callee && !defer_store_callee(codegen, checker, snap)) {
        return false;
    }
    if (snap->recv && !defer_store_receiver(codegen, checker, snap)) {
        return false;
    }
    return defer_store_args(codegen, checker, snap);
}

// The env struct type: one field per stored value, receiver first, in the
// order the values were evaluated.
static bool defer_env_type(CodeGenerator* codegen, Position pos, DeferSnapshot* snap) {
    snap->field_types = malloc(sizeof(LLVMTypeRef) * snap->total);
    if (!snap->field_types) {
        codegen_error(codegen, pos, "out of memory building defer env type");
        return false;
    }
    for (size_t i = 0; i < snap->total; i++) {
        snap->field_types[i] = snap->types[i] ? codegen_type_to_llvm(codegen, snap->types[i])
                                              : LLVMTypeOf(snap->vals[i]);
        if (!snap->field_types[i]) {
            codegen_error(codegen, pos, "internal: failed to lower defer snapshot type");
            return false;
        }
    }
    snap->env_ty = LLVMStructTypeInContext(codegen->context, snap->field_types,
                                           (unsigned)snap->total, 0);
    return true;
}

// Place one instance of the env: an alloca of this function for a defer that
// runs at most once per call, else a heap cell (goo_alloc via
// codegen_emit_alloc — the same allocator method values' bound-receiver cell
// uses, composite_codegen.c).
static bool defer_place_env(CodeGenerator* codegen, Position pos, DeferSnapshot* snap) {
    if (!snap->env_heap) {
        // Guardrail: an inline slot holds ONE execution. A loop frame here
        // means the pre-pass missed a container, and a second iteration
        // would overwrite the env of the first.
        for (int li = 0; li < codegen->cfctx.loop_depth; li++) {
            if (codegen->cfctx.loop_is_loop[li]) {
                codegen_error(codegen, pos,
                              "internal: defer in a loop took the inline env "
                              "(defer pre-pass coverage bug, see defer_prepass_walk)");
                return false;
            }
        }
        snap->env_ptr = codegen_create_entry_alloca(codegen, snap->env_ty, "defer_env");
    } else {
        LLVMValueRef size = LLVMSizeOf(snap->env_ty);
        snap->env_ptr = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, NULL);
    }
    if (!snap->env_ptr) {
        codegen_error(codegen, pos, "internal: failed to allocate defer env");
        return false;
    }
    return true;
}

// Make the env and store each value in it. A zero-arg, zero-receiver defer
// (e.g. `defer cleanup()`) needs no env at all — NULL, and the thunk ignores
// its env param.
static bool defer_build_env(CodeGenerator* codegen, Position pos, DeferSnapshot* snap) {
    if (snap->total == 0) {
        snap->env_heap = 0;
        snap->env_ptr = LLVMConstNull(LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0));
        return true;
    }
    if (!defer_env_type(codegen, pos, snap) || !defer_place_env(codegen, pos, snap)) {
        return false;
    }
    for (size_t i = 0; i < snap->total; i++) {
        LLVMValueRef field = LLVMBuildStructGEP2(codegen->builder, snap->env_ty, snap->env_ptr,
                                                 (unsigned)i, "sdefer_env_field");
        LLVMBuildStore(codegen->builder, snap->vals[i], field);
    }
    return true;
}

// The state of the code generator and of the checker that the emission of a
// thunk changes.
typedef struct {
    LLVMValueRef function;
    FunctionInfo* function_info;
    LLVMBasicBlockRef block;
    size_t vtab_start;
    Scope* scope;
    ControlFlowContext cfctx;
} DeferThunkSaved;

// The identifiers that stand for the stored values in the call that the thunk
// makes.
typedef struct {
    Position pos;
    ASTNode* callee;
    ASTNode* recv;
    ASTNode* args;
} DeferSynth;

// Save every piece of ambient state this nested emission touches
// (mirrors codegen_generate_func_lit's save/restore block exactly —
// function_codegen.c). Must happen BEFORE codegen_enter_function.
static void defer_thunk_save(CodeGenerator* codegen, const TypeChecker* checker,
                             DeferThunkSaved* saved) {
    saved->function = codegen->current_function;
    saved->function_info = codegen->current_function_info;
    saved->block = LLVMGetInsertBlock(codegen->builder);
    saved->vtab_start = codegen->value_table_function_start;
    saved->scope = checker->current_scope;
    cfctx_save(&saved->cfctx, &codegen->cfctx);
    codegen->cfctx.loop_depth = 0;
}

// Restore ambient state, mirror order of the save.
static void defer_thunk_restore(CodeGenerator* codegen, TypeChecker* checker,
                                FunctionInfo* thunk_fi, const DeferThunkSaved* saved) {
    scope_pop(checker);
    checker->current_scope = saved->scope;

    codegen_exit_function(codegen);
    function_info_free(thunk_fi);

    codegen->value_table_function_start = saved->vtab_start;
    codegen->current_function = saved->function;
    codegen->current_function_info = saved->function_info;
    if (saved->block) {
        codegen_set_insert_point(codegen, saved->block);
    }
    cfctx_restore(&codegen->cfctx, &saved->cfctx);
}

// Declare the synthetic name `nm` for the value in `slot`, in the value table
// and in the checker.
static void defer_declare_synth(CodeGenerator* codegen, TypeChecker* checker, const char* nm,
                                LLVMValueRef slot, Type* type) {
    ValueInfo* vi = value_info_new(nm, slot, type);
    if (vi) {
        vi->is_lvalue = 1;
        vi->is_initialized = 1;
        vscope_add(codegen, vi);
    }
    type_checker_declare_synthetic(checker, nm, type);
}

// Load env field `i` into a fresh entry alloca of the thunk.
static LLVMValueRef defer_load_field(CodeGenerator* codegen, const DeferSnapshot* snap, size_t i) {
    LLVMTypeRef field_llvm = snap->field_types[i];
    LLVMValueRef env_param = LLVMGetParam(codegen->current_function, 0);
    LLVMValueRef field_ptr = LLVMBuildStructGEP2(codegen->builder, snap->env_ty, env_param,
                                                 (unsigned)i, "sdefer_thunk_field");
    LLVMValueRef field_val =
        LLVMBuildLoad2(codegen->builder, field_llvm, field_ptr, "sdefer_thunk_load");
    LLVMValueRef slot = codegen_create_entry_alloca(codegen, field_llvm, "sdefer_thunk_slot");
    LLVMBuildStore(codegen->builder, field_val, slot);
    return slot;
}

// Bind env field `field` of the thunk to the synthetic identifier `nm`, and return a
// new identifier node for it.
static ASTNode* defer_synth_ident(CodeGenerator* codegen, TypeChecker* checker,
                                  const DeferSnapshot* snap, size_t field, const char* nm,
                                  Position pos) {
    LLVMValueRef slot = defer_load_field(codegen, snap, field);
    defer_declare_synth(codegen, checker, nm, slot, snap->types[field]);
    ASTNode* ident = (ASTNode*)ast_identifier_new(nm, pos);
    ident->node_type = snap->types[field];
    return ident;
}

// A second node for the literal `arg`, for the argument list of the thunk. It shares
// the text with the first node.
static ASTNode* defer_literal_copy(const ASTNode* arg) {
    LiteralNode* copy = xmalloc(sizeof(LiteralNode));
    *copy = *(const LiteralNode*)arg;
    copy->base.next = NULL;
    copy->base.tail = NULL;
    return (ASTNode*)copy;
}

// Unpack each env field into a fresh entry alloca inside the THUNK
// (codegen_create_entry_alloca now targets the entry block of the thunk, since
// codegen->current_function_info was just repointed at it), and bind a
// synthetic identifier to it: `__goo_defer<N>_recv`, `__goo_defer<N>_arg<M>`,
// or `__goo_defer<N>_fn` for a snapshotted callee. <N> is the number of the
// defer statement in its function, and <M> is the position of the argument.
// A snapshotted CALLEE binds as a func-typed lvalue, which is precisely the
// shape call_codegen's indirect-funcval arm expects — the spliced call of
// defer_thunk_call goes through the same nil-check + env-first indirect call
// any `f()` on a func-typed local takes.
static void defer_bind_synths(CodeGenerator* codegen, TypeChecker* checker,
                              const DeferSnapshot* snap, DeferSynth* synth) {
    char nm[64];
    size_t field = 0;
    if (snap->callee) {
        snprintf(nm, sizeof(nm), "__goo_defer%zu_fn", snap->number);
        synth->callee = defer_synth_ident(codegen, checker, snap, field++, nm, synth->pos);
    } else if (snap->recv) {
        snprintf(nm, sizeof(nm), "__goo_defer%zu_recv", snap->number);
        synth->recv = defer_synth_ident(codegen, checker, snap, field++, nm, synth->pos);
    }

    ASTNode** link = &synth->args;
    size_t position = 0;
    for (const ASTNode* a = snap->call->args; a; a = a->next) {
        if (defer_arg_stays(a)) {
            *link = defer_literal_copy(a);
        } else {
            snprintf(nm, sizeof(nm), "__goo_defer%zu_arg%zu", snap->number, position);
            *link = defer_synth_ident(codegen, checker, snap, field++, nm, synth->pos);
        }
        link = &(*link)->next;
        position++;
    }
}

// Splice the synthetic nodes into the ORIGINAL (shared template) call
// node for exactly this one emission, restoring the originals right
// after — same transactional pattern codegen_emit_deferred_calls uses,
// just performed once (at thunk-build time) instead of once per exit
// site, since the call is emitted exactly once here (inside the
// thunk), not re-emitted at every function exit. A snapshotted callee
// splices call->function itself (the whole callee expression is
// replaced by the synthetic identifier); a method receiver splices only
// the selector's base, leaving the selector node in place.
static void defer_thunk_call(CodeGenerator* codegen, TypeChecker* checker, CallExprNode* call,
                             const DeferSynth* synth) {
    ASTNode* saved_args = call->args;
    ASTNode* saved_fn = NULL;
    SelectorExprNode* sel = NULL;
    ASTNode* saved_recv = NULL;
    if (synth->callee) {
        saved_fn = call->function;
        call->function = synth->callee;
    } else if (synth->recv && call->function && call->function->type == AST_SELECTOR_EXPR) {
        sel = (SelectorExprNode*)call->function;
        saved_recv = sel->expr;
        sel->expr = synth->recv;
    }
    if (synth->args) {
        call->args = synth->args;
    }

    ValueInfo* result = codegen_generate_expression(codegen, checker, (ASTNode*)call);
    if (result) {
        value_info_free(result);
    }

    call->args = saved_args;
    if (synth->callee) {
        call->function = saved_fn;
    }
    if (sel) {
        sel->expr = saved_recv;
    }
}

// Synthesize the per-statement thunk `void @<thunk_name>(ptr env)` as its own
// LLVM function.
//
// Returns NULL after a message; the state of the code generator is then not
// restored.
static LLVMValueRef defer_build_thunk(CodeGenerator* codegen, TypeChecker* checker, Position pos,
                                      const char* thunk_name, const DeferSnapshot* snap) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef thunk_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    LLVMValueRef thunk_fn = LLVMAddFunction(codegen->module, thunk_name, thunk_ty);
    LLVMSetLinkage(thunk_fn, LLVMInternalLinkage);

    DeferThunkSaved saved;
    defer_thunk_save(codegen, checker, &saved);

    FunctionInfo* thunk_fi = function_info_new(thunk_name, thunk_fn, NULL);
    if (!thunk_fi) {
        codegen_error(codegen, pos, "out of memory building defer thunk");
        return NULL;
    }
    thunk_fi->entry_block = LLVMAppendBasicBlockInContext(ctx, thunk_fn, "entry");
    codegen_enter_function(codegen, thunk_fi);
    codegen_set_insert_point(codegen, thunk_fi->entry_block);

    scope_push(checker);
    checker->current_scope->is_function_boundary = 1;

    DeferSynth synth = {.pos = pos};
    defer_bind_synths(codegen, checker, snap, &synth);
    defer_thunk_call(codegen, checker, snap->call, &synth);

    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        if (snap->thunk_frees_env && snap->env_heap) {
            go_emit_free(codegen, LLVMGetParam(thunk_fn, 0));
        }
        LLVMBuildRetVoid(codegen->builder);
    }

    defer_thunk_restore(codegen, checker, thunk_fi, &saved);
    return thunk_fn;
}

// At most 4 defer statements, each run at most once: the entry goes
// straight into the frame's own array. The runtime push would be a
// call that costs more than the rest of a small deferred call.
static void defer_push_inline(CodeGenerator* codegen, const FunctionInfo* fi, LLVMValueRef thunk_fn,
                              LLVMValueRef env_ptr, LLVMValueRef env_heap_val) {
    LLVMBuilderRef bld = codegen->builder;
    LLVMTypeRef frame_ty = codegen_get_defer_frame_type(codegen);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef len_p = LLVMBuildStructGEP2(bld, frame_ty, fi->defer_frame, 3, "defer_len_p");
    LLVMValueRef len = LLVMBuildLoad2(bld, i64_ty, len_p, "defer_len");
    LLVMValueRef inl =
        LLVMBuildStructGEP2(bld, frame_ty, fi->defer_frame, 5, "defer_inline_p");
    LLVMValueRef gep_idx[] = { LLVMConstInt(i64_ty, 0, 0), len };
    LLVMValueRef slot = LLVMBuildInBoundsGEP2(bld, LLVMStructGetTypeAtIndex(frame_ty, 5), inl,
                                              gep_idx, 2, "defer_slot");
    LLVMTypeRef entry_ty = LLVMGetElementType(LLVMStructGetTypeAtIndex(frame_ty, 5));
    LLVMBuildStore(bld, thunk_fn, LLVMBuildStructGEP2(bld, entry_ty, slot, 0, "defer_fn_p"));
    LLVMBuildStore(bld, env_ptr, LLVMBuildStructGEP2(bld, entry_ty, slot, 1, "defer_env_p"));
    LLVMBuildStore(bld, env_heap_val, LLVMBuildStructGEP2(bld, entry_ty, slot, 2, "defer_heap_p"));
    LLVMBuildStore(bld, LLVMBuildAdd(bld, len, LLVMConstInt(i64_ty, 1, 0), "defer_len_next"),
                   len_p);
}

static void defer_push_runtime(CodeGenerator* codegen, const FunctionInfo* fi,
                               LLVMValueRef thunk_fn, LLVMValueRef env_ptr,
                               LLVMValueRef env_heap_val) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef push_params[] = { ptr_ty, ptr_ty, ptr_ty, LLVMInt32TypeInContext(ctx) };
    LLVMTypeRef push_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), push_params, 4, 0);
    LLVMValueRef push_fn = LLVMGetNamedFunction(codegen->module, "goo_defer_push");
    if (!push_fn) {
        push_fn = LLVMAddFunction(codegen->module, "goo_defer_push", push_ty);
    }
    LLVMValueRef push_args[] = { fi->defer_frame, thunk_fn, env_ptr, env_heap_val };
    LLVMBuildCall2(codegen->builder, push_ty, push_fn, push_args, 4, "");
}

// Back in the outer (original) function: push {thunk, env}. THIS call
// site is what runs once per dynamic execution (once per loop
// iteration), giving Go's per-iteration defer semantics — the thunk
// itself is emitted only once, at compile time.
static void defer_register(CodeGenerator* codegen, const FunctionInfo* fi, LLVMValueRef thunk_fn,
                           const DeferSnapshot* snap) {
    LLVMTypeRef i32_ty = LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef env_heap_val = LLVMConstInt(i32_ty, (unsigned long long)snap->env_heap, 0);
    // fi->deferred_count < 4 is a second bound on the same fact: the pre-pass
    // counts the defer statements of the body, and this counts the emissions.
    // A statement emitted more than the pre-pass counted falls to the runtime
    // push, which grows the array, so the direct store never writes past it.
    if (fi->defer_inline_push && fi->deferred_count < 4) {
        defer_push_inline(codegen, fi, thunk_fn, snap->env_ptr, env_heap_val);
    } else {
        defer_push_runtime(codegen, fi, thunk_fn, snap->env_ptr, env_heap_val);
    }
}

static int codegen_generate_defer_stmt_stack(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* stmt, FunctionInfo* fi,
                                             CallExprNode* call) {
    if (!fi->defer_frame) {
        codegen_error(codegen, stmt->pos, "internal: function has no defer frame");
        return 0;
    }

    DeferSnapshot snap = {.call = call, .statement = "defer", .number = fi->deferred_count,
                          .env_heap = !fi->defer_inline_env};
    defer_choose_snapshot(codegen, &snap);

    if (!defer_store_values(codegen, checker, stmt->pos, &snap)) {
        defer_snapshot_free(&snap);
        return 0;
    }

    if (!defer_build_env(codegen, stmt->pos, &snap)) {
        defer_snapshot_free(&snap);
        return 0;
    }

    // `fi->deferred_count` counts the defer statements of the function, so every
    // thunk name is unique within this function, and fi->name is already unique
    // per instantiation (mangled per monomorphized instance), so the full thunk
    // symbol is unique module-wide too.
    char thunk_name[300];
    snprintf(thunk_name, sizeof(thunk_name), "%s.defer%zu_thunk",
             fi->name ? fi->name : "fn", fi->deferred_count);
    LLVMValueRef thunk_fn = defer_build_thunk(codegen, checker, stmt->pos, thunk_name, &snap);
    defer_snapshot_free(&snap);
    if (!thunk_fn) {
        return 0;
    }

    defer_register(codegen, fi, thunk_fn, &snap);
    fi->deferred_count++;  // per-function thunk/synthetic-name uniquifier only
    return 1;
}

// Does this function release an object that an argument of `call` can hold? Such a
// release needs a reference of the goroutine (go_box_retain_held). The plan counts
// each argument of a package function as kept (go_callee_drops_arg), so there is none.
static bool go_call_holds_nothing(CodeGenerator* codegen, const CallExprNode* call) {
    GoBox held = {0};
    const bool nothing = go_box_retain_held(codegen, (const ASTNode*)call, &held) &&
                         held.count == 0;
    free(held.items);
    return nothing;
}

// `go fmt.Println(x)`: store the arguments in a heap cell, and spawn a thunk that
// emits the original call with them and frees the cell. go_named_function needs an
// LLVM function to call, and many package functions have none: call_codegen.c
// generates their code in the place of the call.
int go_package_function(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                        CallExprNode* call) {
    if (!go_call_holds_nothing(codegen, call)) {
        codegen_error(codegen, stmt->pos,
                      "internal: a go statement of a package function holds a reference");
        return 0;
    }
    DeferSnapshot snap = {.call = call, .statement = "go", .env_heap = 1,
                          .thunk_frees_env = true};
    LLVMValueRef thunk_fn = NULL;
    if (defer_store_values(codegen, checker, stmt->pos, &snap) &&
        defer_build_env(codegen, stmt->pos, &snap)) {
        char thunk_name[32];
        go_thunk_name(thunk_name, sizeof(thunk_name));
        thunk_fn = defer_build_thunk(codegen, checker, stmt->pos, thunk_name, &snap);
    }
    defer_snapshot_free(&snap);
    if (!thunk_fn) {
        return 0;
    }
    emit_goo_go(codegen, thunk_fn, snap.env_ptr);
    return 1;
}
#endif

int codegen_generate_defer_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for defer statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_DEFER_STMT) return 0;

    DeferStmtNode* defer_stmt = (DeferStmtNode*)stmt;
    if (!defer_stmt->call) return 1;

    FunctionInfo* fi = codegen->current_function_info;
    if (!fi) {
        codegen_error(codegen, stmt->pos, "defer statement outside of a function");
        return 0;
    }

    if (defer_stmt->call->type != AST_CALL_EXPR) {
        codegen_error(codegen, stmt->pos, "defer requires a function call");
        return 0;
    }
    CallExprNode* call = (CallExprNode*)defer_stmt->call;

    // Every defer goes through the runtime frame (#528): a defer in a loop
    // registers one call per iteration, and a panic must find every deferred
    // call of every active function. The pre-pass (defer_frame.c,
    // codegen_setup_defer_frame) ran before the body and made the frame.
    if (fi->has_defer) {
        return codegen_generate_defer_stmt_stack(codegen, checker, stmt, fi, call);
    }

    codegen_error(codegen, stmt->pos, "internal: defer statement in a function with no defer frame "
                  "(the defer pre-pass missed it, see defer_prepass_walk)");
    return 0;
#endif
}
