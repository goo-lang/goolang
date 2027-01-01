// Lowers functions: their prototypes, their bodies, their parameters and function literals.
#include "codegen.h"
#include "comptime.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "release_decision.h"
#include "src/codegen/alloc.h"
#include "src/codegen/constant_strings.h"
#include "src/codegen/defer_frame.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/escape_prepass.h"
#include "src/codegen/extern_decl.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/scope_exit.h"
#include "src/codegen/symbols.h"
#include "src/codegen/values.h"
#include "src/codegen/wasm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if LLVM_AVAILABLE

// The end of a body with no `return`. The checker accepts some bodies that get
// here, for example a loop with a `break` in a catch handler. The zero value of
// a !T is a success, so a !T function gives an error instead.
static void return_at_end_of_body(CodeGenerator* codegen, LLVMTypeRef llvm_type,
                                  const Type* type) {
    if (LLVMGetTypeKind(llvm_type) == LLVMVoidTypeKind) {
        LLVMBuildRetVoid(codegen->builder);
        return;
    }
    LLVMValueRef value = LLVMConstNull(llvm_type);
    if (type_is_error_union(type)) {
        const char* const message = "function did not return";
        value = codegen_create_error_union_error(
            codegen, llvm_type, codegen_const_string_value(codegen, message, strlen(message)));
    }
    LLVMBuildRet(codegen->builder, value);
}
#endif

