// Checks the switch, type switch and select statements.
#include "types.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/operator_types.h"
#include "src/types/untyped_const.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"

// gofmt-syntax-b Task 3 (P1.7): shared clause-body walker for the three
// switch-like constructs that host case-clause bodies (expression switch,
// type switch, select). `fallthrough` is legal ONLY when `kind` is
// FALLTHROUGH_CTX_EXPR_SWITCH, only as the LITERAL final statement of the
// body being walked here — not merely "somewhere in this clause": a
// fallthrough followed by more statements in the same body is caught
// below (`s->next != NULL`); one buried inside a nested block/if that is
// itself a direct statement of this body is caught by the
// AST_FALLTHROUGH_STMT case in type_check_statement instead, via the
// fallthrough_ctx this function sets for the duration of the walk (see
// that case's comment) — and only when `is_last_clause` is false (Go: the
// switch's final clause has nothing to fall through TO).
static int type_check_switch_like_body(TypeChecker* checker, ASTNode** body,
                                        FallthroughContext kind, int is_last_clause) {
    FallthroughContext saved = checker->fallthrough_ctx;
    checker->fallthrough_ctx = kind;
    ASTNode** const outer_slot = checker->tc_fctx.stmt_slot;
    int ok = 1;
    ASTNode** next_slot = body;
    for (ASTNode* s = *body; s; s = s->next) {
        checker->tc_fctx.stmt_slot = next_slot;
        next_slot = &s->next;
        if (s->type == AST_FALLTHROUGH_STMT) {
            if (kind != FALLTHROUGH_CTX_EXPR_SWITCH) {
                type_error(checker, s->pos,
                    kind == FALLTHROUGH_CTX_TYPE_SWITCH
                        ? "fallthrough statement is not permitted in a type switch"
                        : "fallthrough statement is not permitted in a select statement");
                ok = 0;
            } else if (s->next != NULL) {
                type_error(checker, s->pos,
                    "fallthrough statement must be the final statement in a case clause");
                ok = 0;
            } else if (is_last_clause) {
                type_error(checker, s->pos, "cannot fallthrough final case in switch");
                ok = 0;
            }
            continue;
        }
        // review Fix 5b: `L: fallthrough` (or multiply-nested
        // `L1: L2: fallthrough`) as a clause's LITERAL final statement is
        // valid Go — the label exists only so an earlier `goto L` inside
        // the SAME clause body can target it (unused labels are otherwise
        // rejected). A non-mutating peek first: chase the AST_LABEL_STMT
        // chain to see whether it bottoms out in AST_FALLTHROUGH_STMT
        // WITHOUT touching checker->label_* yet, so a chain that turns out
        // NOT to be fallthrough-terminated falls through unchanged to the
        // ordinary `type_check_statement(checker, s)` call below (which
        // registers it itself) with no risk of double-registering the same
        // label and raising a bogus "duplicate label" error.
        if (s->type == AST_LABEL_STMT) {
            ASTNode* inner = s;
            while (inner->type == AST_LABEL_STMT) {
                inner = ((LabelStmtNode*)inner)->stmt;
                if (!inner) break;
            }
            if (inner && inner->type == AST_FALLTHROUGH_STMT) {
                // Confirmed fallthrough-terminated: now it's safe to
                // register every label in the chain (the ordinary
                // type_check_statement path below is skipped for this
                // node via `continue`, so there is no double-registration
                // risk) and apply THIS walker's own final-statement rules
                // to the fallthrough directly. Routing the chain through
                // type_check_statement instead would recurse into ITS
                // AST_FALLTHROUGH_STMT case, which has no way to know the
                // label wrapping it is this walker's own direct, final
                // child — it would unconditionally reject with "must be
                // the final statement" (see that case's comment), which is
                // exactly the bug this unwrap fixes.
                for (ASTNode* lbl = s; lbl != inner; ) {
                    LabelStmtNode* label = (LabelStmtNode*)lbl;
                    if (!type_check_register_label(checker, label->name, lbl->pos)) ok = 0;
                    lbl = label->stmt;
                }
                if (kind != FALLTHROUGH_CTX_EXPR_SWITCH) {
                    type_error(checker, inner->pos,
                        kind == FALLTHROUGH_CTX_TYPE_SWITCH
                            ? "fallthrough statement is not permitted in a type switch"
                            : "fallthrough statement is not permitted in a select statement");
                    ok = 0;
                } else if (s->next != NULL) {
                    type_error(checker, inner->pos,
                        "fallthrough statement must be the final statement in a case clause");
                    ok = 0;
                } else if (is_last_clause) {
                    type_error(checker, inner->pos, "cannot fallthrough final case in switch");
                    ok = 0;
                }
                continue;
            }
        }
        if (!type_check_statement(checker, s)) ok = 0;
    }
    checker->tc_fctx.stmt_slot = outer_slot;
    checker->fallthrough_ctx = saved;
    return ok;
}

