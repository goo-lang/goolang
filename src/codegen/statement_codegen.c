// Statement code generation: the statement dispatcher, and the statement kinds
// that have no file of their own (block, expr, if, label, branch, unsafe,
// arena, asm). Each other statement kind has a *_codegen.c file.
#include "codegen.h"
#include "types.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/no_heap.h"
#include "src/codegen/scope_exit.h"
#include "src/codegen/values.h"
#include <string.h>
#include "src/codegen/statement_codegen_internal.h"

// Loop-context stack (break/continue targets, labeled break/continue, goto
// labels): pushed on entry to a for-loop/switch/select body, popped on
// exit. Codegen hardening R1 moved this state off CodeGenerator into
// codegen->cfctx (ControlFlowContext, codegen_cfctx.h) and the push/pop/
// find/get-or-create logic that used to live here as file-static helpers
// (codegen_push_loop/codegen_pop_loop/codegen_push_break_scope/codegen_
// get_or_create_label_block) into src/codegen/cfctx.c as cfctx_push_loop/
// cfctx_pop/cfctx_push_break_scope/cfctx_get_or_create_goto_block — see
// that file and codegen_cfctx.h for the full API and field-by-field detail.

static int generate_statement(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt);

int codegen_generate_statement(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
    if (!codegen || !checker || !stmt) return 0;

    // A statement can be in an expression: in a function literal, a catch or a match. Its
    // own expressions still have calls to run. What it holds is for its own code only.
    const struct HeldValue* outer = codegen->held;
    codegen->calls_held = false;
    if (codegen->current_function_info) {
        codegen->current_function_info->statement_pos = stmt->pos;
    }
    const int ok = generate_statement(codegen, checker, stmt);
    codegen_drop_held(codegen, outer);
    no_heap_note_position(codegen, stmt->pos);
    return ok;
}

// `v` of `if let v = expr`, in the then branch: field 1 of the nullable `raw`.
static void bind_if_let_value(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                              LLVMValueRef raw, Type* inner_type) {
    const IfLetStmtNode* il = (const IfLetStmtNode*)stmt;
    LLVMTypeRef inner_llvm = codegen_type_to_llvm(codegen, inner_type);
    LLVMValueRef val = LLVMBuildExtractValue(codegen->builder, raw, 1, il->var_name);
    LLVMValueRef alloca_v = codegen_alloc_local(codegen, inner_llvm, il->var_name);
    LLVMBuildStore(codegen->builder, val, alloca_v);
    ValueInfo* vi = value_info_new(il->var_name, alloca_v, inner_type);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add(codegen, vi);
    Variable* tv = variable_new(il->var_name, inner_type, stmt->pos);
    if (tv) {
        tv->is_initialized = 1;
        scope_add_variable(checker->current_scope, tv);
    }
}

