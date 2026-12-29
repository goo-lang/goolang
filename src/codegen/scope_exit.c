#include "src/codegen/scope_exit.h"
#include "src/codegen/arc_locals.h"
#include <string.h>

// Arena-regions early-exit free (Task 6 follow-up): emit goo_arena_free for
// every arena currently on codegen->arena_stack, innermost first. Called on
// every function-exit path (from codegen_emit_deferred_calls) so a `return`
// OUT of one or more arena blocks reclaims their arenas instead of leaking
// them — the fall-through free in codegen_generate_arena_stmt only fires when
// control reaches the physical end of the block, which a `return` jumps past.
//
// Soundness: this does NOT modify arena_depth (the arena_stmt that pushed each
// arena still owns its pop). Multiple return sites each emit their own free of
// the same arena SSA, but only one return executes per run, and the
// terminated-block guard in codegen_generate_arena_stmt skips the fall-through
// free once a return has terminated the block — so no path frees an arena
// twice.
//
// CORRECTED 2026-08-17: the sentence that stood here claimed `break`/`continue`
// "still leak their arenas — a documented follow-up". That has not been true
// since the loop-exit arms landed. They call this function directly with the
// current loop_depth (AST_BREAK_STMT and AST_CONTINUE_STMT in statement_codegen.c,
// also with a label), so a loop exit frees the arenas
// pushed inside the loop it leaves. The parameter contract below is the
// accurate description.
//
// Emit goo_arena_free for every active arena whose push-time loop_depth is
// >= min_loop_depth, innermost first. `return` passes min_loop_depth 0 to free
// ALL active arenas (it exits the whole function); `break`/`continue` pass the
// current codegen->cfctx.loop_depth to free only the arenas pushed INSIDE the loop
// they exit, never an enclosing-loop arena the loop keeps using. Does NOT
// modify arena_depth/arena_loop_depth — the arena_stmt still owns each pop, and
// the terminated-block guard in codegen_generate_arena_stmt keeps any exit path
// from also taking the fall-through free (so no arena is freed twice).
void scope_exit_free_arenas(CodeGenerator* codegen, int min_loop_depth) {
#if LLVM_AVAILABLE
    if (!codegen || codegen->arena_depth <= 0) { return; }
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef free_fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
    LLVMValueRef free_fn = LLVMGetNamedFunction(codegen->module, "goo_arena_free");
    if (!free_fn) { free_fn = LLVMAddFunction(codegen->module, "goo_arena_free", free_fn_ty); }
    for (int i = codegen->arena_depth - 1; i >= 0; i--) {
        if (codegen->arena_loop_depth[i] < min_loop_depth) { continue; }
        LLVMValueRef arena = codegen->arena_stack[i];
        if (arena) { LLVMBuildCall2(codegen->builder, free_fn_ty, free_fn, &arena, 1, ""); }
    }
#else
    (void)codegen; (void)min_loop_depth;
#endif
}

// arena-goto fix ("goto out of an arena{} block skips goo_arena_free"):
// emit goo_arena_free for every arena at codegen->arena_stack index
// target_arena_depth..arena_depth-1 (innermost first) — i.e. every arena
// pushed AFTER the goto's target label's own arena-nesting depth. Unlike
// scope_exit_free_arenas above (loop-depth-keyed, for break/continue's
// "which loop am I exiting" question), a `goto` has no loop relationship
// to its target — only arena LEXICAL nesting (codegen->arena_stack's
// actual push order, which for this single-pass recursive-descent codegen
// exactly mirrors AST containment) matters, so this compares directly
// against arena_stack position. Callers must pass a target_arena_depth
// the type checker has already proven is <= arena_depth and whose arena
// chain is a genuine prefix of the current one (AST_GOTO_STMT's
// type-check case, type_checker.c's "goto into arena block is not
// supported" diagnostic) — this function trusts that and does not
// re-validate arena identity, only the depth bound.
void scope_exit_free_arenas_to_depth(CodeGenerator* codegen, int target_arena_depth) {
#if LLVM_AVAILABLE
    if (!codegen || target_arena_depth < 0 || codegen->arena_depth <= target_arena_depth) {
        return;
    }
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef free_fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
    LLVMValueRef free_fn = LLVMGetNamedFunction(codegen->module, "goo_arena_free");
    if (!free_fn) { free_fn = LLVMAddFunction(codegen->module, "goo_arena_free", free_fn_ty); }
    for (int i = codegen->arena_depth - 1; i >= target_arena_depth; i--) {
        LLVMValueRef arena = codegen->arena_stack[i];
        if (arena) { LLVMBuildCall2(codegen->builder, free_fn_ty, free_fn, &arena, 1, ""); }
    }
#else
    (void)codegen; (void)target_arena_depth;
#endif
}