static bool is_nil_literal(const ASTNode* node) {
    return node->type == AST_LITERAL && ((const LiteralNode*)node)->literal_type == TOKEN_NIL;
}

// True if a switch can compare a tag of `tag` with a case value of `value`.
// `==` accepts two interfaces and two enums here, and codegen then has no
// instruction for them. A switch gives the reason and the form to use.
static bool check_switch_pair(TypeChecker* checker, Type* tag, Type* value, Position pos) {
    if (!type_check_comparison_op(checker, tag, value, TOKEN_EQ, pos)) {
        return false;
    }
    if (tag->kind == TYPE_INTERFACE && value->kind == TYPE_INTERFACE) {
        type_error(checker, pos,
                   "switch cannot compare two interface values yet (%s and %s). Use a type switch.",
                   type_to_string(tag), type_to_string(value));
        return false;
    }
    if (tag->kind == TYPE_ENUM && value->kind == TYPE_ENUM) {
        type_error(checker, pos, "switch cannot compare two enum values yet (%s). Use match.",
                   type_to_string(tag));
        return false;
    }
    return true;
}

// Expression switch: type-check the tag, then every case expression and
// clause body. Case bodies are raw statement lists (linked via next), so
// they are walked here rather than dispatched as blocks. Each clause gets
// its own scope, matching Go's per-clause scoping.
//
// A switch is a chain of `tag == case` tests, and codegen generates each test
// as `==`. So each pair goes through the rule of `==`
// (type_check_comparison_op), with one kind or two. First, an untyped constant
// takes the type of the tag if it fits (`case 300:` on an int8 tag is refused,
// not truncated). A typed integer of another width is refused.
//
// A switch with no tag has the tag `true`, so its case values are conditions.
//
// Mandate A (duplicate constant case values): Go rejects two case clauses
// whose constant VALUES coincide, even after folding (`case 1:` and
// `case - -1:` both denote 1). This checker never tracked that at all —
// first-match-wins silently swallowed the second clause all the way to
// codegen. Fix: for an INTEGER-tag switch (type_is_integer(tag_type)),
// fold every case expression through the same goo_fold_const_int the
// int-int representability branch below already calls, and flag a second
// occurrence of an already-seen folded value. Scoped to integer constants
// only, matching goo_fold_const_int's own literal-only reach:
//   - STRING case duplicates (`case "a" + "b":` vs `case "ab":`) are NOT
//     detected here even though a value-level folder exists
//     (goo_fold_const_string_ctx, const_fold.c) — extending it would
//     need its own collision table (string equality, not integer identity)
//     and its own diagnostic shape, both outside this task's explicit
//     ask (the `%lld`-valued "duplicate case value" message below). Go
//     rejects string-case duplicates too; this is an honest scope gap,
//     not a claim that strings can't be compared.
//   - FLOAT-literal case duplicates (`case 2.5:` twice) are NOT detected:
//     no untyped-float constant folder exists in this codebase (only
//     goo_fold_const_int, integer-only — see type_check_return_stmt's
//     float_const_coerce comment above for the same documented gap), and
//     this task does not add one.
//   - An int-CONSTANT case under a FLOAT tag (`switch f float64 { case 2:
//     case 2: }`, task 3's stamped-to-float shape) is NOT covered: the
//     gate below requires type_is_integer(tag_type), so float-tag switches
//     skip dup detection entirely (first-match-wins, silently). Known
//     narrower-than-ideal scope — folding the still-integer-shaped case
//     ASTs would work mechanically, but float-tag dup semantics belong
//     with a future untyped-float folder so int-vs-float dup collisions
//     (`case 2:` vs `case 2.0:`) are decided once, not half-here.
// A duplicate's diagnostic fires at the SECOND occurrence with a
// cross-reference position, house style shared with ownership_checker.c's
// "Use of moved variable '%s' (moved at %s:%d:%d)".
//
// The dup-tracking table is a fixed-capacity flat array scoped to a single
// call of this function (stack-local, reset per switch — nested switches
// each get their own via ordinary recursion), matching lane_ownership.c's
// documented flat-table convention for small per-construct tables: no
// heap allocation, so xmalloc/xrealloc do not apply here; past the cap it
// silently stops tracking additional values (an under-detect — a missed
// duplicate, never a false one — the same safe direction lane_ownership.c
// chose for its own per-function tables).
//
// Each case compares its value with the tag as `==` does.
int type_check_switch_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_SWITCH_STMT) return 0;

    SwitchStmtNode* sw = (SwitchStmtNode*)stmt;
    int ok = 1;
    Type* tag_type = NULL;
    if (sw->tag) {
        tag_type = type_check_expression(checker, sw->tag);
        if (!tag_type) ok = 0;
    }

    // Two results are no tag, although their type is a struct.
    if (tag_type && tag_type->kind == TYPE_STRUCT && tag_type->data.struct_type.is_result_list) {
        type_error(checker, sw->tag->pos,
                   "a switch tag must be one value, and this call has more than one");
        tag_type = NULL;
        ok = 0;
    }

    // Each case compares with `==`, so the pair check below refuses what `==`
    // refuses. Go also refuses a struct tag that cannot be compared when no case
    // reads it. The cases of a refused tag get no second diagnostic.
    if (tag_type && tag_type->kind == TYPE_STRUCT &&
        !type_check_comparison_op(checker, tag_type, tag_type, TOKEN_EQ, sw->tag->pos)) {
        tag_type = NULL;
        ok = 0;
    }

    // An array is the exception: Go compares it, and `==` has no lowering for
    // it, which only codegen reports.
    if (tag_type && tag_type->kind == TYPE_ARRAY) {
        type_error(checker, sw->tag->pos,
                   "switch on an array-typed value is not supported (v1 limitation: "
                   "array-tag switch lowering is not implemented; Go allows this)");
        ok = 0;
    }

    // Mandate A's per-switch dup table — see the doc comment above.