// Closures Branch B, Task 1: emit a func literal `func(params) result {body}`
// as its own LLVM function `__goo_lit_<n>` (module-unique via
// codegen->func_lit_counter — see its doc comment in codegen.h) with the
// env-first calling convention (codegen_get_funcval_call_type): env is LLVM
// parameter 0, present but UNUSED in T1 (no captures; Branch B's Task 2
// wires the env struct through it). The literal's VALUE is the universal
// fat-pointer pair `{__goo_lit_n, NULL}` — same InsertValue-into-ConstNull
// shape as the named-function identifier arm (expression_codegen.c's
// codegen_generate_identifier).
//
// Unlike every other function-emitting entry point in this file, this one
// runs MID-EXPRESSION: the ENCLOSING function's body is still being
// generated when this is called, so this is a NESTED (not sequential)
// function emission. Every piece of ambient CodeGenerator/TypeChecker state
// that codegen_generate_function_decl normally owns for the FULL DURATION
// of a function's emission must therefore be saved before entering the
// literal and restored after, mirroring the save/restore discipline of
// fill_start_function (start_codegen.c) with three ADDITIONS that
// only matter for a nested (not sequential) emission:
//   - value_table_function_start: codegen_enter_function OVERWRITES this
//     with the literal's own start offset; without saving/restoring it, the
//     OUTER function's eventual codegen_exit_function would truncate the
//     value table back to the LITERAL's start instead of the outer's own,
//     leaking the literal's locals past its exit.
//   - the escape-promotion state (escape_prepass_save and
//     escape_prepass_restore): escape_prepass_compute OVERWRITES the promoted-name set from
//     whatever body it is given (it is not accumulative), so leaving it as
//     the literal's set would misroute goroutine-escape promotion for any
//     code emitted AFTER the literal in the enclosing function.
//   - codegen->cfctx (ControlFlowContext, codegen_cfctx.h — Codegen
//     hardening R1; formerly loop_depth/loop_break_bb/loop_continue_bb/
//     loop_label/loop_is_loop from gofmt-syntax-b Task 1 and goto_label_
//     count/goto_label_names/goto_label_blocks from Task 2, as separate
//     CodeGenerator fields): none of this state self-resets for a NESTED
//     emission the way codegen_enter_function resets it for a sequential
//     one — the loop/break stack self-balances via push/pop WITHIN one
//     function's own codegen, so a literal nested inside an outer loop/
//     switch/select would otherwise inherit the OUTER's frames on the SAME
//     stack (any push the literal's own body makes would land on top of
//     them at a non-zero depth), and the goto-label table holds
//     LLVMBasicBlockRef values scoped to the OUTER function. Left
//     unhandled, two distinct failure modes follow: a labeled `break`/
//     `continue` inside the literal could walk past the literal's own
//     frames and match an OUTER label (a cross-function branch, only
//     caught by the LLVM verifier with no source position); and a bare
//     `break`/`continue`/`goto` with no enclosing construct of its own
//     inside the literal would silently target the OUTER function's
//     blocks instead of erroring. cfctx_save takes a snapshot of the
//     WHOLE struct in one assignment (see its doc comment,
//     codegen_cfctx.h, for why this — not a per-field memcpy enumeration —
//     is the fix), loop_depth is reset to 0 for the literal's own
//     emission (codegen_enter_function, next, resets goto_label_count via
//     cfctx_reset), and cfctx_restore puts the outer function's entire
//     saved state back afterward.
// The type-checker scope mirror below CHAINS onto the enclosing scope (T1
// rooted it at package/global instead — no captures) and marks the pushed
// scope is_function_boundary=1, mirroring type_check_func_lit's real (non-
// stand-in) T2 behavior exactly, so a stray re-check from codegen (e.g.
// type_check_binary_expr on `n + 1` inside a captured-variable expression)
// resolves an enclosing local correctly instead of failing.
//
// Closures Task 2 (capture): a captured variable's storage was ALREADY
// promoted to the heap at its declaration/param-binding site (codegen_alloc_
// local_promoted, keyed off VarDeclNode->is_captured — see
// codegen_generate_var_decl / store_parameter / bind_named_result), so its
// value-table entry is a `ptr` with is_lvalue=1 — IDENTICAL in shape to an
// ordinary alloca'd local (the design's "uniformity trick": no load/store
// path anywhere in this codebase special-cases LLVMIsAAllocaInst or calls
// LLVMGetAllocatedType, verified by grep and by reading codegen_generate_
// identifier's load path and codegen_emit_lvalue_address's store path,
// expression_codegen.c). This function does two more things beyond T1:
//   - PROLOGUE (right after param binding, below): for each name in
//     lit->captured_names, load the slot POINTER from env (LLVM param 0,
//     GEP field i) and codegen_add_value it with is_lvalue=1 — shadowing
//     any same-named entry still visible from the enclosing function's
//     region of codegen's flat, unscoped value table (critical: that outer
//     entry's llvm_value is an SSA value defined in a DIFFERENT LLVM
//     function and would be invalid IR if read directly from inside this
//     one). This is also what makes a TRANSITIVE capture "just work": a
//     nested literal built later in THIS body sees this rebound entry via
//     the ordinary codegen_lookup_value path when IT builds its own env.
//   - ENV BUILD (at the pair-construction site, after ambient state is
//     restored to the ENCLOSING function): if captured_count > 0, goo_alloc
//     a struct of captured_count opaque pointers and, for each name in
//     lit->captured_names (SAME array, SAME order as the prologue — a
//     change-together contract), store that name's CURRENT slot address
//     (codegen_lookup_value in the ENCLOSING function's context) into the
//     matching field.
ValueInfo* codegen_generate_func_lit(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_FUNC_LIT) return NULL;
    FuncLitNode* lit = (FuncLitNode*)expr;

    Type* fn_type = expr->node_type;
    if (!fn_type || fn_type->kind != TYPE_FUNCTION) {
        codegen_error(codegen, expr->pos, "internal: func literal missing resolved type");
        return NULL;
    }

    char lit_name[64];
    snprintf(lit_name, sizeof(lit_name), "__goo_lit_%lu", codegen->func_lit_counter++);

    LLVMTypeRef lit_llvm_ty = codegen_get_funcval_call_type(codegen, fn_type);
    LLVMTypeRef llvm_return_type = codegen_type_to_llvm(codegen, fn_type->data.function.return_type);
    if (!lit_llvm_ty || !llvm_return_type) {
        codegen_error(codegen, expr->pos, "internal: failed to build func literal signature");
        return NULL;
    }

    LLVMValueRef lit_fn = LLVMAddFunction(codegen->module, lit_name, lit_llvm_ty);
    LLVMSetLinkage(lit_fn, LLVMInternalLinkage);

    FunctionInfo* func_info = function_info_new(lit_name, lit_fn, fn_type->data.function.return_type);
    if (!func_info) {
        codegen_error(codegen, expr->pos, "Failed to create function info for func literal");
        return NULL;
    }
    func_info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, lit_fn, "entry");

    // Save every piece of ambient state this nested emission touches.
    LLVMValueRef saved_function = codegen->current_function;
    FunctionInfo* saved_function_info = codegen->current_function_info;
    LLVMBasicBlockRef saved_block = LLVMGetInsertBlock(codegen->builder);
    size_t saved_value_table_function_start = codegen->value_table_function_start;
    EscapePrepass* const saved_escape = escape_prepass_save();
    Type* saved_return_type = checker->current_return_type;
    Scope* enclosing_scope = checker->current_scope;

    // The ARENA STACK is ambient state too, and leaving it visible here was a
    // real defect: a closure body is a SEPARATE LLVM function, but it inherited
    // the enclosing function's arena_depth, so the closure's own `return` ran
    // the arena-free path and emitted `goo_arena_free(%arena_new)` against an
    // SSA value defined in the OUTER function.
    //
    // Symptom before this save: any capturing closure inside an `arena { }`
    // block failed module verification with "Referring to an instruction in
    // another function", so the construct did not compile at all. Had it
    // linked it would also have been a double free, since the enclosing
    // function frees the same arena on fall-through.
    //
    // The whole ARRAY is saved, not just the depth. Zeroing the depth alone
    // would let a closure that contains its own `arena { }` push at index 0
    // and clobber the outer function's live entries.
    LLVMValueRef saved_arena_stack[16];
    int saved_arena_loop_depth[16];
    memcpy(saved_arena_stack, codegen->arena_stack, sizeof(saved_arena_stack));
    memcpy(saved_arena_loop_depth, codegen->arena_loop_depth, sizeof(saved_arena_loop_depth));
    int saved_arena_depth = codegen->arena_depth;
    codegen->arena_depth = 0;   // the closure body starts with no active arena

    // Codegen hardening R1: save the outer function's ENTIRE control-flow
    // state (loop/break stack, goto-label table, pending label,
    // fallthrough stack) in one struct assignment — see this function's
    // top doc comment and cfctx_save's own (codegen_cfctx.h). Must happen
    // BEFORE codegen_enter_function zeroes goto_label_count below (via
    // cfctx_reset). loop_depth is reset to 0 explicitly here (unlike
    // goto_label_count, nothing else resets it per-function — it self-
    // balances via push/pop within one function's own codegen) for the
    // literal's own emission.
    ControlFlowContext saved_cfctx;
    cfctx_save(&saved_cfctx, &codegen->cfctx);
    codegen->cfctx.loop_depth = 0;

    codegen_enter_function(codegen, func_info);
    codegen_set_insert_point(codegen, func_info->entry_block);

    // P3.4: decide (and, if needed, set up) THIS LITERAL's own static/stack
    // defer fork, scoped to its own body — a defer inside a loop in the
    // ENCLOSING function is that function's concern, not this nested
    // literal's, and vice versa. Must run before any body statement is
    // generated (a defer statement checks func_info->has_defer) and
    // while the entry block is still the insert point (the frame's zero-
    // store must precede every possible exit site).
    codegen_setup_defer_frame(codegen, func_info, lit->body);

    // M8b/C1: compute which of the LITERAL's OWN locals must live on the
    // heap — scoped fresh per the doc comment above (restored below, not left
    // applied to the enclosing function's remaining codegen). No declaration:
    // local_escape has no unit for a literal, so every root is promoted.
    escape_prepass_compute(codegen, checker, lit->body, NULL);

    // Mirror the type-checker scope for re-invocations of type_check_* from
    // inside body codegen (same pattern as codegen_generate_function_decl).
    // Closures Task 2: chain directly onto the enclosing scope (checker-
    // >current_scope is already `enclosing_scope`, untouched) instead of
    // T1's "walk to package/global root" — see the doc comment above.
    scope_push(checker);
    checker->current_scope->is_function_boundary = 1;
    checker->current_return_type = fn_type->data.function.return_type;

    // Bind parameters. LLVM param 0 is env (T1: unused); the literal's OWN
    // params start at LLVM index 1.
    size_t param_count = fn_type->data.function.param_count;
    if (lit->params && param_count > 0) {
        ASTNode* param = lit->params;
        size_t param_index = 0;
        while (param && param_index < param_count) {
            const char* param_name = NULL;
            int param_is_captured = 0;
            if (param->type == AST_VAR_DECL) {
                VarDeclNode* pd = (VarDeclNode*)param;
                if (pd->name_count > 0 && pd->names) param_name = pd->names[0];
                param_is_captured = pd->is_captured;
            }
            if (param_name) {
                Type* pgoo_type = fn_type->data.function.param_types[param_index];
                LLVMTypeRef p_llvm_type = codegen_type_to_llvm(codegen, pgoo_type);
                if (p_llvm_type) {
                    LLVMValueRef param_value = LLVMGetParam(lit_fn, (unsigned)(param_index + 1));
                    // Closures Task 2: this literal's OWN param may itself be
                    // captured by a literal NESTED within it — promote the
                    // same way a named function's captured param is.
                    LLVMValueRef param_alloca = codegen_alloc_local_promoted(
                        codegen, p_llvm_type, param_name, param_is_captured);
                    LLVMBuildStore(codegen->builder, param_value, param_alloca);

                    ValueInfo* param_info = value_info_new(param_name, param_alloca, pgoo_type);
                    param_info->is_lvalue = 1;
                    param_info->is_initialized = 1;
                    vscope_add_param(codegen, param_info);

                    Variable* pv = variable_new(param_name, pgoo_type, param->pos);
                    if (pv) {
                        pv->is_initialized = 1;
                        pv->decl_node = param;  // Closures Task 2
                        scope_add_variable(checker->current_scope, pv);
                    }
                }
                param_index++;
            }
            param = param->next;
        }
    }

    // Closures Task 2: closure prologue — rebind each captured name (SAME
    // order as lit->captured_names — the BUILD ORDER = PROLOGUE ORDER
    // contract with the env-build site below, near this function's return)
    // to the slot pointer loaded from env (LLVM param 0). See this
    // function's top doc comment for why shadowing via codegen_add_value is
    // required here (not optional): codegen's value table is flat and
    // unscoped, so without this an outer-function SSA value would otherwise
    // still be "visible" here — invalid IR across a function boundary.
    if (lit->captured_count > 0) {
        LLVMTypeRef vp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        LLVMTypeRef* env_fields = xmalloc(sizeof(LLVMTypeRef) * lit->captured_count);
        for (size_t i = 0; i < lit->captured_count; i++) env_fields[i] = vp;
        LLVMTypeRef env_ty = LLVMStructTypeInContext(codegen->context, env_fields,
                                                     (unsigned)lit->captured_count, 0);
        free(env_fields);
        LLVMValueRef env_param = LLVMGetParam(lit_fn, 0);

        for (size_t i = 0; i < lit->captured_count; i++) {
            const char* cname = lit->captured_names[i];
            // Re-resolve the captured variable's TYPE via the checker
            // mirror scope (now correctly chained onto the enclosing
            // scope, not T1's global-rooted stand-in) — walks up past this
            // literal's own just-pushed scope to wherever the capture was
            // originally declared. The RAW lookup helper is used
            // deliberately (not type_check_identifier): this is a type
            // lookup for codegen's own bookkeeping, not a fresh capture
            // detection — the real capture was already recorded during
            // the type-check pass that produced lit->captured_names.
            Variable* cvar = type_checker_lookup_variable(checker, cname);
            Type* cgoo_type = cvar ? cvar->type : NULL;

            LLVMValueRef field_ptr = LLVMBuildStructGEP2(codegen->builder, env_ty, env_param,
                                                         (unsigned)i, "envfield");
            LLVMValueRef slot_ptr = LLVMBuildLoad2(codegen->builder, vp, field_ptr, cname);

            ValueInfo* cvi = value_info_new(cname, slot_ptr, cgoo_type);
            cvi->is_lvalue = 1;
            cvi->is_initialized = 1;
            vscope_add(codegen, cvi);
        }
    }

    // Generate the body.
    int ok = 1;
    if (lit->body) {
        ok = codegen_generate_statement(codegen, checker, lit->body);
    }

    // Default-return handling per the named-func path
    // (codegen_generate_function_decl): a fall-off-the-end exit runs any
    // registered defers (LIFO) then returns void/zero. No is_entry_main
    // case — a literal is never `main`.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        codegen_emit_deferred_calls(codegen);
        return_at_end_of_body(codegen, llvm_return_type,
                              fn_type->data.function.return_type);
    }

    // Restore every piece of saved ambient state, in the mirror order of
    // the save above.
    checker->current_return_type = saved_return_type;
    scope_pop(checker);
    checker->current_scope = enclosing_scope;

    codegen_exit_function(codegen);
    codegen->value_table_function_start = saved_value_table_function_start;
    codegen->current_function = saved_function;
    codegen->current_function_info = saved_function_info;
    if (saved_block) LLVMPositionBuilderAtEnd(codegen->builder, saved_block);
    escape_prepass_restore(saved_escape);

    // Restore the enclosing function's arena stack — see the save above.
    memcpy(codegen->arena_stack, saved_arena_stack, sizeof(saved_arena_stack));
    memcpy(codegen->arena_loop_depth, saved_arena_loop_depth, sizeof(saved_arena_loop_depth));
    codegen->arena_depth = saved_arena_depth;

    // Codegen hardening R1: restore the outer function's entire saved
    // control-flow state in one struct assignment — see this function's
    // top doc comment and the save site above.
    cfctx_restore(&codegen->cfctx, &saved_cfctx);

    function_info_free(func_info);

    if (!ok) {
        codegen_error(codegen, expr->pos, "Failed to generate func literal body");
        return NULL;
    }

    // Closures Task 2: build the closure's env in the NOW-RESTORED outer
    // (enclosing-function) builder position — see this function's top doc
    // comment. A non-capturing literal (T1's only case) keeps env NULL.
    LLVMTypeRef vp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef env_ptr = LLVMConstNull(vp);
    if (lit->captured_count > 0) {
        LLVMTypeRef* env_fields = xmalloc(sizeof(LLVMTypeRef) * lit->captured_count);
        for (size_t i = 0; i < lit->captured_count; i++) env_fields[i] = vp;
        LLVMTypeRef env_ty = LLVMStructTypeInContext(codegen->context, env_fields,
                                                     (unsigned)lit->captured_count, 0);
        free(env_fields);

        LLVMValueRef env_size = LLVMSizeOf(env_ty);
        // ADR 0002 phase 1a: `expr` IS the FuncLitNode block_escape.c
        // registered as this environment's allocation site (it only registers
        // a literal that captures, which is exactly this branch). Passing it
        // instead of NULL lets codegen_arena_eligible route a provably
        // block-local environment to the enclosing arena. Everything else is
        // unchanged: outside an arena block, or for a literal whose closure
        // escapes, the lookup lands on the same heap path as before.
        //
        // This is the enclosing function's builder position and arena stack —
        // both were restored above — so the environment is charged to the
        // arena the literal was WRITTEN in, not to one the body opened.
        env_ptr = codegen_emit_alloc(codegen, env_size, ALLOC_KIND_DEFAULT, expr);

        for (size_t i = 0; i < lit->captured_count; i++) {
            // Current slot address for this name, in the ENCLOSING
            // function's codegen context (codegen's flat value table — see
            // the prologue's doc comment above for why this is always a
            // valid SSA value HERE: we are back in the function that
            // either declared the promoted slot directly, or — for a
            // TRANSITIVE capture — already rebound it via its OWN
            // prologue). is_lvalue=1 and llvm_value IS the slot address
            // already (a promoted local's ValueInfo, like an alloca's,
            // holds the address, not a loaded value) — no load needed.
            ValueInfo* slot = codegen_lookup_value(codegen, lit->captured_names[i]);
            if (!slot || !slot->is_lvalue) {
                codegen_error(codegen, expr->pos,
                              "internal: captured variable '%s' has no promoted slot",
                              lit->captured_names[i]);
                return NULL;
            }
            LLVMValueRef field_ptr = LLVMBuildStructGEP2(codegen->builder, env_ty, env_ptr,
                                                         (unsigned)i, "envfield");
            LLVMBuildStore(codegen->builder, slot->llvm_value, field_ptr);
        }
    }

    // Build the literal's VALUE — the universal fat-pointer pair
    // `{__goo_lit_n, env_ptr}` — in the NOW-RESTORED outer builder position
    // (the Branch A identifier-arm pattern, expression_codegen.c).
    LLVMTypeRef pair_ty = codegen_get_funcval_pair_type(codegen);
    LLVMValueRef pair = LLVMConstNull(pair_ty);
    pair = LLVMBuildInsertValue(codegen->builder, pair, lit_fn, 0, "funcval_lit");
    pair = LLVMBuildInsertValue(codegen->builder, pair, env_ptr, 1, "funcval_lit_env");
    return value_info_new(lit_name, pair, fn_type);