// Desugar `if let v = expr { … } [else { … }]` to:
//   evaluate expr (TYPE_NULLABLE struct {i1 has_value, T value})
//   br has_value, .then, .else_or_skip
//   .then: alloca v; v = ExtractValue 1; codegen then_stmt
//   .else: codegen else_stmt if present
//   .exit
static int generate_if_let_stmt(CodeGenerator* codegen, TypeChecker* checker,
                                const ASTNode* stmt) {
    const IfLetStmtNode* il = (const IfLetStmtNode*)stmt;
    ASTNode* nullable = il->nullable_expr;
    ValueInfo* nv = codegen_generate_expression(codegen, checker, nullable);
    if (!nv) {
        return 0;
    }
    LLVMValueRef raw = nv->llvm_value;
    if (nv->is_lvalue && nv->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, nv->goo_type);
        if (lt) {
            raw = LLVMBuildLoad2(codegen->builder, lt, raw, "il_load");
        }
    }
    LLVMValueRef has_value = codegen_nullable_has_value(codegen, raw);
    LLVMBasicBlockRef then_bb = codegen_create_block(codegen, "iflet.then");
    LLVMBasicBlockRef else_bb = codegen_create_block(codegen, "iflet.else");
    LLVMBasicBlockRef exit_bb = codegen_create_block(codegen, "iflet.exit");
    LLVMBuildCondBr(codegen->builder, has_value, then_bb, else_bb);

    codegen_set_insert_point(codegen, then_bb);
    Type* inner_type = nv->goo_type ? nv->goo_type->data.nullable.base_type : NULL;
    scope_push(checker);
    if (il->var_name && inner_type) {
        bind_if_let_value(codegen, checker, stmt, raw, inner_type);
    }
    ASTNode* then_stmt = il->then_stmt;
    int then_ok = then_stmt ? codegen_generate_statement(codegen, checker, then_stmt) : 1;
    scope_pop(checker);
    // Only add the branch if the then block didn't already emit a
    // terminator (e.g. `return` inside `if let q = p { return ... }`
    // adds a ret, and a second br would be "terminator in middle of BB").
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, exit_bb);
    }

    codegen_set_insert_point(codegen, else_bb);
    ASTNode* else_stmt = il->else_stmt;
    int else_ok = else_stmt ? codegen_generate_statement(codegen, checker, else_stmt) : 1;
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, exit_bb);
    }

    codegen_set_insert_point(codegen, exit_bb);
    // If both branches terminated (e.g. both `return`), exit_bb has no
    // predecessors — no br instructions jump to it.  Emit `unreachable`
    // so the block is well-formed for the LLVM verifier.  The normal
    // fall-through case (at least one branch without a terminator) adds
    // a `br exit_bb`, giving exit_bb a predecessor, so this guard is a
    // no-op in that case.
    if (!LLVMGetFirstUse(LLVMBasicBlockAsValue(exit_bb))) {
        LLVMBuildUnreachable(codegen->builder);
    }
    value_info_free(nv);
    return then_ok && else_ok;
}

// gofmt-syntax-b Task 1: `L: stmt`. Stash the name in
// pending_label so a wrapped for/switch/select/type-switch's OWN
// push (cfctx_push_loop/cfctx_push_break_scope) tags its
// frame with it; then generate the wrapped statement normally.
// Any OTHER statement shape (not itself a construct that
// pushes) just leaves pending_label unconsumed — cleared
// unconditionally below so it can never leak onto some later,
// unrelated sibling statement's push.
//
// gofmt-syntax-b Task 2 (P1.6): every label also gets (or
// reuses) a real LLVMBasicBlockRef via
// cfctx_get_or_create_goto_block, so any `goto` in the
// function — forward or backward — has a branch target. LLVM
// blocks have no implicit fallthrough, so if the current block
// hasn't already terminated (this label directly follows an
// ordinary statement, not a goto/return/break), link it in
// with an explicit `br` before moving the insertion point.
static int generate_label_stmt(CodeGenerator* codegen, TypeChecker* checker,
                               const ASTNode* stmt) {
    const LabelStmtNode* label = (const LabelStmtNode*)stmt;
    LLVMBasicBlockRef label_bb = cfctx_get_or_create_goto_block(codegen, label->name);
    if (!label_bb) {
        codegen_error(codegen, stmt->pos, "too many labels in one function (max 64)");
        return 0;
    }
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, label_bb);
    }
    codegen_set_insert_point(codegen, label_bb);
    codegen->cfctx.pending_label = label->name;
    ASTNode* labelled = label->stmt;
    int ok = labelled ? codegen_generate_statement(codegen, checker, labelled) : 1;
    codegen->cfctx.pending_label = NULL;
    return ok;
}

static int generate_break_stmt(CodeGenerator* codegen, const ASTNode* stmt) {
    const int innermost = codegen->cfctx.loop_depth - 1;
    if (innermost < 0) {
        codegen_error(codegen, stmt->pos, "break outside loop");
        return 0;
    }
    // Free the arenas pushed INSIDE the loop we are breaking out of
    // (arena_loop_depth >= this loop's depth), before the branch — an
    // enclosing-loop arena (shallower depth) is left alive.
    scope_exit_free_arenas(codegen, codegen->cfctx.loop_depth);
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    codegen_emit_map_iter_ends(codegen, innermost, NULL);
    LLVMBuildBr(codegen->builder, codegen->cfctx.loop_break_bb[innermost]);
    // Subsequent statements in this block are unreachable; start a fresh
    // block so later codegen has a valid (dead) insertion point.
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.break"));
    return 1;
}