#define SWITCH_DUP_CASE_MAX_VALUES 64
    uint64_t dup_values[SWITCH_DUP_CASE_MAX_VALUES];
    Position dup_pos[SWITCH_DUP_CASE_MAX_VALUES];
    size_t dup_count = 0;

    for (ASTNode* c = sw->cases; c; c = c->next) {
        CaseClauseNode* clause = (CaseClauseNode*)c;
        for (ASTNode* e = clause->exprs; e; e = e->next) {
            Type* e_type = type_check_expression(checker, e);
            if (!e_type) { ok = 0; continue; }

            // No tag (tagless switch), or a poisoned operand on either side
            // (T4.2 cascade-suppression convention used throughout this file).
            // nil has the unknown type, and the pair check below judges it.
            if (!tag_type || type_is_poison(tag_type) || type_is_poison(e_type) ||
                (tag_type->kind == TYPE_UNKNOWN && !is_nil_literal(sw->tag)) ||
                (e_type->kind == TYPE_UNKNOWN && !is_nil_literal(e))) {
                continue;
            }

            // Mandate A: fold + dup-check BEFORE the kind-equality early-out
            // just below — the exact RED shape (`case 1:` then `case 1:` on
            // a plain int tag) has tag_type->kind == e_type->kind and would
            // otherwise never reach the fold at all. Gated on an
            // INTEGER-kind tag (see the doc comment's scope list); a
            // successful fold means `e` is one of goo_fold_const_int's
            // literal-or-constant-arithmetic shapes, so this never
            // misfires on a non-constant case expression.
            if (type_is_integer(tag_type)) {
                uint64_t raw;
                if (goo_fold_const_int(e, &raw)) {
                    size_t prev = dup_count; // index of a match, if any
                    for (size_t k = 0; k < dup_count; k++) {
                        if (dup_values[k] == raw) { prev = k; break; }
                    }
                    if (prev < dup_count) {
                        Position pp = dup_pos[prev];
                        type_error(checker, e->pos,
                                   "duplicate case value %lld (previous case "
                                   "at %s:%d:%d)",
                                   (long long)(int64_t)raw,
                                   pp.filename ? pp.filename : "<unknown>",
                                   pp.line, pp.column);
                        ok = 0;
                    } else if (dup_count < SWITCH_DUP_CASE_MAX_VALUES) {
                        dup_values[dup_count] = raw;
                        dup_pos[dup_count] = e->pos;
                        dup_count++;
                    }
                }
            }

            // One kind does not make two values comparable: *int and *string.
            if (tag_type->kind == e_type->kind) {
                if (!check_switch_pair(checker, tag_type, e_type, e->pos)) {
                    ok = 0;
                }
                continue;
            }

            if (type_is_integer(tag_type) && type_is_integer(e_type)) {
                if (untyped_const_is_int_expr(e)) {
                    uint64_t raw;
                    int negated = const_range_is_negated(e);
                    int bare_literal = const_range_is_bare_int(e);
                    if (goo_fold_const_int(e, &raw) &&
                        !const_range_int_fits(raw, tag_type, negated,
                                                  bare_literal)) {
                        type_error(checker, e->pos, "constant %lld overflows %s",
                                   (long long)(int64_t)raw, type_to_string(tag_type));
                        ok = 0;
                        continue;
                    }
                    // Representable (or the fold itself failed — left
                    // unchecked, the same documented gap int_const_fits_
                    // expected's other caller carries): stamp the whole
                    // case-expr subtree to the tag's type so codegen emits
                    // the constant at that width directly, closing the
                    // width-mismatched ICmp this fix targets.
                    untyped_const_stamp_int(checker, e, tag_type);
                    continue;
                }
                const int taken = untyped_const_take_int(checker, e, tag_type);
                if (taken < 0) { ok = 0; }
                if (taken != 0) { continue; }
                // Non-constant int-kind mismatch (e.g. a typed int64
                // variable used as a case value against a rune/int32 tag):
                // only an untyped constant adapts (Go representability
                // rule); a differently-sized TYPED value is not assignable
                // to the tag's type and must not reach codegen, which has
                // no lowering for a width-mismatched icmp.
                type_error(checker, e->pos,
                           "invalid case value: %s does not match switch "
                           "expression type %s",
                           type_to_string(e_type), type_to_string(tag_type));
                ok = 0;
                continue;
            }

            // An untyped constant takes the type of a FLOAT tag, or of the
            // number in a ?float tag, so that codegen compares two floats of
            // the same width.
            e_type = untyped_const_to_float(checker, e, e_type, tag_type);
            if (!e_type) { ok = 0; continue; }

            // Untyped float-literal case against an INTEGER tag (`switch n {
            // case 2.5: }`, n an int — correctness burndown arc 14, f).
            // Mirror image of the FLOAT-tag branch just above. Left
            // unguarded, this fell through to type_check_comparison_op
            // (which accepts a float-vs-int comparison) and codegen's
            // switch lowering built an ICmp with a float operand, crashing
            // the LLVM verifier. untyped_const_adapt_float_case uses the
            // conversion-operand range check, so the diagnostic and
            // representability rule match int(2.5)'s own rejection.
            // Tri-state: 0 = e is not float-rooted, fall through to the
            // ordinary comparison-op path below; >0 = fits, stamped to
            // tag_type; <0 = rejected (already reported at e->pos).
            if (type_is_integer(tag_type)) {
                int adapted = untyped_const_adapt_float_case(checker, e, tag_type);
                if (adapted < 0) { ok = 0; continue; }
                if (adapted > 0) continue;
            }

            // Any other kind mismatch (e.g. a string case against an int tag)
            // — reject via the same check `tag == case` would perform.
            if (!check_switch_pair(checker, tag_type, e_type, e->pos)) {
                ok = 0;
            }
        }
        scope_push(checker);
        if (!type_check_switch_like_body(checker, &clause->body,
                FALLTHROUGH_CTX_EXPR_SWITCH, c->next == NULL)) ok = 0;
        scope_pop(checker);
    }
    return ok;
}
#undef SWITCH_DUP_CASE_MAX_VALUES

