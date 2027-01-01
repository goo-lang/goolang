// Lowers the switch and type switch statements.
#include "codegen.h"
#include "types.h"
#include "value_scope.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include "src/codegen/statement_codegen_internal.h"

#if LLVM_AVAILABLE

// `tag == value`, as the program would write it. A switch must not have its own
// equality: it then accepts other operands than `==` and compares them in
// another way. Returns an i1, or NULL after a diagnostic.
static LLVMValueRef switch_case_equal(CodeGenerator* codegen, TypeChecker* checker,
                                      ASTNode* tag, ASTNode* value) {
    BinaryExprNode equal = {
        .base = {.type = AST_BINARY_EXPR, .pos = value->pos,
                 .node_type = type_checker_get_builtin(checker, TYPE_BOOL)},
        .left = tag,
        .operator = TOKEN_EQ,
        .right = value,
    };
    ValueInfo* result = codegen_generate_expression(codegen, checker, &equal.base);
    if (!result) {
        return NULL;
    }
    LLVMValueRef bit = result->llvm_value;
    value_info_free(result);
    return bit;
}

// Tests each case value in the order of the source, and branches to the body of
// the first one that equals the tag.
static bool switch_case_tests(CodeGenerator* codegen, TypeChecker* checker, const SwitchStmtNode* sw,
                              LLVMBasicBlockRef* body_blocks) {
    size_t i = 0;
    for (ASTNode* c = sw->cases; c != NULL; c = c->next, i++) {
        const CaseClauseNode* clause = (const CaseClauseNode*)c;
        for (ASTNode* e = clause->exprs; e != NULL; e = e->next) {
            LLVMValueRef cmp = switch_case_equal(codegen, checker, sw->tag, e);
            if (cmp == NULL) {
                return false;
            }
            LLVMBasicBlockRef next_test = codegen_create_block(codegen, "switch.test");
            LLVMBuildCondBr(codegen->builder, cmp, body_blocks[i], next_test);
            codegen_set_insert_point(codegen, next_test);
        }
    }
    return true;
}
#endif

// Expression switch lowering. A Go switch has no implicit fallthrough, so it
// lowers to a chain of equality comparisons: each case expression is compared
// against the tag, branching to that clause's body on a match or to the next
// test otherwise. If no case matches, control flows to the default clause (if
// present) or to the merge block. Each clause body branches to merge.
int codegen_generate_switch_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for switch statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_SWITCH_STMT) return 0;

    SwitchStmtNode* sw = (SwitchStmtNode*)stmt;

    // The tag runs one time, before each case.
    const struct HeldValue* outer = codegen->held;
    if (!codegen_hold_value(codegen, checker, sw->tag)) {
        return 0;
    }
    codegen_resolve_held_type(codegen, sw->tag);

    LLVMBasicBlockRef merge_block = codegen_create_block(codegen, "switch.merge");

    size_t clause_count = 0;
    for (ASTNode* c = sw->cases; c; c = c->next) clause_count++;
    if (clause_count == 0) {
        codegen_drop_held(codegen, outer);
        LLVMBuildBr(codegen->builder, merge_block);
        codegen_set_insert_point(codegen, merge_block);
        return 1;
    }

    // One body block per clause; remember the default clause's body if any.
    LLVMBasicBlockRef* body_blocks = malloc(sizeof(LLVMBasicBlockRef) * clause_count);
    if (!body_blocks) {
        codegen_drop_held(codegen, outer);
        return 0;
    }
    LLVMBasicBlockRef default_body = NULL;
    size_t i = 0;
    for (ASTNode* c = sw->cases; c; c = c->next, i++) {
        body_blocks[i] = codegen_create_block(codegen, "switch.case");
        if (((CaseClauseNode*)c)->exprs == NULL) default_body = body_blocks[i];
    }

    // Comparison chain: test each non-default clause's expressions in order.
    const bool tested = switch_case_tests(codegen, checker, sw, body_blocks);
    codegen_drop_held(codegen, outer);
    if (!tested) {
        free(body_blocks);
        return 0;
    }
    // Fell through every test: go to default body, else merge.
    LLVMBuildBr(codegen->builder, default_body ? default_body : merge_block);

    // `break` inside a case must terminate the SWITCH (Go semantics), not the
    // enclosing loop. Push a break-only scope targeting merge_block; `continue`
    // still threads through to the enclosing loop (or errors if none).
    if (!cfctx_push_break_scope(&codegen->cfctx, merge_block)) {
        codegen_error(codegen, stmt->pos, "switch nested too deeply for break handling");
        free(body_blocks);
        return 0;
    }

    // Emit clause bodies. No implicit fallthrough: each body ends at merge
    // unless it ends in an explicit `fallthrough` statement.
    i = 0;
    for (ASTNode* c = sw->cases; c; c = c->next, i++) {
        CaseClauseNode* clause = (CaseClauseNode*)c;
        codegen_set_insert_point(codegen, body_blocks[i]);
        // gofmt-syntax-b Task 3 (P1.7): push THIS body's fallthrough
        // target — the NEXT clause's body block in SOURCE ORDER (the
        // default clause participates in source order per the Go spec,
        // exactly like body_blocks[] itself above), or NULL for the
        // switch's last clause. NULL is a defensive fallback only: the
        // type checker (type_check_switch_like_body) has already rejected
        // `fallthrough` in the last clause before codegen ever runs.
        if (codegen->cfctx.fallthrough_depth >= 32) {
            codegen_error(codegen, stmt->pos, "switch nested too deeply for fallthrough handling");
            cfctx_pop(&codegen->cfctx);
            free(body_blocks);
            return 0;
        }
        codegen->cfctx.fallthrough_target_bb[codegen->cfctx.fallthrough_depth] =
            (i + 1 < clause_count) ? body_blocks[i + 1] : NULL;
        codegen->cfctx.fallthrough_depth++;
        if (!codegen_generate_scoped_statements(codegen, checker, clause->body)) {
            codegen->cfctx.fallthrough_depth--;
            cfctx_pop(&codegen->cfctx);
            free(body_blocks);
            return 0;
        }
        codegen->cfctx.fallthrough_depth--;
        if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
            LLVMBuildBr(codegen->builder, merge_block);
        }
    }
    cfctx_pop(&codegen->cfctx);

    codegen_set_insert_point(codegen, merge_block);
    free(body_blocks);
    return 1;