static int generate_continue_stmt(CodeGenerator* codegen, const ASTNode* stmt) {
    // A NULL continue target means the innermost scope is a break-only
    // switch/select with no enclosing loop — `continue` is illegal there.
    if (codegen->cfctx.loop_depth == 0 ||
        codegen->cfctx.loop_continue_bb[codegen->cfctx.loop_depth - 1] == NULL) {
        codegen_error(codegen, stmt->pos, "continue outside loop");
        return 0;
    }
    // Free the arenas pushed inside this loop iteration before jumping
    // to the loop post/condition; the next iteration re-creates them.
    scope_exit_free_arenas(codegen, codegen->cfctx.loop_depth);
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    LLVMBuildBr(codegen->builder,
                codegen->cfctx.loop_continue_bb[codegen->cfctx.loop_depth - 1]);
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.continue"));
    return 1;
}

// gofmt-syntax-b Task 1: `break L` — walk the break-scope stack
// top-down (innermost first, matching Go's "nearest enclosing
// labeled statement" rule) for a frame tagged with L. Unlike
// bare `break`, a labeled break may match ANY frame kind (loop
// OR switch/select/type-switch) at ANY depth, not just the
// innermost — cfctx_find_label (codegen_cfctx.h) is that walk.
static int generate_break_label_stmt(CodeGenerator* codegen, const ASTNode* stmt) {
    const BreakLabelStmtNode* bl = (const BreakLabelStmtNode*)stmt;
    int target = cfctx_find_label(&codegen->cfctx, bl->label);
    if (target < 0) {
        codegen_error(codegen, stmt->pos, "label '%s' not defined or not enclosing",
                      bl->label);
        return 0;
    }
    // Free every arena pushed at or inside the target frame — same
    // formula as bare `break` (which passes loop_depth, i.e. the
    // target-plus-one for the innermost frame); generalized to
    // target+1 for an arbitrary enclosing frame.
    scope_exit_free_arenas(codegen, target + 1);
    codegen_emit_loop_scope_releases(codegen, target + 1);
    codegen_emit_map_iter_ends(codegen, target, NULL);
    LLVMBuildBr(codegen->builder, codegen->cfctx.loop_break_bb[target]);
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.break"));
    return 1;
}

// gofmt-syntax-b Task 1: `continue L` — same stack walk as
// `break L`, but restricted to loop_is_loop==1 frames: Go only
// lets `continue` target an enclosing FOR, never a switch/
// select even if that construct happens to carry the label —
// cfctx_find_loop_label (codegen_cfctx.h) is that restricted walk.
static int generate_continue_label_stmt(CodeGenerator* codegen, const ASTNode* stmt) {
    const ContinueLabelStmtNode* cl = (const ContinueLabelStmtNode*)stmt;
    int target = cfctx_find_loop_label(&codegen->cfctx, cl->label);
    if (target < 0) {
        codegen_error(codegen, stmt->pos, "label '%s' not defined or not enclosing",
                      cl->label);
        return 0;
    }
    scope_exit_free_arenas(codegen, target + 1);
    codegen_emit_loop_scope_releases(codegen, target + 1);
    // `continue L` keeps loop L, and so its iterator, alive. A plain
    // `continue` above ends nothing for the same reason.
    codegen_emit_map_iter_ends(codegen, target + 1, NULL);
    LLVMBuildBr(codegen->builder, codegen->cfctx.loop_continue_bb[target]);
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.continue"));
    return 1;
}

// arena-goto fix: free every arena this goto EXITS before the
// branch, exactly like break/continue above. Unlike those,
// goto has no loop-depth relationship to its target at all —
// only arena LEXICAL nesting matters — so the free count comes
// from the target label's arena-nesting depth, computed at
// type-check time (type_check_statement's AST_GOTO_STMT case,
// type_checker.c) and looked up here by name from the SAME
// checker->tc_fctx.goto_label_names table that case walks. The checker
// has already proven that depth's arena-chain is a prefix of
// this goto's own (else it rejected the program with "goto
// into arena block is not supported" before codegen ever
// ran), so every arena from that depth up to the goto's
// current codegen->arena_depth is safe to free and none of
// them are shared with the label's continuation.
static int goto_target_arena_depth(const TypeChecker* checker, const char* label) {
    if (!checker || !label) {
        return 0;
    }
    for (size_t i = 0; i < checker->tc_fctx.goto_label_count; i++) {
        if (checker->tc_fctx.goto_label_names[i] &&
            strcmp(checker->tc_fctx.goto_label_names[i], label) == 0) {
            return (int)checker->tc_fctx.goto_label_arena_depth[i];
        }
    }
    return 0;
}

