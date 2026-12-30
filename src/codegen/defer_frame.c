#include "src/codegen/defer_frame.h"
#include "goo_assert.h"

// ---- defer pre-pass (file-static: codegen_setup_defer_frame reads the result at once) ---
//
// Since #528 EVERY function with a `defer` uses a goo_defer_frame_t, so a
// panic can find its deferred calls. The pre-pass answers two questions:
//   1. does the body hold a `defer` at all (then it needs a frame), and
//   2. can one `defer` statement run more than once in a single call (then
//      its env must be heap allocated, because one stack slot cannot hold the
//      values of two executions). That is true for a `defer` lexically nested
//      under a for/range loop, and for any `defer` in a function that holds a
//      `goto`, because a backward jump repeats a statement with no loop.
// Only real iteration counts as "loop-nested" — switch/select/
// if/match/try/catch/unsafe/arena/label do not repeat their body, so a
// defer under one of THOSE alone is exactly as expressible as a defer under
// a plain `if` (one conditional execution, no per-iteration multiplication)
// and keeps the inline env. `for_depth` therefore only increments
// across AST_FOR_STMT (ForStmtNode covers both C-style and range `for` —
// range_expr non-NULL selects the range-desugared form — so one case
// handles both).
//
// COVERAGE / MAINTENANCE CONTRACT: this walker must reach EVERY statement
// list a function body can transitively contain — including statement
// bodies nested inside EXPRESSIONS (`catch { ... }` bodies, match-case
// bodies), which is why the expression node kinds are walked too, not just
// statement containers. A container missed here makes a loop-nested defer
// under it silently take the static single-slot path — historically a
// silent run-once-with-last-snapshot miscompile (review finding 2026-07-10:
// AST_ARENA_BLOCK, AST_LABEL_STMT, and CatchExprNode.catch_body were all
// missing). Two defenses exist: (1) any NEW node type that carries a
// statement list, a wrapped statement, or expression children MUST be added
// to this switch, and (2) defer_place_env (statement_codegen.c) re-checks the
// real loop frames of cfctx and refuses an inline env inside a loop — an
// "internal" error, never a silent miscompile — so a future gap here
// surfaces at compile time.
// AST_FUNC_LIT is the one deliberate non-recursion: a literal is codegen'd
// as its own function with its OWN pre-pass call (codegen_generate_func_lit),
// so its defers are that function's concern, not the enclosing one's.
static int g_defer_seen;       // the body holds at least one `defer`
static int g_defer_count;      // how many `defer` statements the body holds
static int g_defer_in_loop;    // a `defer` sits under a for/range loop
static int g_defer_has_goto;   // the body holds a `goto`