int type_check_select_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_SELECT_STMT) return 0;

    SelectStmtNode* select_stmt = (SelectStmtNode*)stmt;

    int ok = 1;
    for (ASTNode* case_node = select_stmt->cases; case_node; case_node = case_node->next) {
        if (case_node->type != AST_SELECT_CASE) continue;
        SelectCaseNode* sc = (SelectCaseNode*)case_node;

        // Select-case bodies are a raw statement chain (grammar: CASE expression
        // COLON statement_list — no block wrapper), so unlike an if/for body
        // there is no nested type_check_block_stmt to push/pop a scope. Do it
        // here ourselves, matching the AST_SWITCH_STMT clause loop above
        // (per-case scoping, Go semantics).
        scope_push(checker);

        // comm == NULL is the default case — body only.
        if (sc->comm) {
            // gofmt-syntax-b Task 4 (P1.10): value-binding cases (`case v :=
            // <-ch:` / `case v = <-ch:`) and the always-rejected comma-ok
            // shape (`case v, ok := <-ch:`). Checked BEFORE the pre-existing
            // send/receive dispatch below so those two branches stay
            // byte-identical for every case this arc's fixtures already
            // exercise (bind_name == NULL, is_declare == 0 for all of them).
            if (sc->is_declare == -1) {
                // v1 scope cut (reworded after close() shipped in P3.1):
                // plumbing per-case ok status through goo_select_case_t and
                // the select lowering is deferred — rider R1 in the P3
                // sub-A design doc. The single-value form is Go-correct on
                // a closed channel (fires with the zero value), so the
                // workaround is a comma-ok receive outside select.
                type_error(checker, case_node->pos,
                           "select case 'v, ok :=' binding is not supported in v1; "
                           "use a comma-ok receive outside select to detect closure");
                ok = 0;
            } else if (sc->bind_name) {
                // The grammar accepts any `expression` after `:=`/`=` (kept
                // zero-new-surface); receive-ness is validated HERE, not in
                // the grammar, so the diagnostic can name the real problem.
                if (!(sc->comm->type == AST_UNARY_EXPR &&
                      ((UnaryExprNode*)sc->comm)->operator == TOKEN_ARROW)) {
                    type_error(checker, sc->comm->pos,
                               "select case must be a receive operation");
                    ok = 0;
                } else {
                    // Routes through the general expression checker exactly
                    // like the plain (unbound) receive branch below —
                    // validates channel-ness via type_check_channel_receive_op
                    // and stamps sc->comm->node_type to the element type,
                    // which this reuses directly as elem_type.
                    Type* elem_type = type_check_expression(checker, sc->comm);
                    if (!elem_type) {
                        ok = 0;
                    } else if (sc->is_declare) {
                        // `:=` — declare bind_name fresh, scoped to this
                        // case's body (the scope_push above/scope_pop below).
                        // `_` is a discard, like every other short-decl form.
                        if (strcmp(sc->bind_name, "_") != 0) {
                            Variable* var = variable_new(sc->bind_name, elem_type, case_node->pos);
                            if (var) {
                                var->is_initialized = 1;
                                if (!scope_add_variable(checker->current_scope, var)) {
                                    variable_free(var);
                                }
                            }
                        }
                    } else {
                        // `=` — bind_name must already be a declared,
                        // type-compatible variable in an enclosing scope
                        // (scope_lookup_variable walks the parent chain).
                        Variable* existing = scope_lookup_variable(checker->current_scope, sc->bind_name);
                        if (!existing) {
                            type_error(checker, case_node->pos,
                                       "select case: undefined variable '%s'", sc->bind_name);
                            ok = 0;
                        } else if (existing->type && existing->type->kind == TYPE_INTERFACE) {
                            // An interface-typed target accepts any concrete
                            // implementer (check_interface_assign emits its
                            // own diagnostic) — mirrors the ordinary `x = e`
                            // assignment path (type_check_assignment_op) so
                            // `case v = <-ch:` behaves the same as any other
                            // assignment into an interface variable.
                            if (!check_interface_assign(checker, elem_type, existing->type, case_node->pos)) {
                                ok = 0;
                            }
                        } else if (value_assignable(checker, NULL, elem_type, existing->type) == 0) {
                            type_error(checker, case_node->pos,
                                       "select case: cannot assign %s to %s variable '%s'",
                                       type_to_string(elem_type), type_to_string(existing->type),
                                       sc->bind_name);
                            ok = 0;
                        }
                    }
                }
            } else if (sc->comm->type == AST_BINARY_EXPR &&
                ((BinaryExprNode*)sc->comm)->operator == TOKEN_ARROW) {
                // Send comm: ch <- value. codegen_setup_select_case (statement_
                // codegen.c) evaluates left/right individually rather than the
                // whole binary node, so we mirror that instead of routing the
                // comm through type_check_expression/type_check_channel_send_op
                // (whose "Cannot send ..." message the reject-probe doesn't
                // look for); "select send" identifies this diagnostic as the
                // select-specific one.
                BinaryExprNode* send = (BinaryExprNode*)sc->comm;
                Type* chan_t = type_check_expression(checker, send->left);
                if (!chan_t) {
                    ok = 0;
                } else if (chan_t->kind != TYPE_CHANNEL) {
                    type_error(checker, send->left->pos,
                               "select send requires a channel, got %s", type_to_string(chan_t));
                    ok = 0;
                } else if (!type_check_can_send(checker, chan_t, "send to", send->left->pos)) {
                    ok = 0;
                } else {
                    Type* val_t = type_check_expression(checker, send->right);
                    Type* elem_t = chan_t->data.channel.element_type;
                    if (!val_t) {
                        ok = 0;
                    // Fix 2: sibling of the TOKEN_ARROW gate in
                    // type_check_binary_expr — this select-send comm path
                    // checks left/right individually and never routes
                    // through that case, so it needs its own gate.
                    } else if (!reject_comptime_function_value(
                                   checker, send->right, val_t,
                                   send->right->pos, "sent on a channel")) {
                        ok = 0;
                    // Task 1 (chan-send representability, arc 3; const-
                    // identifier extension, arc 4 item (j)): this comm path
                    // never routes through type_check_channel_send_op either
                    // (see the comment above this block), so it calls the
                    // same shared representability gate that site does —
                    // untyped_const_gate_send, deduped from the two former
                    // inline copies (see its doc comment for the case
                    // classes). Not-applicable (0) falls through to the
                    // select-specific type_compatible diagnostic below.
                    } else {
                        int gate = untyped_const_gate_send(checker, send->right,
                                                            val_t, elem_t);
                        const int assignable = (gate < 0) ? -1 : value_assignable(checker, send->right, val_t, elem_t);
                        if (assignable == 0) {
                            type_error(checker, send->right->pos,
                                       "select send: cannot use %s as %s channel element",
                                       type_to_string(val_t),
                                       type_to_string(elem_t));
                        }
                        if (assignable <= 0) {
                            ok = 0;
                        }
                    }
                }
            } else if (sc->comm->type == AST_UNARY_EXPR &&
                       ((UnaryExprNode*)sc->comm)->operator == TOKEN_ARROW) {
                // Receive comm: <-ch. The select_case grammar rule's comm slot is
                // an `expression`, not a `simple_stmt`, so a binding form like
                // `got := <-ch` cannot appear here — it's a plain unary receive.
                // Route through the general expression checker, which already
                // validates channel-ness via type_check_channel_receive_op and
                // annotates the channel operand (handles conversions etc. inside
                // it the same way any other expression would).
                if (!type_check_expression(checker, sc->comm)) ok = 0;
            } else {
                type_error(checker, sc->comm->pos,
                           "select case requires a channel send or receive operation");
                ok = 0;
            }
        }

        // Body: walk the statement chain like the AST_SWITCH_STMT clause loop
        // does (not a single type_check_statement dispatch — select-case bodies
        // are never wrapped in an AST_BLOCK_STMT). `fallthrough` is never
        // legal in a select case regardless of clause position, so
        // is_last_clause's value here is immaterial (kind !=
        // FALLTHROUGH_CTX_EXPR_SWITCH always wins first).
        if (!type_check_switch_like_body(checker, &sc->body,
                FALLTHROUGH_CTX_SELECT, 0)) ok = 0;

        scope_pop(checker);
    }
    return ok;
}
Type* type_check_expression(TypeChecker* checker, ASTNode* expr);