// gofmt-syntax-b Task 2 (P1.6): `goto L`. The type checker has
// already proven L is declared somewhere in this function
// (positioned "undefined label" error otherwise, well before
// codegen runs) — get or (for a goto that lexically precedes
// its label, i.e. a backward jump) create L's block and branch
// to it unconditionally.
static int generate_goto_stmt(CodeGenerator* codegen, const TypeChecker* checker,
                              const ASTNode* stmt) {
    const GotoStmtNode* got = (const GotoStmtNode*)stmt;
    scope_exit_free_arenas_to_depth(codegen, goto_target_arena_depth(checker, got->label));
    // A `goto` leaving a loop releases every loop-scoped local at or
    // inside the innermost scope it departs.
    //
    // A BACKWARD goto INSIDE its own iteration would be wrong here: it
    // passes the same depth, releases this iteration's locals, and then
    // jumps to a label that may still read one. That is unreachable for
    // a different and stronger reason than this function -- release_decision
    // has no arm for a label or a goto, so BOTH fall to its `default:`
    // and mark the whole function unreadable. Every local in a function
    // containing a goto therefore reads RELEASE_NO_UNKNOWN and no
    // release site exists to emit.
    //
    // MEASURED, not assumed, and an earlier comment here asserted a
    // WRONG reason: it claimed condition 6 marks a local that a later
    // statement reads. Condition 6 marks STORES, and a read is not a
    // store. Pinned by the release_decision row for a goto function --
    // if that walk ever learns labels, this function needs the real fix.
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    codegen_emit_map_iter_ends(codegen, 0, got->label);
    LLVMBasicBlockRef target = cfctx_get_or_create_goto_block(codegen, got->label);
    if (!target) {
        codegen_error(codegen, stmt->pos, "too many labels in one function (max 64)");
        return 0;
    }
    LLVMBuildBr(codegen->builder, target);
    // Fresh dead-code continuation block, SAME pattern as break/
    // continue above — NOT the block-level terminated-block skip
    // this task's own design note initially assumed. Probed and
    // rejected: `codegen_generate_block_stmt`'s guard does not
    // merely skip the dead statements after a goto, it `break`s
    // the whole statement-list loop, so any LABEL textually
    // following the goto in the same block (the ordinary forward-
    // goto shape, e.g. `goto Skip; ...; Skip: ...`) would never get
    // positioned at all — an unreachable, unterminated orphan
    // block, an LLVM verifier failure. Giving the dead tail its own
    // insertion point lets that later AST_LABEL_STMT run normally
    // and correctly reuse/position the real target block.
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.goto"));
    return 1;
}

// gofmt-syntax-b Task 3 (P1.7): `fallthrough` — br to the
// CURRENT case body's fallthrough target, pushed by
// codegen_generate_switch_stmt (switch_codegen.c) around
// each clause body's emission; top of stack is always the
// innermost/currently-emitting case body. The type checker
// (type_check_switch_like_body) has already proven this is
// legal — final statement of a non-last expression-switch
// clause — before codegen ever runs; the guards below are
// defensive only (mirrors cfctx_push_loop's "too deep"
// convention, codegen_cfctx.h).
static int generate_fallthrough_stmt(CodeGenerator* codegen, const ASTNode* stmt) {
    if (codegen->cfctx.fallthrough_depth == 0 ||
        codegen->cfctx.fallthrough_target_bb[codegen->cfctx.fallthrough_depth - 1] == NULL) {
        codegen_error(codegen, stmt->pos, "fallthrough has no target");
        return 0;
    }
    LLVMBuildBr(codegen->builder,
                codegen->cfctx.fallthrough_target_bb[codegen->cfctx.fallthrough_depth - 1]);
    // Same dead-code-continuation pattern as break/continue/goto
    // above — fallthrough is a terminator, so subsequent (illegal,
    // per the type checker) statements in this clause body still
    // get a valid, if dead, insertion point.
    codegen_set_insert_point(codegen, codegen_create_block(codegen, "after.fallthrough"));
    return 1;
}