static void defer_prepass_walk(ASTNode* n, int for_depth) {
    for (; n; n = n->next) {
        switch (n->type) {
            case AST_GOTO_STMT: g_defer_has_goto = 1; break;
            case AST_DEFER_STMT:
                g_defer_seen = 1;
                g_defer_count++;
                if (for_depth > 0) { g_defer_in_loop = 1; }
                // The deferred call's arguments can themselves contain a
                // statement-bearing expression (a catch body) — keep walking.
                defer_prepass_walk(((DeferStmtNode*)n)->call, for_depth);
                break;
            case AST_FOR_STMT: {
                ForStmtNode* s = (ForStmtNode*)n;
                // init and range_expr evaluate once, at the loop's own
                // depth; condition/post re-evaluate per iteration and the
                // body runs per iteration — those three at depth + 1.
                defer_prepass_walk(s->init, for_depth);
                defer_prepass_walk(s->range_expr, for_depth);
                defer_prepass_walk(s->condition, for_depth + 1);
                defer_prepass_walk(s->post, for_depth + 1);
                defer_prepass_walk(s->body, for_depth + 1);
                break;
            }

            // --- statement containers ---
            case AST_BLOCK_STMT: defer_prepass_walk(((BlockStmtNode*)n)->statements, for_depth); break;
            case AST_EXPR_STMT:  defer_prepass_walk(((ExprStmtNode*)n)->expr, for_depth); break;
            case AST_IF_STMT: {
                IfStmtNode* s = (IfStmtNode*)n;
                defer_prepass_walk(s->condition, for_depth);
                defer_prepass_walk(s->then_stmt, for_depth);
                defer_prepass_walk(s->else_stmt, for_depth);
                break;
            }
            case AST_IF_LET_STMT: {
                IfLetStmtNode* s = (IfLetStmtNode*)n;
                defer_prepass_walk(s->nullable_expr, for_depth);
                defer_prepass_walk(s->then_stmt, for_depth);
                defer_prepass_walk(s->else_stmt, for_depth);
                break;
            }
            case AST_SWITCH_STMT: {
                SwitchStmtNode* s = (SwitchStmtNode*)n;
                defer_prepass_walk(s->tag, for_depth);
                defer_prepass_walk(s->cases, for_depth);
                break;
            }
            case AST_CASE_CLAUSE: {
                CaseClauseNode* c = (CaseClauseNode*)n;
                defer_prepass_walk(c->exprs, for_depth);
                defer_prepass_walk(c->body, for_depth);
                break;
            }
            case AST_TYPE_SWITCH: {
                TypeSwitchNode* s = (TypeSwitchNode*)n;
                defer_prepass_walk(s->expr, for_depth);
                defer_prepass_walk(s->cases, for_depth);
                break;
            }
            case AST_TYPE_CASE:   defer_prepass_walk(((TypeCaseNode*)n)->body, for_depth); break;
            case AST_SELECT_STMT: defer_prepass_walk(((SelectStmtNode*)n)->cases, for_depth); break;
            case AST_SELECT_CASE: {
                SelectCaseNode* c = (SelectCaseNode*)n;
                defer_prepass_walk(c->comm, for_depth);
                defer_prepass_walk(c->body, for_depth);
                break;
            }
            case AST_UNSAFE_STMT:    defer_prepass_walk(((UnsafeStmtNode*)n)->body, for_depth); break;
            case AST_ARENA_BLOCK:    defer_prepass_walk(((ArenaBlockNode*)n)->body, for_depth); break;
            case AST_COMPTIME_BLOCK: defer_prepass_walk(((ComptimeBlockNode*)n)->body, for_depth); break;
            case AST_CONTRACT_BLOCK: defer_prepass_walk(((ContractBlockNode*)n)->clauses, for_depth); break;
            case AST_LABEL_STMT:     defer_prepass_walk(((LabelStmtNode*)n)->stmt, for_depth); break;
            case AST_GO_STMT:        defer_prepass_walk(((GoStmtNode*)n)->call, for_depth); break;
            case AST_RETURN_STMT:    defer_prepass_walk(((ReturnStmtNode*)n)->values, for_depth); break;
            case AST_VAR_DECL:       defer_prepass_walk(((VarDeclNode*)n)->values, for_depth); break;
            case AST_CONST_DECL:     defer_prepass_walk(((ConstDeclNode*)n)->values, for_depth); break;
            case AST_MULTI_ASSIGN: {
                MultiAssignNode* m = (MultiAssignNode*)n;
                defer_prepass_walk(m->targets, for_depth);
                defer_prepass_walk(m->values, for_depth);
                break;
            }

            // --- expressions: can carry a statement body directly (catch/
            // match) or reach one through their children ---
            case AST_BINARY_EXPR: {
                BinaryExprNode* b = (BinaryExprNode*)n;
                defer_prepass_walk(b->left, for_depth);
                defer_prepass_walk(b->right, for_depth);
                break;
            }
            case AST_UNARY_EXPR:   defer_prepass_walk(((UnaryExprNode*)n)->operand, for_depth); break;
            case AST_POSTFIX_EXPR: defer_prepass_walk(((PostfixExprNode*)n)->operand, for_depth); break;
            case AST_CALL_EXPR: {
                CallExprNode* c = (CallExprNode*)n;
                defer_prepass_walk(c->function, for_depth);
                defer_prepass_walk(c->args, for_depth);
                break;
            }
            case AST_INDEX_EXPR: {
                IndexExprNode* ix = (IndexExprNode*)n;
                defer_prepass_walk(ix->expr, for_depth);
                defer_prepass_walk(ix->index, for_depth);
                break;
            }
            case AST_SELECTOR_EXPR: defer_prepass_walk(((SelectorExprNode*)n)->expr, for_depth); break;
            case AST_SLICE_EXPR:    defer_prepass_walk(((SliceLitNode*)n)->elements, for_depth); break;
            case AST_SLICE_INDEX_EXPR: {
                SliceIndexExprNode* s = (SliceIndexExprNode*)n;
                defer_prepass_walk(s->expr, for_depth);
                defer_prepass_walk(s->low, for_depth);
                defer_prepass_walk(s->high, for_depth);
                break;
            }
            case AST_ARRAY_LITERAL: defer_prepass_walk(((ArrayLitNode*)n)->elements, for_depth); break;
            case AST_KEYED_ELEMENT: {
                KeyedElementNode* k = (KeyedElementNode*)n;
                defer_prepass_walk(k->key, for_depth);
                defer_prepass_walk(k->value, for_depth);
                break;
            }
            // AST_PAREN_EXPR is a repurposed map-literal slot (MapLitNode).
            case AST_PAREN_EXPR: {
                MapLitNode* m = (MapLitNode*)n;
                defer_prepass_walk(m->keys, for_depth);
                defer_prepass_walk(m->values, for_depth);
                break;
            }
            case AST_STRUCT_LITERAL: defer_prepass_walk(((StructLiteralNode*)n)->field_values, for_depth); break;
            case AST_TRY_EXPR:       defer_prepass_walk(((TryExprNode*)n)->expr, for_depth); break;
            case AST_CATCH_EXPR: {
                // catch_body is a full statement list nested inside an
                // EXPRESSION — the reason this walker recurses into
                // expressions at all (verified miscompile shape before this
                // coverage: `x := f() catch e { for { defer ... } ... }`).
                CatchExprNode* ce = (CatchExprNode*)n;
                defer_prepass_walk(ce->expr, for_depth);
                defer_prepass_walk(ce->catch_body, for_depth);
                break;
            }
            case AST_MATCH_EXPR: {
                MatchExprNode* m = (MatchExprNode*)n;
                defer_prepass_walk(m->expr, for_depth);
                defer_prepass_walk(m->cases, for_depth);
                break;
            }
            case AST_MATCH_CASE: {
                MatchCaseNode* mc = (MatchCaseNode*)n;
                defer_prepass_walk(mc->guard, for_depth);
                defer_prepass_walk(mc->body, for_depth);
                break;
            }
            case AST_TYPE_ASSERT: defer_prepass_walk(((TypeAssertNode*)n)->expr, for_depth); break;
            case AST_ADDR_OF:     defer_prepass_walk(((AddrOfNode*)n)->operand, for_depth); break;

            default: break;  // leaves (identifier, literal, type nodes) and
                             // AST_FUNC_LIT (deliberate — see contract above)
        }
    }
}