#endif
}
#if LLVM_AVAILABLE

// The values of one type switch.
typedef struct {
    Type* iface_type;              // of the operand
    LLVMValueRef iface_val;        // the operand, evaluated once
    LLVMValueRef data;             // field 1 of iface_val, extracted once
    LLVMValueRef zero_iface;       // for `case nil:`; NULL if the type cannot be lowered
    LLVMBasicBlockRef* body_blocks;
    // Interface-target RTTI, Task 3: for a single-type clause whose case
    // type is itself an interface (`case Speaker:`), the match-building loop
    // builds the bound `v` value (codegen_interface_target_match's
    // `built` {vtable,data} out-param) at the SAME time it builds the match
    // bit — there is no separate unbox step the way a concrete case has one.
    // That `built` value must survive from the match loop into the second
    // (body-emitting) loop, so it's stashed here per-clause. Only
    // populated for single-type interface clauses; NULL (unused) for every
    // concrete/nil/multi-type clause.
    LLVMValueRef* built_vals;
    LLVMBasicBlockRef default_body; // NULL when there is no default clause
    LLVMBasicBlockRef merge_block;
} TypeSwitch;

// Evaluate the operand of the type switch.
static bool type_switch_operand(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                const Type* iface_type, LLVMValueRef* out) {
    ValueInfo* iv = codegen_generate_expression(codegen, checker, expr);
    if (!iv) {
        return false;
    }
    LLVMValueRef iface_val = iv->llvm_value;
    // Same is_lvalue-load idiom as AST_TYPE_ASSERT's operand handling
    // (expression_codegen.c) and codegen_interface_dispatch's call site.
    if (iv->is_lvalue) {
        LLVMTypeRef ity = codegen_type_to_llvm(codegen, iface_type);
        if (ity) {
            iface_val = LLVMBuildLoad2(codegen->builder, ity, iface_val, "tsw.operand");
        }
    }
    value_info_free(iv);
    *out = iface_val;
    return true;
}

// The match bit of `case nil:`. A nil interface compares the WHOLE value
// (vtable AND data both null), not just data, since a non-nil interface could
// (in principle) box a value whose heap data pointer coincides with NULL only
// if the vtable were also NULL, which never happens for a real boxed value.
static LLVMValueRef type_switch_nil_match(CodeGenerator* codegen, const TypeSwitch* sw,
                                          Position pos) {
    if (!sw->zero_iface) {
        codegen_error(codegen, pos, "internal: cannot lower nil interface compare");
        return NULL;
    }
    LLVMValueRef vt_have =
        LLVMBuildExtractValue(codegen->builder, sw->iface_val, 0, "tsw.vt");
    LLVMValueRef zero_vt =
        LLVMBuildExtractValue(codegen->builder, sw->zero_iface, 0, "tsw.zvt");
    LLVMValueRef zero_data =
        LLVMBuildExtractValue(codegen->builder, sw->zero_iface, 1, "tsw.zdata");
    LLVMValueRef vt_eq =
        LLVMBuildICmp(codegen->builder, LLVMIntEQ, vt_have, zero_vt, "tsw.vteq");
    LLVMValueRef data_eq =
        LLVMBuildICmp(codegen->builder, LLVMIntEQ, sw->data, zero_data, "tsw.deq");
    return LLVMBuildAnd(codegen->builder, vt_eq, data_eq, "tsw.nileq");
}