static int generate_statement(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
    switch (stmt->type) {
        case AST_BLOCK_STMT:
            return codegen_generate_block_stmt(codegen, checker, stmt);
        case AST_EXPR_STMT:
            return codegen_generate_expr_stmt(codegen, checker, stmt);
        case AST_VAR_DECL:
            return codegen_generate_var_decl(codegen, checker, stmt);
        case AST_CONST_DECL:
            // Local const inside a function body (`const n = 64`). Reuses the
            // package-const emitter; the resulting ValueInfo is added to the
            // function-scoped value table so reads within the body resolve it.
            return codegen_generate_const_decl(codegen, checker, stmt);
        case AST_MULTI_ASSIGN:
            return codegen_generate_multi_assign(codegen, checker, stmt);
        case AST_IF_STMT:
            return codegen_generate_if_stmt(codegen, checker, stmt);
        case AST_IF_LET_STMT:
            return generate_if_let_stmt(codegen, checker, stmt);
        case AST_LABEL_STMT:
            return generate_label_stmt(codegen, checker, stmt);
        case AST_FOR_STMT:
            return codegen_generate_for_stmt(codegen, checker, stmt);
        case AST_RETURN_STMT:
            return codegen_generate_return_stmt(codegen, checker, stmt);
        case AST_GO_STMT:
            return codegen_generate_go_stmt(codegen, checker, stmt);
        case AST_DEFER_STMT:
            return codegen_generate_defer_stmt(codegen, checker, stmt);
        case AST_SELECT_STMT:
            return codegen_generate_select_stmt(codegen, checker, stmt);
        case AST_SWITCH_STMT:
            return codegen_generate_switch_stmt(codegen, checker, stmt);
        case AST_TYPE_SWITCH:
            return codegen_generate_type_switch_stmt(codegen, checker, stmt);
        case AST_UNSAFE_STMT:
            return codegen_generate_unsafe_stmt(codegen, checker, stmt);
        case AST_ASM_STMT:
            return codegen_generate_asm_stmt(codegen, checker, stmt);
        case AST_ARENA_BLOCK:
            return codegen_generate_arena_stmt(codegen, checker, stmt);
        case AST_BREAK_STMT:
            return generate_break_stmt(codegen, stmt);
        case AST_CONTINUE_STMT:
            return generate_continue_stmt(codegen, stmt);
        case AST_BREAK_LABEL_STMT:
            return generate_break_label_stmt(codegen, stmt);
        case AST_CONTINUE_LABEL_STMT:
            return generate_continue_label_stmt(codegen, stmt);
        case AST_GOTO_STMT:
            return generate_goto_stmt(codegen, checker, stmt);
        case AST_FALLTHROUGH_STMT:
            return generate_fallthrough_stmt(codegen, stmt);
        case AST_COMPTIME_BLOCK: {
            // M11-block-dispatch: `comptime { ... }` blocks produce no
            // runtime code in the MVP scope. The type checker already
            // validated the body in subtask M11-types-const-stub; here
            // we simply emit nothing for the block, treating it as a
            // pure compile-time-only construct. A future task can lift
            // the values escaping from a comptime block to outer-scope
            // constants — out of scope for the MVP.
            return 1;
        }
        default:
            codegen_error(codegen, stmt->pos, "Unknown statement type for code generation");
            return 0;
    }
}
#if LLVM_AVAILABLE