#endif
}
#if LLVM_AVAILABLE

// os.Args (Task 4): the Goo entry `main` IS the process's actual C entry
// point — the OS/libc hands argc/argv to whatever function is linked as
// `main`, independent of what Goo's `func main()` source declares (always
// zero params). Two extra LLVM-level params are appended past the Goo
// surface's own param_count to receive them; they are never bound as Goo
// locals — store_parameters walks the parameters of the declaration,
// which is empty for main, so it never touches these two. is_entry_main's
// prologue (call_os_args_init) reads them straight off the
// LLVM function via LLVMGetParam and passes them to goo_os_args_init.
// A single helper keeps the predeclare pass and the real definition
// (which must agree byte-for-byte or LLVMGetNamedFunction's reuse below
// would silently keep the WRONG, param-less prototype) from drifting.
static LLVMTypeRef* codegen_append_entry_main_params(CodeGenerator* codegen,
                                                      LLVMTypeRef* param_types,
                                                      int* param_count) {
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMTypeRef argv_ty = LLVMPointerType(
        LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0), 0);
    param_types = xrealloc(param_types, sizeof(LLVMTypeRef) * (size_t)(*param_count + 2));
    param_types[*param_count]     = i32;
    param_types[*param_count + 1] = argv_ty;
    *param_count += 2;
    return param_types;
}