// The match bit of the case type `t` of clause number `index`. NULL after a
// diagnostic.
static LLVMValueRef type_switch_match(CodeGenerator* codegen, TypeChecker* checker,
                                      const TypeSwitch* sw, const ASTNode* clause_node,
                                      size_t index, const ASTNode* t) {
    if (t->type == AST_LITERAL && ((const LiteralNode*)t)->literal_type == TOKEN_NIL) {
        return type_switch_nil_match(codegen, sw, t->pos);
    }
    Type* case_type = codegen_instance_type(codegen, t->node_type);
    if (!case_type) {
        codegen_error(codegen, t->pos, "internal: type switch case missing resolved type");
        return NULL;
    }
    if (case_type->kind != TYPE_INTERFACE) {
        LLVMValueRef match = codegen_interface_assert_match(
            codegen, checker, sw->iface_val, sw->iface_type, case_type, NULL, t->pos);
        if (!match) {
            codegen_error(codegen, t->pos, "internal: cannot build type switch vtable compare");
        }
        return match;
    }
    // Interface-target RTTI, Task 3: `case Speaker:` routes
    // through the conversion table (interface_convert.c)
    // instead of the concrete-target vtable-pointer compare —
    // it also hands back the built (T,Speaker) interface
    // value that IS `v` on a match, so stash it for the
    // body-emitting loop (only meaningful when this is
    // the clause's sole case type — see single_type_case in
    // type_switch_bind).
    LLVMValueRef built = NULL;
    LLVMValueRef match =
        codegen_interface_target_match(codegen, sw->iface_val, case_type, &built);
    if (!match) {
        codegen_error(codegen, t->pos,
            "internal: cannot build type switch interface-target match");
        return NULL;
    }
    const TypeCaseNode* clause = (const TypeCaseNode*)clause_node;
    if (clause->types == t && t->next == NULL) {
        sw->built_vals[index] = built;
    }
    return match;
}

// The ordered chain of tests. The default clause is tested last.
static bool type_switch_tests(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* cases,
                              const TypeSwitch* sw) {
    size_t i = 0;
    for (const ASTNode* c = cases; c; c = c->next, i++) {
        const TypeCaseNode* clause = (const TypeCaseNode*)c;
        if (!clause->types) {
            continue;  // default tested last
        }
        for (const ASTNode* t = clause->types; t; t = t->next) {
            LLVMValueRef match = type_switch_match(codegen, checker, sw, c, i, t);
            if (!match) {
                return false;
            }
            LLVMBasicBlockRef next_test = codegen_create_block(codegen, "tsw.test");
            LLVMBuildCondBr(codegen->builder, match, sw->body_blocks[i], next_test);
            codegen_set_insert_point(codegen, next_test);
        }
    }
    // Fell through every test: go to default body, else merge.
    LLVMBuildBr(codegen->builder, sw->default_body ? sw->default_body : sw->merge_block);
    return true;
}

// What `v` holds in clause number `index`. NULL after a diagnostic.
static LLVMValueRef type_switch_bound_value(CodeGenerator* codegen, const TypeSwitch* sw,
                                            const ASTNode* c, size_t index, int single_type_case,
                                            Type* bind_type) {
    if (single_type_case && bind_type->kind == TYPE_INTERFACE) {
        if (!sw->built_vals[index]) {
            codegen_error(codegen, c->pos,
                "internal: missing built interface-target value for type switch case");
        }
        return sw->built_vals[index];
    }
    if (single_type_case) {
        LLVMValueRef unboxed = codegen_interface_assert_unbox(codegen, bind_type, sw->data);
        if (!unboxed) {
            codegen_error(codegen, c->pos, "internal: cannot unbox type switch case value");
        }
        return unboxed;
    }
    return sw->iface_val;  // multi-type/default/nil: v stays the interface value
}