// Must equal GOO_DEFER_INLINE_ENTRIES (include/runtime.h), which codegen does
// not include. src/runtime/defer.c holds a _Static_assert on the frame size, so
// a drift between the two fails the build of the runtime.
#define DEFER_FRAME_INLINE_ENTRIES 4

// Build the LLVM type for goo_defer_frame_t (include/runtime.h). Only its
// size and alignment matter to codegen: the runtime owns every field. A
// literal (unnamed) struct type is interned per LLVMContext, so every call
// gets the SAME LLVMTypeRef.
//   { prev, state, entries : ptr; len, cap : i64;
//     inline_entries : [DEFER_FRAME_INLINE_ENTRIES x { fn, env : ptr; env_heap : i32 }] }
LLVMTypeRef codegen_get_defer_frame_type(const CodeGenerator* codegen) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef size_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef entry_fields[] = { ptr_ty, ptr_ty, LLVMInt32TypeInContext(ctx) };
    LLVMTypeRef entry_ty = LLVMStructTypeInContext(ctx, entry_fields, 3, 0);
    LLVMTypeRef fields[] = { ptr_ty, ptr_ty, ptr_ty, size_ty, size_ty,
                             LLVMArrayType(entry_ty, DEFER_FRAME_INLINE_ENTRIES) };
    return LLVMStructTypeInContext(ctx, fields, 6, 0);
}