// Prototype pre-pass (forward-reference support): declare a plain function's
// LLVM prototype in the module BEFORE any body is emitted, so a call to a
// function defined later in the file/package resolves — call sites look the
// callee up with LLVMGetNamedFunction (see expression_codegen.c), so the
// prototype merely needs to exist. This mirrors the type checker's
// hoist_function_signatures. The symbol-name mangling and the LLVM function-type
// construction deliberately parallel name_function and declare_function (which
// now find-or-create the same prototype, before the body is filled in); keeping them
// in step is what makes the two passes agree on name and signature.
//
// An error-union function IS predeclared: its return type lowers to a literal
// struct {i1, {value, error}}, so the prototype and the later definition agree.
// A user struct returned by value is predeclared too: the type checker holds
// one Type* for each named type, so the prototype and the body lower it to
// the same named LLVM struct, and an unnamed struct lowers to a uniqued
// literal (codegen_get_struct_type). Returns 1 on success (including a skip
// for a generic or comptime template), 0 on failure.
// Comptime value params Task 3: does this (non-method) function declaration
// carry any `comptime` parameter? Duplicated (not shared) with codegen.c's
// identically-named static helper — per-TU static helper is this codebase's
// existing idiom for a small single-purpose function with no shared header
// (see e.g. monomorphize.c's str_dup). See that copy's doc comment for the
// method-scoping rationale.
static int func_decl_has_comptime_param(FuncDeclNode* fd) {
    for (ASTNode* p = fd->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) { continue; }
        if (((VarDeclNode*)p)->is_comptime_param) return 1;
    }
    return 0;
}

// ADR 0003 compile-speed work: an imported package's functions are reachable
// only from INSIDE this module. Goo compiles a whole program into one LLVM
// module and has no separate compilation, so nothing outside can reference a
// `goo_pkg__*` symbol.
//
// They were emitted with EXTERNAL linkage anyway, which pinned every one of
// them against globaldce however unreachable it was. A hello-world calling
// `strings.Repeat` once dragged the whole of goostd/strings AND goostd/utf8
// through the -O2 pipeline and into the object: 30 functions, 2,855 IR lines.
// Measured with `opt`, internal linkage cuts the -O2 pass time from 0.24 s to
// 0.02 s and leaves ONE function, because Repeat then inlines into main.
//
// Two things are deliberately NOT touched. `main` and everything in the main
// package (checker->current_package is NULL), so this is a no-op for them. And a
// symbol_override — the seeded-shim method adapters — whose name is chosen to
// be resolvable under the ordinary mangled symbol, which is why the guard
// compares the pointer rather than just testing pkg_mangled for NULL.
//
// ONE owner for this rule, called from both the predeclare pass and the
// definition site. Gated by scripts/dead_package_code_probe.sh, which fails if
// a known-unreachable package function reappears in the -O2 IR or in the
// executable of a build without -O.
static void codegen_set_package_linkage(const TypeChecker* checker, LLVMValueRef fn,
                                        const char* pkg_mangled,
                                        const char* symbol_name) {
    if (!checker->current_package || !fn || !pkg_mangled || symbol_name != pkg_mangled) return;
    LLVMSetLinkage(fn, LLVMInternalLinkage);
}

// NULL: the symbol is EMIT_NAME, the name of the function or `T__m` for a method.
static char* function_symbol_name(const CodeGenerator* codegen, TypeChecker* checker, const FuncDeclNode* func_decl,
                                  const char* emit_name) {
    return func_decl->receiver ? codegen_package_symbol_name(checker, emit_name)
                               : codegen_symbol_name(codegen, checker, emit_name);
}