// Generate a statement list in a scope of its own: the statements of a block, or
// the body of a `case` clause.
int codegen_generate_scoped_statements(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* first) {
    // Block scope: bindings declared inside this block must not outlive it.
    // Snapshot the value-table high-water mark and truncate back to it on the
    // way out, so an inner `x := ...` cannot leak past the block (Go scoping).
    // Mirrors the match-arm teardown in composite_codegen.c. We reset the size
    // without freeing the truncated ValueInfo* (matching existing behavior;
    // the leak is a separate follow-up).
    size_t pre_block_vt_size = vscope_enter(codegen);

    // The checker scope needs the same block boundary as the value table.
    // Codegen mirrors each local into checker->current_scope so a later
    // type_check_call_expr re-check of `f()` can resolve `f`. Without a
    // scope of its own, a sibling block's second `f := ...` hit a duplicate
    // in the shared scope, was dropped, and the re-check resolved `f` to the
    // FIRST block's variable (wrong result type, then a crash in LLVM).
    const Scope* block_parent_scope = checker->current_scope;
    scope_push(checker);

    int ok = 1;
    for (ASTNode* current = first; current; current = current->next) {
        // Skip emission once the current block already has a terminator (e.g.
        // an if-let whose branches both return left an `unreachable` exit_bb);
        // appending later statements would put a terminator mid-block.
        if (LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
            break;
        if (!codegen_generate_statement(codegen, checker, current)) {
            ok = 0;
            break;
        }
    }

    // Restore on every exit path, the error path included.
    scope_pop(checker);
    GOO_ASSERT(checker->current_scope == block_parent_scope);
    vscope_exit(codegen, pre_block_vt_size);
    return ok;
}
#endif

int codegen_generate_block_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_BLOCK_STMT) return 0;
    return codegen_generate_scoped_statements(codegen, checker,
                                              ((BlockStmtNode*)stmt)->statements);
#endif
}

int codegen_generate_expr_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_EXPR_STMT) return 0;
    
    ExprStmtNode* expr_stmt = (ExprStmtNode*)stmt;
    
    // Generate the expression (result is discarded)
    ValueInfo* result = codegen_generate_expression(codegen, checker, expr_stmt->expr);
    if (!result) {
        return 0;
    }
    
    value_info_free(result);
    return 1;
#endif
}

int codegen_generate_if_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_IF_STMT) return 0;
    
    IfStmtNode* if_stmt = (IfStmtNode*)stmt;
    
    // Generate condition
    ValueInfo* condition = codegen_generate_expression(codegen, checker, if_stmt->condition);
    if (!condition) {
        return 0;
    }
    
    // Create basic blocks
    LLVMBasicBlockRef then_block = codegen_create_block(codegen, "if.then");
    LLVMBasicBlockRef else_block = if_stmt->else_stmt ? codegen_create_block(codegen, "if.else") : NULL;
    LLVMBasicBlockRef merge_block = codegen_create_block(codegen, "if.merge");
    
    // Auto-load if the condition is an lvalue (e.g. a bare field selector
    // like `if p.A` — the selector returns the field's ADDRESS; branching
    // on it is a verifier error, not a bool test).
    LLVMValueRef cond_val = condition->llvm_value;
    if (condition->is_lvalue && condition->goo_type) {
        LLVMTypeRef ct = codegen_type_to_llvm(codegen, condition->goo_type);
        if (ct) cond_val = LLVMBuildLoad2(codegen->builder, ct, cond_val, "cond_load");
    }
    value_info_free(condition);

    LLVMBuildCondBr(codegen->builder, cond_val, then_block, else_block ? else_block : merge_block);
    
    // Generate then block
    codegen_set_insert_point(codegen, then_block);
    if (!codegen_generate_statement(codegen, checker, if_stmt->then_stmt)) {
        return 0;
    }
    
    // Branch to merge block if no terminator
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, merge_block);
    }
    
    // Generate else block if present
    if (else_block) {
        codegen_set_insert_point(codegen, else_block);
        if (!codegen_generate_statement(codegen, checker, if_stmt->else_stmt)) {
            return 0;
        }
        
        // Branch to merge block if no terminator
        if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
            LLVMBuildBr(codegen->builder, merge_block);
        }
    }
    
    // Continue with merge block
    codegen_set_insert_point(codegen, merge_block);
    
    return 1;
#endif
}
#if LLVM_AVAILABLE

// Auto-load an lvalue: a selector/index returns the field address, which
// must be dereferenced to the value before it is used as one.
void codegen_load_lvalue_in_place(CodeGenerator* codegen, ValueInfo* value, const char* name) {
    if (value->is_lvalue && value->goo_type) {
        LLVMTypeRef type = codegen_type_to_llvm(codegen, value->goo_type);
        if (type) {
            value->llvm_value =
                LLVMBuildLoad2(codegen->builder, type, value->llvm_value, name);
            value->is_lvalue = 0;
        }
    }
}