// Two cases are duplicates when they have the same identity, which is also what
// keys the vtable that the switch compares at run time. type_equals is not that
// test: it calls any two structs equal.
static bool type_switch_case_type_same(const Type* a, const Type* b) {
    char* id_a = type_identity(a, NULL, 0);
    char* id_b = type_identity(b, NULL, 0);
    const bool same = strcmp(id_a, id_b) == 0;
    free(id_a);
    free(id_b);
    return same;
}

// Type assertions branch, Task 3: `switch [v :=] x.(type) { case T1: … case
// Tn, Tm: … default: … }`. Operand must be interface-typed (same "invalid
// type assertion: operand is not an interface type" rejection x.(T) uses).
// A CONCRETE case type must satisfy the operand interface
// (type_interface_satisfied — same "impossible type assertion" message
// shape as x.(T)); an INTERFACE case type (interface-target RTTI, Task 3 of
// that follow-on plan) skips that static check — satisfaction is verified
// at runtime by codegen_interface_target_match instead. Duplicate case types
// anywhere in the switch are rejected, and at most one `default`. Bound var
// `v`'s type is the single case type in a single-type case (concrete OR
// interface), else the
// operand's own interface type (multi-type case, `default`, or a bare
// `case nil:` — nil has no Type* to bind to, so it never triggers the
// single-type rule even when it is the clause's only list entry),
// introduced into that case's OWN scope, mirroring the AST_SWITCH_STMT
// clause loop's per-case scope_push/scope_pop above.
int type_check_type_switch_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_TYPE_SWITCH) return 0;

    TypeSwitchNode* tsw = (TypeSwitchNode*)stmt;

    Type* iface_type = type_check_expression(checker, tsw->expr);
    if (!iface_type) return 0;
    if (iface_type->kind != TYPE_INTERFACE) {
        type_error(checker, stmt->pos,
                   "invalid type assertion: operand is not an interface type");
        return 0;
    }
    const char* bind_name = tsw->bind_name ? ((IdentifierNode*)tsw->bind_name)->name : NULL;

    int ok = 1;
    int default_count = 0;
    // Dup-case-type tracking across the WHOLE switch (not just within one
    // clause) — Go rejects `case T: … case T:` in separate clauses exactly
    // like `case T, T:` in one. A fixed-size buffer is a deliberate
    // simplification (mirrors this file's existing bounded-buffer
    // convention, e.g. the for-stmt multi-name array above): realistic
    // switches never approach 128 case types, and overflow degrades to
    // "duplicate detection stops," never a crash.
    Type* seen_types[128];
    size_t seen_count = 0;
    int seen_nil = 0;

    for (ASTNode* c = tsw->cases; c; c = c->next) {
        TypeCaseNode* clause = (TypeCaseNode*)c;

        if (!clause->types) {
            default_count++;
            if (default_count > 1) {
                type_error(checker, c->pos, "multiple defaults in type switch");
                ok = 0;
            }
        }

        size_t case_type_count = 0;
        for (ASTNode* t = clause->types; t; t = t->next) case_type_count++;

        for (ASTNode* t = clause->types; t; t = t->next) {
            int is_nil = (t->type == AST_LITERAL && ((LiteralNode*)t)->literal_type == TOKEN_NIL);
            if (is_nil) {
                if (seen_nil) {
                    type_error(checker, t->pos, "duplicate case nil in type switch");
                    ok = 0;
                }
                seen_nil = 1;
                continue;
            }

            Type* case_type = type_from_ast(checker, t);
            if (!case_type) {
                type_error(checker, t->pos, "invalid type switch case: cannot resolve type");
                ok = 0;
                continue;
            }
            // Interface-target RTTI, Task 3: `case I:` where I is itself an
            // interface is runtime-checked (codegen_interface_target_match),
            // not statically provable the way a concrete case's
            // type_interface_satisfied call below is — skip that
            // concrete-satisfaction rejection entirely for an interface case
            // type. Everything else (dup detection, node_type stamp-back) still
            // applies uniformly.
            if (case_type->kind != TYPE_INTERFACE) {
                const char* method = NULL;
                const char* reason = NULL;
                if (!type_interface_satisfied(checker, iface_type, case_type, &method, &reason)) {
                    if (reason && strcmp(reason, "comptime") == 0) {
                        report_comptime_method_not_satisfied(checker, t->pos, method);
                        ok = 0;
                        continue;
                    }
                    const char* iname = iface_type->data.interface.name
                                             ? iface_type->data.interface.name : "interface";
                    const char* cname = type_receiver_name(case_type);
                    type_error(checker, t->pos,
                        "impossible type assertion: %s does not implement %s (%s method %s)",
                        cname ? cname : type_to_string(case_type), iname,
                        reason ? reason : "missing", method ? method : "?");
                    ok = 0;
                    continue;
                }
            }
            int dup = 0;
            for (size_t i = 0; i < seen_count; i++) {
                if (type_switch_case_type_same(seen_types[i], case_type)) { dup = 1; break; }
            }
            if (dup) {
                const char* dname = type_receiver_name(case_type);
                type_error(checker, t->pos, "duplicate case type %s in type switch",
                          dname ? dname : type_to_string(case_type));
                ok = 0;
            } else if (seen_count < 128) {
                seen_types[seen_count++] = case_type;
            }

            // Read back by codegen instead of re-resolving (type_from_ast is
            // NOT idempotent-cheap for every type kind, and this mirrors the
            // "stamp once, read back" convention the comma-ok map/assert
            // paths already use).
            t->node_type = case_type;
        }

        scope_push(checker);
        if (bind_name) {
            Type* bind_type = iface_type;
            int single_concrete = (case_type_count == 1 && clause->types &&
                clause->types->type != AST_LITERAL);
            if (single_concrete) {
                bind_type = clause->types->node_type;
            }
            Variable* v = variable_new(bind_name, bind_type, c->pos);
            if (v) {
                v->is_initialized = 1;
                scope_add_variable(checker->current_scope, v);
            }
        }
        if (!type_check_switch_like_body(checker, &clause->body,
                FALLTHROUGH_CTX_TYPE_SWITCH, c->next == NULL)) ok = 0;
        scope_pop(checker);
    }

    return ok;
}