static int codegen_predeclare_function(CodeGenerator* codegen, TypeChecker* checker,
                                       FuncDeclNode* func_decl) {
    // Function generics Task 4: a generic function template's signature
    // contains TYPE_PARAM (e.g. bare `T`), which type_from_ast below cannot
    // lower on its own (it needs the per-call substitution the monomorphizer
    // performs in M3) — skip the predeclare prototype entirely for a
    // template. Without this guard, a *declared-but-never-called* generic
    // function still reaches this pass (predeclare runs over every decl,
    // unconditionally, before the codegen_generate_declaration loop that
    // Task 4's other guard covers) and re-triggers "Unknown type 'T'" /
    // return-type lowering failures even though type-checking passed.
    if (func_decl->type_params) return 1;
    // Comptime value params Task 3: same reasoning, for the comptime axis —
    // a plain function's `[n]int`-shaped signature/body can't be lowered
    // under the template's own placeholder binding either. Methods are
    // excluded; see codegen.c's identically-scoped skip-guard.
    if (!func_decl->receiver && func_decl_has_comptime_param(func_decl)) return 1;

    Type* return_type = func_decl->return_type
        ? type_from_ast(checker, func_decl->return_type)
        : type_checker_get_builtin(checker, TYPE_VOID);
    if (!return_type) return 1;
    LLVMTypeRef lowered_ret = codegen_type_to_llvm(codegen, return_type);
    if (!lowered_ret) return 1;

    // Method mangling (T__m) then package prefixing (goo_pkg__<path>__...).
    char* mangled = NULL;
    const char* emit_name = func_decl->name;
    if (func_decl->receiver) {
        VarDeclNode* recv = (VarDeclNode*)func_decl->receiver;
        Type* recv_type = recv->type ? type_from_ast(checker, recv->type) : NULL;
        const char* tn = type_receiver_name(recv_type);
        if (tn) {
            mangled = type_method_mangled_name(tn, func_decl->name);
            if (mangled) emit_name = mangled;
        }
    }
    const char* symbol_name = emit_name;
    char* pkg_mangled = function_symbol_name(codegen, checker, func_decl, emit_name);
    if (pkg_mangled) symbol_name = pkg_mangled;

    // Idempotent: only create if not already present (a later reached decl, or a
    // repeat pass, must not add a duplicate that LLVM would rename).
    if (!LLVMGetNamedFunction(codegen->module, symbol_name)) {
        LLVMTypeRef llvm_return_type = lowered_ret;
        int is_entry_main = (!func_decl->receiver &&
                             strcmp(func_decl->name, "main") == 0 &&
                             return_type->kind == TYPE_VOID);
        if (is_entry_main) llvm_return_type = LLVMInt32TypeInContext(codegen->context);

        LLVMTypeRef* param_types = NULL;
        int param_count = 0;
        Variable* func_var = type_checker_lookup_variable(checker, emit_name);
        if (func_var && func_var->type->kind == TYPE_FUNCTION &&
            func_var->type->data.function.param_count > 0) {
            param_count = func_var->type->data.function.param_count;
            param_types = xmalloc(sizeof(LLVMTypeRef) * param_count);
            for (int i = 0; i < param_count; i++) {
                param_types[i] = codegen_type_to_llvm(
                    codegen, func_var->type->data.function.param_types[i]);
            }
        }
        if (is_entry_main) {
            param_types = codegen_append_entry_main_params(codegen, param_types, &param_count);
        }
        if (llvm_return_type) {
            LLVMTypeRef function_type =
                LLVMFunctionType(llvm_return_type, param_types, param_count, 0);
            LLVMValueRef predecl = LLVMAddFunction(codegen->module, symbol_name, function_type);
            codegen_set_package_linkage(checker, predecl, pkg_mangled, symbol_name);
        }
        if (param_types) free(param_types);
    }

    free(mangled);
    free(pkg_mangled);
    return 1;
}
#endif

int codegen_predeclare_functions(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decls) {
    if (!codegen || !checker) return 0;
#if LLVM_AVAILABLE
    for (ASTNode* d = decls; d; d = d->next) {
        if (d->type == AST_FUNC_DECL) {
            if (!codegen_predeclare_function(codegen, checker, (FuncDeclNode*)d)) return 0;
        }
    }
#endif
    return 1;
}
#if LLVM_AVAILABLE

// What the generation of one function or method holds. It owns `mangled`,
// `pkg_mangled`, `param_types` and `func_info`: function_emission_release frees
// them on each path.
typedef struct {
    FuncDeclNode* decl;
    const char* emit_name;    // the name in the checker: the bare name or `T__m`
    const char* symbol_name;  // the name in the LLVM module
    char* mangled;            // `T__m` of a method
    char* pkg_mangled;        // `goo_pkg__<path>__...`
    Type* return_type;
    LLVMTypeRef llvm_return_type;
    bool is_entry_main;
    const Type* signature;  // the function type of the checker, or NULL
    LLVMTypeRef* param_types;
    int param_count;
    LLVMValueRef function;
    FunctionInfo* func_info;
} FunctionEmission;

static void function_emission_release(FunctionEmission* emission) {
    free(emission->mangled);
    free(emission->pkg_mangled);
    free(emission->param_types);
    function_info_free(emission->func_info);
}

// A method is emitted as an ordinary function under its mangled name "T__m"
// (matching the type checker's registration). The receiver is params[0]
// (spliced by the parser), so the parameter binding handles it with no
// special-casing. `emit_name` is the LLVM/symbol name; func_decl->name stays the
// bare method name for diagnostics.
//
// stdlib Phase 0 (Task 4): a non-main package's top-level functions (plain
// AND methods) are emitted under a mangled symbol `goo_pkg__<path>__<base>`
// so they never collide with main's names in the shared module. For the main
// package (checker->current_package == NULL), see codegen_symbol_name. `emit_name`
// (the bare function name, or the method-mangled `T__m`) stays the type-checker
// lookup key; only the LLVM SYMBOL name is package-prefixed. Using emit_name
// as the base means methods are prefixed too (fixes the earlier gap where a
// package method emitted under the bare `T__m` and collided with main).
static void name_function(const CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    emission->emit_name = func_decl->name;
    if (func_decl->receiver) {
        VarDeclNode* recv = (VarDeclNode*)func_decl->receiver;
        Type* recv_type = recv->type ? type_from_ast(checker, recv->type) : NULL;
        const char* tn = type_receiver_name(recv_type);
        if (tn) {
            emission->mangled = type_method_mangled_name(tn, func_decl->name);
            if (emission->mangled) { emission->emit_name = emission->mangled; }
        }
    }

    emission->symbol_name = emission->emit_name;
    emission->pkg_mangled = function_symbol_name(codegen, checker, func_decl, emission->emit_name);
    if (emission->pkg_mangled) { emission->symbol_name = emission->pkg_mangled; }
    // Function-generics Task 9: a monomorphized instance overrides whatever
    // symbol name was just computed with its mangled instance name (e.g.
    // `Id__int64`) — installed by codegen_generate_function_instance
    // (monomorphize.c) around this exact call, for the duration of stamping
    // one concrete instantiation of a generic template. Checked last so it
    // always wins over both the bare and package-mangled names. `emit_name`
    // itself is untouched, so the type-checker lookup of the signature (which must
    // still find the TEMPLATE's Variable, carrying its TYPE_PARAM-bearing
    // signature) keys on the ordinary bare/method name as usual.
    if (codegen->symbol_override) { emission->symbol_name = codegen->symbol_override; }
}

static bool lower_return_type(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    if (func_decl->return_type) {
        emission->return_type = type_from_ast(checker, func_decl->return_type);
    } else {
        emission->return_type = type_checker_get_builtin(checker, TYPE_VOID);
    }
    if (!emission->return_type) {
        codegen_error(codegen, func_decl->base.pos, "Failed to determine function return type");
        return false;
    }

    emission->llvm_return_type = codegen_type_to_llvm(codegen, emission->return_type);
    if (!emission->llvm_return_type) {
        codegen_error(codegen, func_decl->base.pos, "Failed to generate LLVM return type");
        return false;
    }

    // The Goo `main` is the C program entry point: lower a void main to
    // `i32 @main` so it returns 0 on normal completion. Otherwise main emitted
    // `ret void`, leaving the process exit code as a garbage register value.
    emission->is_entry_main = (!func_decl->receiver &&
                               strcmp(func_decl->name, "main") == 0 &&
                               emission->return_type->kind == TYPE_VOID);
    if (emission->is_entry_main) {
        emission->llvm_return_type = LLVMInt32TypeInContext(codegen->context);
    }
    return true;
}