// Emit the current function's deferred calls in LIFO (last-registered-first)
// order. Called at every function-exit path immediately before the `ret`.
// No-op when the function registered no defers, so existing functions are
// unaffected.
//
// Each deferred call's arguments were snapshotted into entry-block allocas at
// the defer site (Go's defer-time arg evaluation), and synthetic identifier
// nodes referencing those snapshots were built there too — but NOT linked
// into the call's argument list at that point (`call` is a node in the
// shared template AST; a permanent rewrite would corrupt it for the next
// instantiation). Here we (1) re-bind those synthetic names to their
// snapshot slots in the value table (the originating block's locals are long
// gone), then (2) emit each call guarded by its runtime "active" flag (so a
// defer that was never reached at runtime, e.g. inside a not-taken branch,
// does not run), splicing the synthetic nodes into the call transactionally
// for the duration of that one emission and restoring the originals
// immediately after (see the splice/restore below).
static void emit_deferred_calls_only(CodeGenerator* codegen);

// Everything that must happen at a function exit, in the order it must happen.
// The 8 exit paths call THIS, so the defer-before-release ordering cannot drift.
void codegen_emit_deferred_calls(CodeGenerator* codegen) {
    // A return leaves every enclosing map range. Before the defers, so a
    // deferred call that deletes from the map frees at once, as it would
    // outside any loop.
    codegen_emit_map_iter_ends(codegen, 0, NULL);
    emit_deferred_calls_only(codegen);
    codegen_arc_release_scope(codegen, 0);   // 0 == every site, loop-scoped included
}

// What the named results hold now, in the shape of the LLVM return type. One
// named result is returned directly, whatever its type: type_from_ast collapses
// the parser's 1-field tuple, so only two or more results make an aggregate.
static LLVMValueRef load_named_results(CodeGenerator* codegen, const FunctionInfo* fi) {
    const NamedResult* results = fi->named_results;
    if (fi->named_result_count == 1U) {
        return LLVMBuildLoad2(codegen->builder, results[0].type, results[0].slot, "named_ret");
    }
    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMValueRef agg = LLVMGetUndef(LLVMGetReturnType(LLVMGlobalGetValueType(fn)));
    for (size_t i = 0; i < fi->named_result_count; i++) {
        LLVMValueRef held = LLVMBuildLoad2(codegen->builder, results[i].type, results[i].slot, "named_ret");
        agg = LLVMBuildInsertValue(codegen->builder, agg, held, (unsigned)i, "named_ret_agg");
    }
    return agg;
}

void codegen_emit_return(CodeGenerator* codegen, LLVMValueRef value) {
    const FunctionInfo* fi = codegen->current_function_info;
    const size_t count = fi ? fi->named_result_count : 0U;
    // The store does not depend on a `defer`: a closure that outlives the call
    // can read the result variable too.
    for (size_t i = 0; value && i < count; i++) {
        LLVMValueRef held = (count == 1U)
            ? value : LLVMBuildExtractValue(codegen->builder, value, (unsigned)i, "result");
        LLVMBuildStore(codegen->builder, held, fi->named_results[i].slot);
    }
    codegen_emit_deferred_calls(codegen);
    LLVMBuildRet(codegen->builder, (count > 0U) ? load_named_results(codegen, fi) : value);
}