// Give this function a defer frame when its body holds a `defer`, and link the
// frame into the goroutine's chain. Must run in the entry block, before any
// body code, so that every exit site generated later finds the frame.
// The link stores below reset every header field, so codegen stores no zero
// over the frame: that would be a 136-byte memset on the path of every call.
// A function with no `defer` is left unchanged.
void codegen_setup_defer_frame(const CodeGenerator* codegen, FunctionInfo* func_info,
                               ASTNode* body) {
    // Once for each function: a second call would make a second frame and
    // orphan the records pushed on the first.
    GOO_ASSERT(func_info->defer_frame == NULL);
    g_defer_seen = 0;
    g_defer_count = 0;
    g_defer_in_loop = 0;
    g_defer_has_goto = 0;
    defer_prepass_walk(body, 0);
    func_info->has_defer = g_defer_seen;
    func_info->defer_inline_env = g_defer_seen && !g_defer_in_loop && !g_defer_has_goto;
    // Each defer statement runs at most once, so at most DEFER_FRAME_INLINE_ENTRIES
    // of them fill the frame's own array and a push never needs to grow it.
    func_info->defer_inline_push = func_info->defer_inline_env &&
                                   g_defer_count <= DEFER_FRAME_INLINE_ENTRIES;
    if (!func_info->has_defer) { return; }

    LLVMContextRef ctx = codegen->context;
    LLVMBuilderRef b = codegen->builder;
    LLVMTypeRef frame_ty = codegen_get_defer_frame_type(codegen);
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMValueRef frame = LLVMBuildAlloca(b, frame_ty, "defer_frame");
    func_info->defer_frame = frame;

    // Link the frame into the chain in IR, the same fields goo_defer_enter sets
    // (src/runtime/defer.c). One runtime call instead of one call plus a
    // frame reset: the runtime is built without -O, so each call is expensive.
    // goo_defer_state_t keeps `head` at offset 0, so a plain ptr load/store
    // reaches it.
    LLVMTypeRef state_fn_ty = LLVMFunctionType(ptr_ty, NULL, 0, 0);
    LLVMValueRef state_fn = LLVMGetNamedFunction(codegen->module, "goo_defer_current_state");
    if (!state_fn) {
        state_fn = LLVMAddFunction(codegen->module, "goo_defer_current_state", state_fn_ty);
    }
    LLVMValueRef st = LLVMBuildCall2(b, state_fn_ty, state_fn, NULL, 0, "defer_state");

    LLVMValueRef old_head = LLVMBuildLoad2(b, ptr_ty, st, "defer_old_head");
    LLVMBuildStore(b, old_head, LLVMBuildStructGEP2(b, frame_ty, frame, 0, "defer_prev"));
    LLVMBuildStore(b, st, LLVMBuildStructGEP2(b, frame_ty, frame, 1, "defer_state_p"));
    LLVMBuildStore(b, LLVMBuildStructGEP2(b, frame_ty, frame, 5, "defer_inline"),
                   LLVMBuildStructGEP2(b, frame_ty, frame, 2, "defer_entries"));
    LLVMBuildStore(b, LLVMConstInt(i64_ty, 0, 0), LLVMBuildStructGEP2(b, frame_ty, frame, 3, "defer_len"));
    LLVMBuildStore(b, LLVMConstInt(i64_ty, DEFER_FRAME_INLINE_ENTRIES, 0),
                   LLVMBuildStructGEP2(b, frame_ty, frame, 4, "defer_cap"));
    LLVMBuildStore(b, frame, st);
}