// The LLVM types of the parameters, from the signature that the type checker
// registered. The entry `main` gets argc and argv in addition.
static bool lower_param_types(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    Variable* func_var = type_checker_lookup_variable(checker, emission->emit_name);
    if (func_var && func_var->type->kind == TYPE_FUNCTION) {
        emission->signature = func_var->type;
    }
    const Type* signature = emission->signature;

    if (signature && signature->data.function.param_count > 0) {
        emission->param_count = signature->data.function.param_count;
        emission->param_types = xmalloc(sizeof(LLVMTypeRef) * emission->param_count);

        for (int i = 0; i < emission->param_count; i++) {
            emission->param_types[i] = codegen_type_to_llvm(codegen, signature->data.function.param_types[i]);
            if (!emission->param_types[i]) {
                codegen_error(codegen, emission->decl->base.pos,
                              "Failed to generate LLVM type for parameter %d", i);
                return false;
            }
        }
    }

    if (emission->is_entry_main) {
        emission->param_types =
            codegen_append_entry_main_params(codegen, emission->param_types, &emission->param_count);
    }
    return true;
}

// The exports and imports of a WebAssembly target come from the name of the function.
static void add_wasm_linkage(CodeGenerator* codegen, const char* name, LLVMValueRef function) {
    // TODO: attach a "noreturn" enum attribute to a void function only when
    // control-flow analysis shows that it never returns.
    // For now, export main function and any function starting with "export_"
    if (strcmp(name, "main") == 0) {
        codegen_add_wasm_export(codegen, function, "main");
    } else if (strncmp(name, "export_", 7) == 0) {
        // Export with the name without the prefix
        codegen_add_wasm_export(codegen, function, name + 7);
    } else if (strncmp(name, "import_", 7) == 0) {
        // Import function - mark as external
        LLVMSetLinkage(function, LLVMExternalLinkage);
        // TODO: Add proper import module/name parsing
        codegen_add_wasm_import(codegen, function, "env", name + 7);
    }
}

// Creates the LLVM function (mangled symbol for non-main packages; bare for
// main), or reuses the prototype that the forward-reference pre-pass
// (codegen_predeclare_function) declared — a second LLVMAddFunction under the
// same name would make LLVM rename it and break call resolution.
static bool declare_function(CodeGenerator* codegen, const TypeChecker* checker, FunctionEmission* emission) {
    const FuncDeclNode* func_decl = emission->decl;
    LLVMTypeRef function_type = LLVMFunctionType(emission->llvm_return_type, emission->param_types,
                                                 emission->param_count, 0);

    LLVMValueRef function = LLVMGetNamedFunction(codegen->module, emission->symbol_name);
    if (codegen_takes_extern_symbol(codegen, function, func_decl->base.pos)) {
        return false;
    }
    if (!function) {
        function = LLVMAddFunction(codegen->module, emission->symbol_name, function_type);
    }
    // Set here as well as in the predeclare pass: a function the pre-pass did
    // not reach is created for the first time right above, and one it DID
    // reach is re-set to the same value, which is harmless.
    codegen_set_package_linkage(checker, function, emission->pkg_mangled, emission->symbol_name);
    if (codegen_is_wasm_target(codegen)) {
        add_wasm_linkage(codegen, func_decl->name, function);
    }
    emission->function = function;
    return true;
}

static bool create_function_info(CodeGenerator* codegen, const TypeChecker* checker, FunctionEmission* emission) {
    const FuncDeclNode* func_decl = emission->decl;
    // GOO_ARC_DEBUG prints this name, and a function of package main has the one of the source.
    const bool is_plain = !func_decl->receiver && !codegen->symbol_override;
    const bool has_source_name = is_plain && !checker->current_package;
    emission->func_info = function_info_new(has_source_name ? emission->emit_name : emission->symbol_name,
                                            emission->function, emission->return_type);
    if (!emission->func_info) {
        codegen_error(codegen, func_decl->base.pos, "Failed to create function info");
        return false;
    }
    // An instance has the declaration of its generic function, and other types.
    if (is_plain) { emission->func_info->release_plan = release_plan_find(codegen->release_plan, func_decl); }
    return true;
}

// os.Args (Task 4): stash the OS-provided argc/argv — read straight off
// main's two synthetic LLVM params (codegen_append_entry_main_params;
// never Goo locals) — before ANY user or global-init code runs,
// so os.Args is available even from a global initializer. This is
// the first instruction in main's body; global-init (next) runs after it.
static void call_os_args_init(CodeGenerator* codegen, const FunctionEmission* emission) {
    LLVMValueRef args_init_fn = LLVMGetNamedFunction(codegen->module, "goo_os_args_init");
    if (!args_init_fn) { return; }
    LLVMValueRef argc_param = LLVMGetParam(emission->function, (unsigned)(emission->param_count - 2));
    LLVMValueRef argv_param = LLVMGetParam(emission->function, (unsigned)(emission->param_count - 1));
    LLVMValueRef init_args[] = { argc_param, argv_param };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(args_init_fn),
                   args_init_fn, init_args, 2, "");
}

// Creates the entry block, enters the function and generates all that must come
// before the first statement of the body.
static void open_function(CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    FuncDeclNode* func_decl = emission->decl;
    FunctionInfo* func_info = emission->func_info;
    func_info->entry_block = LLVMAppendBasicBlockInContext(codegen->context, emission->function, "entry");

    // Enter function scope
    codegen_enter_function(codegen, func_info);
    codegen_set_insert_point(codegen, func_info->entry_block);

    if (emission->is_entry_main) {
        if (!codegen->emit_qir) {
            call_os_args_init(codegen, emission);
        }
        // The variables that need code, and the init functions, run before each
        // statement of main.
        codegen_call_program_start(codegen);
    }

    // P3.4: decide (and, if needed, set up) this function's static/stack
    // defer fork before any body statement is generated (a defer statement
    // checks func_info->has_defer) and while the entry block is
    // still the insert point (the frame's zero-store must precede every
    // possible exit site, including the global-init call and os.Args
    // prologue above — harmless either way since those never call defer).
    codegen_setup_defer_frame(codegen, func_info, func_decl->body);

    // M8b/C1: compute which locals' addresses may outlive this frame.
    escape_prepass_compute(codegen, checker, func_decl->body, func_decl);
}

// Comptime value params Task 3: this instance's concrete value for a `comptime`
// parameter — see codegen_generate_comptime_function_instance's doc comment
// (monomorphize.c). Binds the SAME field set type_check_function_decl's template
// pass binds to a placeholder (type_checker.c); this mirror Variable's binding is
// what goo_fold_const_int_ctx actually resolves during THIS instance's codegen
// (e.g. codegen_generate_var_decl's array-length re-fold).
static void bind_comptime_value(Variable* pv, int64_t v) {
    pv->has_const_int_value = 1;
    pv->const_int_value = (uint64_t)v;
    pv->const_int_sign = v < 0 ? GOO_CONST_NEG : GOO_CONST_NONNEG;
    pv->comptime_value = comptime_value_new(COMPTIME_VALUE_INT);
    if (pv->comptime_value) { pv->comptime_value->int_value = v; }
}