// Does `stmt` (or a statement nested in it) declare label `name`? Mirrors the
// statement walk of type_check_collect_goto_labels: it follows statement
// children only, so a func literal body, which owns its labels, is not entered.
static int stmt_declares_label(const ASTNode* stmt, const char* name) {
    if (!stmt) { return 0; }
    switch (stmt->type) {
        case AST_BLOCK_STMT:
            for (const ASTNode* s = ((const BlockStmtNode*)stmt)->statements; s; s = s->next) {
                if (stmt_declares_label(s, name)) { return 1; }
            }
            return 0;
        case AST_IF_STMT: {
            const IfStmtNode* n = (const IfStmtNode*)stmt;
            return stmt_declares_label(n->then_stmt, name) || stmt_declares_label(n->else_stmt, name);
        }
        case AST_IF_LET_STMT: {
            const IfLetStmtNode* n = (const IfLetStmtNode*)stmt;
            return stmt_declares_label(n->then_stmt, name) || stmt_declares_label(n->else_stmt, name);
        }
        case AST_FOR_STMT:
            return stmt_declares_label(((const ForStmtNode*)stmt)->body, name);
        case AST_SWITCH_STMT:
            for (const ASTNode* c = ((const SwitchStmtNode*)stmt)->cases; c; c = c->next) {
                for (const ASTNode* s = ((const CaseClauseNode*)c)->body; s; s = s->next) {
                    if (stmt_declares_label(s, name)) { return 1; }
                }
            }
            return 0;
        case AST_TYPE_SWITCH:
            for (const ASTNode* c = ((const TypeSwitchNode*)stmt)->cases; c; c = c->next) {
                for (const ASTNode* s = ((const TypeCaseNode*)c)->body; s; s = s->next) {
                    if (stmt_declares_label(s, name)) { return 1; }
                }
            }
            return 0;
        case AST_SELECT_STMT:
            for (const ASTNode* c = ((const SelectStmtNode*)stmt)->cases; c; c = c->next) {
                for (const ASTNode* s = ((const SelectCaseNode*)c)->body; s; s = s->next) {
                    if (stmt_declares_label(s, name)) { return 1; }
                }
            }
            return 0;
        case AST_UNSAFE_STMT:
            return stmt_declares_label(((const UnsafeStmtNode*)stmt)->body, name);
        case AST_ARENA_BLOCK:
            return stmt_declares_label(((const ArenaBlockNode*)stmt)->body, name);
        case AST_COMPTIME_BLOCK:
            return stmt_declares_label(((const ComptimeBlockNode*)stmt)->body, name);
        case AST_LABEL_STMT: {
            const LabelStmtNode* l = (const LabelStmtNode*)stmt;
            if (l->name && strcmp(l->name, name) == 0) { return 1; }
            return stmt_declares_label(l->stmt, name);
        }
        default:
            return 0;
    }
}

// End the iterator of each map-range frame in [from_frame, loop_depth), innermost
// first. See scope_exit.h. Every exit that leaves a map range must come through
// here exactly once, or the map keeps its deleted entries (a leak) -- and an
// exit that ends an iterator the loop still uses would free the entry its
// cursor holds, which is why `continue` and a goto inside the loop pass over it.
void codegen_emit_map_iter_ends(CodeGenerator* codegen, int from_frame, const char* goto_label) {
    if (from_frame < 0) { from_frame = 0; }
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    for (int i = codegen->cfctx.loop_depth - 1; i >= from_frame; i--) {
        LLVMValueRef map_ptr = codegen->cfctx.loop_map_ptr[i];
        if (!map_ptr) { continue; }
        if (goto_label && stmt_declares_label(codegen->cfctx.loop_map_body[i], goto_label)) {
            continue;
        }
        LLVMTypeRef fn_type = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
        LLVMValueRef end_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_end_sv");
        if (!end_fn) { end_fn = LLVMAddFunction(codegen->module, "goo_map_iter_end_sv", fn_type); }
        LLVMBuildCall2(codegen->builder, fn_type, end_fn, &map_ptr, 1, "");
    }
}

static void emit_deferred_calls_only(CodeGenerator* codegen) {
#if LLVM_AVAILABLE
    if (!codegen) { return; }
    // Free the arenas this return is leaving BEFORE running defers. Defers'
    // arguments escaped to the heap (a defer inside an arena block marks its
    // args escaping — see block_escape.c), so they never point into these
    // arenas and the ordering is immaterial for correctness. Runs on every
    // exit path; a no-op when no arena is active (arena_depth == 0). A return
    // exits the whole function, so it frees ALL active arenas (min_loop_depth 0).
    scope_exit_free_arenas(codegen, 0);
    FunctionInfo* fi = codegen->current_function_info;
    if (!fi) { return; }

    // Every exit path emits the SAME single call, however many defers THIS
    // dynamic execution pushed: goo_defer_run is a no-op on a frame with no
    // entries, and it unlinks the frame from the goroutine's chain (#528).
    // A function with no `defer` has no frame and emits nothing.
    if (!fi->has_defer) { return; }
    if (!fi->defer_frame) { return; }  // defensive: has_defer set but no frame was allocated
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef run_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_ty, 1, 0);
    LLVMValueRef run_fn = LLVMGetNamedFunction(codegen->module, "goo_defer_run");
    if (!run_fn) { run_fn = LLVMAddFunction(codegen->module, "goo_defer_run", run_ty); }
    LLVMBuildCall2(codegen->builder, run_ty, run_fn, &fi->defer_frame, 1, "");
#else
    (void)codegen;
#endif
}