// Declare `v` of `switch v := x.(type)` for the clause `c`.
//
// Mirror `v` to the type-checker's OWN scope (parallels
// declare_range_vars) — NOT just codegen's value
// table. codegen_generate_call_expr re-invokes type_check_call_expr
// during method-call codegen (to re-derive recv_offset etc., which
// isn't persisted between passes), and that re-check resolves the
// receiver via checker->current_scope, independent of codegen's own
// value table. Without this, `v.Method()` inside a case body fails
// typecheck's identifier resolution ("Undefined variable 'v'")
// even though `v.Field` (which never re-invokes the checker) works
// fine — verified live: the first version of the type switch only
// registered `v` in codegen's value table and broke exactly this
// way on a method-call probe.
static bool type_switch_bind(CodeGenerator* codegen, TypeChecker* checker, const char* vname,
                             const ASTNode* c, const TypeSwitch* sw, size_t index) {
    const TypeCaseNode* clause = (const TypeCaseNode*)c;
    size_t case_type_count = 0;
    for (const ASTNode* t = clause->types; t; t = t->next) {
        case_type_count++;
    }
    // Single-type case (and not `case nil:`, which has no Type* to
    // bind) narrows `v` to that case's own type — unboxed to the
    // concrete value for a concrete case, or (Task 3) the ALREADY-
    // BUILT target-interface value stashed in built_vals[index] for an
    // interface case, since codegen_interface_target_match built
    // that value as part of the match test itself (no separate
    // unbox step exists for an interface target). Multi-type/
    // default/nil keeps `v` at the operand's interface type —
    // mirrors type_check_type_switch_stmt's identical rule exactly.
    int single_type_case = (case_type_count == 1 && clause->types &&
                            clause->types->type != AST_LITERAL);
    Type* bind_type = single_type_case
        ? codegen_instance_type(codegen, clause->types->node_type) : sw->iface_type;
    LLVMTypeRef bind_llvm = codegen_type_to_llvm(codegen, bind_type);
    if (!bind_llvm) {
        codegen_error(codegen, c->pos, "internal: cannot lower type switch bind type");
        return false;
    }
    LLVMValueRef bound_val =
        type_switch_bound_value(codegen, sw, c, index, single_type_case, bind_type);
    if (!bound_val) {
        return false;
    }
    LLVMValueRef slot = codegen_alloc_local(codegen, bind_llvm, vname);
    LLVMBuildStore(codegen->builder, bound_val, slot);
    ValueInfo* vi = value_info_new(vname, slot, bind_type);
    if (vi) {
        vi->is_lvalue = 1;
        vi->is_initialized = 1;
        vscope_add(codegen, vi);
    }
    Variable* cv = variable_new(vname, bind_type, c->pos);
    if (cv) {
        cv->is_initialized = 1;
        scope_add_variable(checker->current_scope, cv);
    }
    return true;
}

// Generate one clause body. After a failure the value table keeps its entries.
static bool type_switch_body(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                             const ASTNode* c, const TypeSwitch* sw, size_t index) {
    const TypeSwitchNode* tsw = (const TypeSwitchNode*)stmt;
    codegen_set_insert_point(codegen, sw->body_blocks[index]);

    scope_push(checker);
    const size_t clause_mark = vscope_enter(codegen);
    if (tsw->bind_name) {
        const char* vname = ((const IdentifierNode*)tsw->bind_name)->name;
        if (!type_switch_bind(codegen, checker, vname, c, sw, index)) {
            scope_pop(checker);
            return false;
        }
    }

    if (!codegen_generate_scoped_statements(codegen, checker,
                                            ((const TypeCaseNode*)c)->body)) {
        scope_pop(checker);
        return false;
    }
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, sw->merge_block);
    }
    vscope_exit(codegen, clause_mark);
    scope_pop(checker);
    return true;
}

static bool type_switch_bodies(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                               const TypeSwitch* sw) {
    // `break` inside a case must terminate the SWITCH (Go semantics), matching
    // the plain switch's break-scope convention above.
    if (!cfctx_push_break_scope(&codegen->cfctx, sw->merge_block)) {
        codegen_error(codegen, stmt->pos, "type switch nested too deeply for break handling");
        return false;
    }

    size_t i = 0;
    for (const ASTNode* c = ((const TypeSwitchNode*)stmt)->cases; c; c = c->next, i++) {
        if (!type_switch_body(codegen, checker, stmt, c, sw, i)) {
            cfctx_pop(&codegen->cfctx);
            return false;
        }
    }
    cfctx_pop(&codegen->cfctx);
    return true;
}