// `comptime_idx` is the number of comptime parameters before this one.
static void mirror_parameter(const CodeGenerator* codegen, TypeChecker* checker, VarDeclNode* pd,
                             size_t comptime_idx) {
    Type* pt = pd->type ? type_from_signature(checker, pd->type)
                        : type_checker_get_builtin(checker, TYPE_INT32);
    // Task 2: mirror declare_function_signature's []T wrap for a
    // variadic param so re-invoked type-check calls during codegen
    // (e.g. `for _, n := range nums`) see the same slice type the
    // signature and body-binding passes already agree on.
    if (pd->is_variadic_param && pt) { pt = type_slice(pt); }
    for (size_t i = 0; pt && i < pd->name_count; i++) {
        Variable* pv = variable_new(pd->names[i], pt, pd->base.pos);
        if (!pv) { continue; }
        pv->is_initialized = 1;
        // Closures Task 2: backref to the SAME VarDeclNode the
        // original type-check pass used, so a captured-param
        // re-resolution here (type_check_identifier) stamps the
        // real AST node instead of tripping the "unsupported
        // binding form" rejection against a mirror-only NULL.
        pv->decl_node = (struct ASTNode*)pd;
        // Guarded on the index staying in range — always true once a
        // comptime-param function only ever reaches here via
        // codegen_generate_comptime_function_instance (codegen.c's
        // skip-guard keeps it off the ordinary single-emission path);
        // out-of-range is a silent no-op rather than a crash if that
        // invariant is ever violated.
        if (pd->is_comptime_param && comptime_idx < codegen->active_comptime_value_n) {
            bind_comptime_value(pv, codegen->active_comptime_values[comptime_idx]);
        }
        scope_add_variable(checker->current_scope, pv);
    }
}

// Mirror the type-checker scope so re-invocations of type_check_*
// from inside codegen (e.g. type_check_binary_expr at
// expression_codegen.c:208) can resolve `a` and `b` inside the
// function body. Without this the type-checker scope is whatever
// was last left around (usually global) and any identifier lookup
// from codegen fails. Mirror only the params; the body's nested
// blocks will push their own scopes the same way the type-check
// pass did. emit_function pops the scope.
static void push_mirror_scope(const CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    scope_push(checker);
    // Closures Task 2: mark this mirror scope as a function boundary too —
    // codegen's own re-invocations of type_check_identifier (e.g. via
    // type_check_binary_expr) must see the SAME boundary shape the
    // original type-check pass did, or a captured variable's re-resolution
    // here would spuriously fail to find it / miscount crossings. See
    // type_check_function_decl's identical marking (type_checker.c).
    checker->current_scope->is_function_boundary = 1;
    // Comptime value params Task 3: which comptime parameter (0-based,
    // declaration order) the next is_comptime_param entry binds —
    // matches CallExprNode.comptime_value_args' own compact ordering
    // (ast.h) and codegen->active_comptime_values' indexing (codegen.h),
    // both set up by codegen_generate_comptime_function_instance
    // (monomorphize.c) before this function's body is walked.
    size_t comptime_idx = 0;
    for (ASTNode* p = emission->decl->params; p; p = p->next) {
        if (p->type != AST_VAR_DECL) { continue; }
        VarDeclNode* pd = (VarDeclNode*)p;
        mirror_parameter(codegen, checker, pd, comptime_idx);
        if (pd->is_comptime_param) { comptime_idx++; }
    }
}

// Stores the argument `param_index` in a local slot with the name of `param`.
// Returns false, and stores nothing, when `param` has no name.
static bool store_parameter(CodeGenerator* codegen, const FunctionEmission* emission, ASTNode* param,
                            int param_index, size_t comptime_idx) {
    const char* param_name = NULL;
    int param_is_captured = 0;
    int param_is_comptime = 0;
    if (param->type == AST_VAR_DECL) {
        VarDeclNode* pd = (VarDeclNode*)param;
        if (pd->name_count > 0 && pd->names) { param_name = pd->names[0]; }
        param_is_captured = pd->is_captured;
        param_is_comptime = pd->is_comptime_param;
    } else if (param->type == AST_IDENTIFIER) {
        // Defensive: keep the old path working for any path that
        // builds params as bare identifiers.
        param_name = ((IdentifierNode*)param)->name;
    }
    if (!param_name) { return false; }
    LLVMValueRef param_value = LLVMGetParam(emission->function, param_index);

    // M2-B2 (Task 4b): this monomorphized instance's own
    // comptime parameter is still an ordinary runtime SSA value
    // at this point (LLVMGetParam above) — the call-site ABI is
    // deliberately unchanged (only the SYMBOL is specialized per
    // value, not the signature; see codegen_generate_function_
    // instance's doc comment). That means every loop bound /
    // branch derived from this parameter reads a non-constant
    // i64 as far as LLVM is concerned, so SCCP/loop-unroll/
    // vectorize never see a compile-time trip count even though
    // the *value* is fixed and known for this instance (it is
    // literally baked into the mangled symbol, e.g. __n2).
    // Substitute the value STORED into this parameter's own
    // alloca with that known instance constant — the same
    // codegen->active_comptime_values[comptime_idx] source that
    // mirror_parameter uses to constant-fold comptime array
    // lengths. The incoming SSA argument is
    // simply never stored, so from the first optimization pass
    // onward this slot is a store-of-constant that SROA+SCCP
    // propagate through the whole body at -O1+. Every call site
    // that resolves to THIS mangled symbol passes exactly this
    // literal value by construction (a comptime argument is
    // rejected at type-check unless it folds to a compile-time
    // constant, and mono_instantiate/comptime_instantiate mangle
    // a distinct symbol per distinct value — see monomorphize.c)
    // — so this substitution changes no computed value, only
    // what LLVM can see at compile time. Does NOT touch the
    // function's signature, LLVMGetParam count, or any call
    // site: purely a body-local value substitution.
    if (param_is_comptime && codegen->active_comptime_value_n > 0 &&
        comptime_idx < codegen->active_comptime_value_n) {
        int64_t v = codegen->active_comptime_values[comptime_idx];
        param_value = LLVMConstInt(emission->param_types[param_index], (uint64_t)v, 1);
    }

    // Closures Task 2: a captured param's slot must outlive this
    // call frame (a closure returned/stored may read it after
    // this function returns) — force the heap-allocated path
    // regardless of M8b's escape-name promotion.
    LLVMValueRef param_alloca = codegen_alloc_local_promoted(
        codegen, emission->param_types[param_index], param_name, param_is_captured);
    LLVMBuildStore(codegen->builder, param_value, param_alloca);

    ValueInfo* param_info = value_info_new(param_name, param_alloca,
                                           emission->signature->data.function.param_types[param_index]);
    param_info->is_lvalue = 1;
    param_info->is_initialized = 1;
    vscope_add_param(codegen, param_info);
    return true;
}