// Unsafe statement generation
int codegen_generate_unsafe_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_UNSAFE_STMT) return 0;
    
    UnsafeStmtNode* unsafe_stmt = (UnsafeStmtNode*)stmt;
    
    // For now, unsafe blocks are just transparent - they contain the actual unsafe operations
    // In the future, we might want to add runtime checks or metadata here
    
    // Generate the body of the unsafe block
    return codegen_generate_statement(codegen, checker, unsafe_stmt->body);
#endif
}

// Arena region statement generation
//
// Arena-regions Task 6: allocate a real arena on entry, push it so 7c's
// gate routes the body's non-escaping allocations into it
// (codegen_arena_eligible / codegen_emit_alloc), and free it on normal
// fall-through exit. See docs/superpowers/specs/2026-07-07-arena-6-
// arena-free-at-block-exit-design.md for the soundness argument.
//
// Free-only-on-fall-through is deliberate: a `return`/`break`/`continue`
// inside the body already emitted a terminator and branched away before
// reaching the free, so on those paths the arena leaks (safe — no worse
// than today's allocate-and-leak baseline) rather than risking a
// free-before-jump or a double free. Nothing reachable after the block can
// still point into this arena: an escaping value (or a value embedded in
// an escaping value, via 7b's field-taint union) is routed to the heap by
// 7c, never the arena — so freeing the whole arena cannot dangle a live
// pointer.
int codegen_generate_arena_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_ARENA_BLOCK) return 0;
    ArenaBlockNode* arena_blk = (ArenaBlockNode*)stmt;

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef size_type = LLVMInt64TypeInContext(ctx);

    // get-or-declare goo_arena_new : i8* (i64) — same LLVMGetNamedFunction-
    // or-LLVMAddFunction pattern codegen_emit_alloc uses for goo_arena_alloc
    // (both are already declared into the module by
    // runtime_functions_declare, so this normally just looks them
    // up; the fallback keeps this function safe to call standalone, e.g.
    // from a lightweight test harness that skips that declaration pass).
    LLVMTypeRef new_fn_ty = LLVMFunctionType(ptr_type, &size_type, 1, 0);
    LLVMValueRef new_fn = LLVMGetNamedFunction(codegen->module, "goo_arena_new");
    if (!new_fn) new_fn = LLVMAddFunction(codegen->module, "goo_arena_new", new_fn_ty);

    LLVMTypeRef free_fn_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
    LLVMValueRef free_fn = LLVMGetNamedFunction(codegen->module, "goo_arena_free");
    if (!free_fn) free_fn = LLVMAddFunction(codegen->module, "goo_arena_free", free_fn_ty);

    // 0 lets the runtime pick GOO_ARENA_DEFAULT_BLOCK_SIZE (arena.c).
    LLVMValueRef zero_size = LLVMConstInt(size_type, 0, 0);
    LLVMValueRef arena = LLVMBuildCall2(codegen->builder, new_fn_ty, new_fn, &zero_size, 1, "arena_new");

    codegen_arena_push(codegen, arena);
    int ok = codegen_generate_statement(codegen, checker, arena_blk->body);
    codegen_arena_pop(codegen);
    if (!ok) return 0;

    // Free ONLY on normal fall-through: any return/break/continue inside
    // the body already emitted a terminator and jumped away, so this point
    // is reachable iff control fell off the end of the body.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildCall2(codegen->builder, free_fn_ty, free_fn, &arena, 1, "");
    }
    return 1;
#endif
}

// Inline assembly statement generation
int codegen_generate_asm_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_ASM_STMT) return 0;
    
    AsmStmtNode* asm_stmt = (AsmStmtNode*)stmt;
    
    // Create inline assembly function type (void -> void for now)
    LLVMTypeRef func_type = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context), NULL, 0, 0);
    
    // Create inline assembly with the provided assembly code
    const char* constraints = "~{dirflag},~{fpsr},~{flags}"; // Basic x86 clobbers
    
    LLVMValueRef inline_asm = LLVMGetInlineAsm(func_type, 
                                               asm_stmt->assembly_code, strlen(asm_stmt->assembly_code),
                                               (char*)constraints, strlen(constraints),
                                               1, 1, LLVMInlineAsmDialectIntel, 0);
    
    // Call the inline assembly
    LLVMBuildCall2(codegen->builder, func_type, inline_asm, NULL, 0, "inline_asm");
    
    return 1;
#endif
}
#endif