// Make the block of each clause, then the values that the tests share.
static void type_switch_prepare(CodeGenerator* codegen, const ASTNode* cases, TypeSwitch* sw) {
    size_t i = 0;
    for (const ASTNode* c = cases; c; c = c->next, i++) {
        sw->body_blocks[i] = codegen_create_block(codegen, "tsw.case");
        if (((const TypeCaseNode*)c)->types == NULL) {
            sw->default_body = sw->body_blocks[i];
        }
    }

    // Extracted once (see the comment of codegen_generate_type_switch_stmt);
    // reused for every case's unbox.
    sw->data = LLVMBuildExtractValue(codegen->builder, sw->iface_val, 1, "tsw.data");

    // Zero interface value {NULL,NULL} for `case nil:`.
    LLVMTypeRef iface_llvm = codegen_type_to_llvm(codegen, sw->iface_type);
    sw->zero_iface = iface_llvm ? LLVMConstNull(iface_llvm) : NULL;
}

// A type switch with at least one clause. Owns the two arrays of `sw`.
static int type_switch_with_clauses(CodeGenerator* codegen, TypeChecker* checker,
                                    const ASTNode* stmt, size_t clause_count, TypeSwitch* sw) {
    const ASTNode* cases = ((const TypeSwitchNode*)stmt)->cases;
    sw->body_blocks = malloc(sizeof(LLVMBasicBlockRef) * clause_count);
    if (!sw->body_blocks) {
        return 0;
    }
    sw->built_vals = calloc(clause_count, sizeof(LLVMValueRef));
    if (!sw->built_vals) {
        free(sw->body_blocks);
        return 0;
    }
    type_switch_prepare(codegen, cases, sw);

    int ok = 0;
    if (type_switch_tests(codegen, checker, cases, sw) &&
        type_switch_bodies(codegen, checker, stmt, sw)) {
        codegen_set_insert_point(codegen, sw->merge_block);
        ok = 1;
    }
    free(sw->body_blocks);
    free(sw->built_vals);
    return ok;
}
#endif

// Type switch lowering (Task 3 of type assertions): `switch [v :=] x.(type)
// { case T1: … case Tn, Tm: … default: … }` desugars to an ordered chain of
// vtable-pointer-identity compares, exactly mirroring
// codegen_generate_switch_stmt's chain shape above but comparing
// vtable pointers (via the shared codegen_interface_assert_match /
// codegen_interface_assert_unbox helpers from Task 2, NOT reimplemented
// here) instead of tag values.
//
// PERF (extract-once): the operand expression is evaluated exactly ONCE,
// up front (`iface_val`) — never re-evaluated per case, which matters both
// for perf and for correctness if the operand has side effects (a call,
// e.g. `switch v := getShape().(type)`). Its `data` field (interface field
// 1) is ALSO extracted exactly once here and reused for every case's
// unbox — it is the SAME raw pointer regardless of which case ends up
// matching (only the unbox TARGET type differs per case), so every call
// passes `data_out = NULL` to codegen_interface_assert_match and
// unboxes through this cached `data` instead of letting the helper
// re-derive it per case. What is NOT hoisted: assert_match's internal
// `vt_have` (interface field 0) extraction — avoiding that would mean
// bypassing assert_match's pointer-target normalization (the *T-reuses-
// pointee's-vtable dance hardened in df41fb2) and hand-rolling the compare,
// which the brief for this task explicitly rules out ("do not reimplement
// the vtable compare"). Each repeated ExtractValue of the SAME iface_val
// SSA value is a single pure instruction with no re-evaluation of anything
// — cheap, and not a correctness concern either way.
int codegen_generate_type_switch_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for type switch statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_TYPE_SWITCH) {
        return 0;
    }

    TypeSwitchNode* tsw = (TypeSwitchNode*)stmt;
    TypeSwitch sw = {.iface_type = tsw->expr->node_type};
    if (!sw.iface_type) {
        codegen_error(codegen, stmt->pos,
                      "internal: type switch operand missing resolved type");
        return 0;
    }
    if (!type_switch_operand(codegen, checker, tsw->expr, sw.iface_type, &sw.iface_val)) {
        return 0;
    }
    sw.merge_block = codegen_create_block(codegen, "tsw.merge");

    size_t clause_count = 0;
    for (const ASTNode* c = tsw->cases; c; c = c->next) {
        clause_count++;
    }
    if (clause_count == 0) {
        LLVMBuildBr(codegen->builder, sw.merge_block);
        codegen_set_insert_point(codegen, sw.merge_block);
        return 1;
    }
    return type_switch_with_clauses(codegen, checker, stmt, clause_count, &sw);
#endif
}