// Generate function parameters as local variables. The parser builds
// params as AST_VAR_DECL nodes (see parser.y::func_param creating
// VarDeclNode with names[0]/name_count=1), not AST_IDENTIFIER as
// this loop previously assumed. The mismatched check meant the loop
// body never ran and `a` / `b` in any function body resolved to
// "Undefined identifier" — every user function with parameters was
// broken end-to-end.
static void store_parameters(CodeGenerator* codegen, const FunctionEmission* emission) {
    int param_index = 0;
    // M2-B2 (Task 4b, comptime specialization fold): which comptime
    // parameter (0-based, declaration order) this iteration is looking
    // at — same indexing discipline as push_mirror_scope (matches
    // CallExprNode.comptime_value_args' compact ordering, ast.h, and
    // codegen->active_comptime_values' indexing, codegen.h), incremented
    // once per AST_VAR_DECL param node regardless of param_name
    // resolution, mirroring that loop's placement exactly.
    size_t comptime_idx = 0;

    for (ASTNode* param = emission->decl->params; param && param_index < emission->param_count;
         param = param->next) {
        if (store_parameter(codegen, emission, param, param_index, comptime_idx)) {
            param_index++;
        }
        if (param->type == AST_VAR_DECL && ((const VarDeclNode*)param)->is_comptime_param) {
            comptime_idx++;
        }
    }
}

// Binds one named result as a zero-initialized in-scope local. Returns false
// for a field that gives no local.
static bool bind_named_result(CodeGenerator* codegen, TypeChecker* checker, VarDeclNode* fd,
                              NamedResult* bound) {
    if (fd->name_count == 0 || !fd->names) { return false; }
    if (is_synthetic_result_name(fd->names[0])) { return false; }
    const char* rname = fd->names[0];
    Type* ft = fd->type ? type_from_signature(checker, fd->type) : NULL;
    if (!ft) { return false; }
    LLVMTypeRef llvm_ft = codegen_type_to_llvm(codegen, ft);
    if (!llvm_ft) { return false; }
    // Closures Task 2: a captured named-return can be read/written
    // from a closure that outlives this call (e.g. a deferred or
    // returned literal touching it) — force heap promotion the same
    // as any other captured local/param.
    LLVMValueRef slot = codegen_alloc_local_promoted(codegen, llvm_ft, rname, fd->is_captured);
    LLVMBuildStore(codegen->builder, LLVMConstNull(llvm_ft), slot);
    ValueInfo* vi = value_info_new(rname, slot, ft);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add_param(codegen, vi);
    // Mirror into the type-checker scope so re-checks from codegen
    // (e.g. binary-expr type resolution) can resolve the name.
    Variable* rv = variable_new(rname, ft, fd->base.pos);
    if (rv) {
        rv->is_initialized = 1;
        rv->decl_node = (struct ASTNode*)fd;  // Closures Task 2 (see mirror_parameter)
        scope_add_variable(checker->current_scope, rv);
    }
    *bound = (NamedResult){ .name = xstrdup(rname), .slot = slot, .type = llvm_ft };
    return true;
}

// Named return parameters (P3-5): bind each named result as a
// zero-initialized in-scope local (its own alloca), mirror it into the
// type-checker scope, and record its name on the FunctionInfo in field
// order. Assignments in the body write through these allocas, and every
// `return` goes through them (codegen_emit_return). The parser encodes
// named results as an inline
// StructTypeNode; anonymous tuple results use synthetic `_N` names and
// are skipped (they are produced by explicit `return a, b`).
static void bind_named_results(CodeGenerator* codegen, TypeChecker* checker, const FunctionEmission* emission) {
    ASTNode* const result_list = result_list_fields(emission->decl->return_type);
    if (!result_list) { return; }
    size_t cap = 0;
    for (const ASTNode* f = result_list; f; f = f->next) {
        if (f->type == AST_VAR_DECL) { cap++; }
    }
    NamedResult* results = xcalloc(cap ? cap : 1U, sizeof(*results));
    size_t nnamed = 0;
    for (ASTNode* f = result_list; f; f = f->next) {
        if (f->type != AST_VAR_DECL) { continue; }
        NamedResult bound;
        if (bind_named_result(codegen, checker, (VarDeclNode*)f, &bound)) {
            GOO_ASSERT(nnamed < cap); // each field that binds here was counted above
            results[nnamed++] = bound;
        }
    }
    emission->func_info->named_results = results;
    emission->func_info->named_result_count = nnamed;
}

// The return that the source does not write.
static void end_function_body(CodeGenerator* codegen, const FunctionEmission* emission) {
    if (LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) { return; }
    // Go-parity main exit (P3.3, user decision 2026-07-10): main's
    // return ends the process, abandoning running goroutines — exactly
    // like Go. This REPLACES the former M8 implicit wait-all join
    // (goo_scheduler_wait emitted here), which was inconsistent anyway:
    // an explicit `return` in main always bypassed it, and a busy-loop
    // goroutine hung the program forever. Programs that need goroutine
    // side effects must synchronize (channels, and sync.WaitGroup once
    // P4.7 lands), as in Go. goo_scheduler_wait stays in the runtime
    // for the C stress tests; the deadlock detector's in-main path
    // (sched_main_instant_check_locked) is independent of it and still active.
    //
    // Run any registered defers (LIFO) on the fall-off-the-end exit path.
    codegen_emit_deferred_calls(codegen);
    return_at_end_of_body(codegen, emission->llvm_return_type, emission->return_type);
}

// Generates the function of `emission->decl`. 0 means that a step failed.
static int emit_function(CodeGenerator* codegen, TypeChecker* checker, FunctionEmission* emission) {
    name_function(codegen, checker, emission);
    if (!lower_return_type(codegen, checker, emission)) { return 0; }
    if (!lower_param_types(codegen, checker, emission)) { return 0; }
    if (!declare_function(codegen, checker, emission)) { return 0; }
    if (!create_function_info(codegen, checker, emission)) { return 0; }

    open_function(codegen, checker, emission);
    if (emission->decl->no_heap) { no_heap_mark_function(codegen, emission->decl); }
    push_mirror_scope(codegen, checker, emission);
    store_parameters(codegen, emission);
    bind_named_results(codegen, checker, emission);
    no_heap_note_position(codegen, emission->decl->base.pos);

    // Generate function body
    int result = 1;
    if (emission->decl->body) {
        result = codegen_generate_statement(codegen, checker, emission->decl->body);
    }
    end_function_body(codegen, emission);

    // Exit function scope (codegen value table and mirrored type-check scope)
    codegen_exit_function(codegen);
    scope_pop(checker);
    return result;
}
#endif

int codegen_generate_function_decl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* decl) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, decl->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !decl || decl->type != AST_FUNC_DECL) { return 0; }

    FunctionEmission emission = {.decl = (FuncDeclNode*)decl};
    const int result = emit_function(codegen, checker, &emission);
    function_emission_release(&emission);
    return result;
#endif
}
