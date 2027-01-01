// Checks the statements that have no file of their own.
#include "types.h"
#include "extern_check.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "src/types/result_name.h"
#include "src/types/untyped_const.h"
#include <stdlib.h>
#include <string.h>
#include "src/types/type_checker_internal.h"

// The value of target number `i`, or NULL in `a, b = f()`: a destructured value has no
// expression of its own.
static ASTNode* multi_assign_value(const MultiAssignNode* ma, size_t i) {
    ASTNode* value = (i < ma->count) ? ma->values : NULL;
    for (size_t k = 0; value && k < i; k++) { value = value->next; }
    return value;
}

// Can `value`, of type `from`, go into a target of type `to`? False after a message.
static bool check_tuple_store(TypeChecker* checker, ASTNode* value, const Type* from, Type* to, Position pos) {
    const int assignable = value_assignable(checker, value, from, to);
    if (assignable == 0) {
        type_error(checker, pos, "Cannot assign %s to %s in multiple assignment",
                   type_to_string(from), type_to_string(to));
    }
    if (assignable <= 0) { return false; }
    // `x, y = 1 << 63, 0` with an int64 x: the types are equal, and the constant does not fit.
    return !value || !type_is_integer(to) || untyped_const_check_int_fits(checker, value, to) >= 0;
}

static int type_check_multi_assign_body(TypeChecker* checker, MultiAssignNode* ma,
                                        size_t vcount, Type** vtypes) {
    size_t n = 0;
    for (ASTNode* v = ma->values; v && n < vcount; v = v->next) {
        Type* vt = type_check_expression(checker, v);
        if (!vt) return 0;
        // A no-value call is not a value in any position of the list. Checked
        // per value: `a, b := f(), 1` and `a, b := 1, f()` both reach codegen
        // without this, where a void alloca crashes the compiler (SIGILL).
        if (vt->kind == TYPE_VOID) {
            type_error(checker, v->pos, "used as value");
            return 0;
        }
        // Fix 2 (comptime-param functions are not first-class values):
        // `a, b := fill, 1` / `a, b = fill, 1` capture fill's VALUE into a
        // Variable with no func_decl_node — the same alias bypass the
        // single-name var-decl / assignment guards close. Gated here on the
        // VALUE expression, before the target loop binds/stores anything.
        // A destructure RHS (`a, b = f()`) is a CALL value, whose own callee
        // was already checked by type_check_call_expr — its result type is
        // never a flagged function type unless `return fill` slipped out,
        // which the return-statement guard already rejects at f's decl.
        if (!reject_comptime_function_value(checker, v, vt, v->pos,
                                            "used as a value")) {
            return 0;
        }
        vtypes[n++] = vt;
    }

    // Destructuring assignment `a, b, c = f()`: a SINGLE multi-return value
    // whose result is a struct is spread across the targets (the call returns
    // a struct of the result types). Expand the one struct value into
    // per-field value types so the target loop binds/stores each field.
    if (n == 1U) {
        if (ma->is_short_decl) {
            // assign_list_new builds a VarDeclNode for `:=` with one value
            // unless a target is not an identifier; name that target.
            for (const ASTNode* t = ma->targets; t != NULL; t = t->next) {
                if (t->type != AST_IDENTIFIER) {
                    type_error(checker, t->pos, "Left side of := must be an identifier");
                    return 0;
                }
            }
        }
        if (ma->count == 2U && is_comma_ok_shape(ma->values)) {
            type_error(checker, ma->values->pos,
                       "comma-ok assignment with = is not supported yet; use :=");
            return 0;
        }
        if (!check_single_value_count(checker, ma->values, vtypes[0], ma->count)) {
            return 0;
        }
        Type* s = vtypes[0];
        if (s && s->kind == TYPE_STRUCT) {
            for (size_t k = 0; k < ma->count; k++) {
                vtypes[k] = s->data.struct_type.fields[k].type;
            }
            n = ma->count;
        } else {
            // A poisoned value: every target takes the poison, so pass 2
            // stays quiet (see the P2.8 F1 note below).
            for (size_t k = 1; k < ma->count; k++) {
                vtypes[k] = s;
            }
            n = ma->count;
        }
    }

    size_t i = 0;
    for (ASTNode* t = ma->targets; t; t = t->next, i++) {
        GOO_ASSERT(i < n);
        Type* vt = vtypes[i];

        if (ma->is_short_decl) {
            if (t->type != AST_IDENTIFIER) {
                type_error(checker, t->pos, "Left side of := must be an identifier");
                return 0;
            }
            ((IdentifierNode*)t)->reuses_variable = short_decl_reuses(checker, ((IdentifierNode*)t)->name);
        }
        if (multi_assign_declares(ma, t)) {
            t->node_type = vt;
            // `_` is a discard, never bound (mirrors bind_var_decl_name), so it
            // can repeat and can never be read back as a value.
            if (strcmp(((IdentifierNode*)t)->name, "_") == 0) {
                continue;
            }
            Variable* var = variable_new(((IdentifierNode*)t)->name, vt, t->pos);
            if (var) {
                var->is_initialized = 1;
                // Go refuses `a, a := 1, 2`; here the first binding stays.
                if (!scope_add_variable(checker->current_scope, var)) {
                    variable_free(var);
                }
            }
        } else {
            // Blank identifier `_` as a multi-assign target discards its value
            // (`_, a = f()`, `_, _ = f()`): it is not an lvalue to resolve, so
            // skip it — mirrors the single `_ = rhs` discard path. Without this
            // the target loop type-checks `_` as an expression and wrongly
            // reports "Undefined variable '_'".
            if (t->type == AST_IDENTIFIER &&
                strcmp(((IdentifierNode*)t)->name, "_") == 0) {
                continue;
            }
            // The grammar accepts any expression as a tuple-assign target;
            // enforce addressability here (mirrors type_check_assignment_op).
            // Lvalues are identifiers, index, selector, and deref (`*p`).
            if (t->type != AST_IDENTIFIER && t->type != AST_INDEX_EXPR &&
                t->type != AST_SELECTOR_EXPR &&
                !(t->type == AST_UNARY_EXPR &&
                  ((UnaryExprNode*)t)->operator == TOKEN_MULTIPLY)) {
                type_error(checker, t->pos,
                           "cannot assign to a non-addressable expression");
                return 0;
            }
            Type* tt = type_check_expression(checker, t);
            if (!tt) return 0;
            // P2.8 FIX F1 (cascade-suppression completeness): a value bound
            // to a previously failed declaration (see register_declared_
            // names_after_failure) must not spawn a SECOND diagnostic here.
            // There's no sound value to compare against tt anyway, so
            // accept it silently and move to the next target.
            if (type_is_poison(vt)) {
                continue;
            }
            // An interface-typed target accepts a concrete implementer (P4-3)
            // and an interface that has its methods. check_interface_assign
            // emits its own "X does not implement Y" diagnostic; for non-
            // interface targets it falls back to type_compatible.
            if (tt->kind == TYPE_INTERFACE) {
                if (!check_interface_assign(checker, vt, tt, t->pos)) {
                    return 0;
                }
            } else if (!check_tuple_store(checker, multi_assign_value(ma, i), vt, tt, t->pos)) {
                return 0;
            }
        }
    }
    return 1;
}

// Multi-name `a, b, c := v1, v2, v3` / `a, b, c = v1, v2, v3`, and the
// one-value destructure `p, q, r = f()`. Two passes so RHS is evaluated in
// the pre-assignment scope (Go semantics): pass 1 type-checks every value
// (before any `:=` name comes into scope); pass 2 binds new names (`:=`) or
// validates assignment compatibility against existing lvalues (`=`).
int type_check_multi_assign(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_MULTI_ASSIGN) return 0;
    MultiAssignNode* ma = (MultiAssignNode*)stmt;
    GOO_ASSERT(ma->count >= 2U && ma->targets != NULL && ma->values != NULL);

    size_t vcount = 0;
    for (const ASTNode* v = ma->values; v != NULL; v = v->next) {
        vcount++;
    }
    if (vcount != 1U && vcount != ma->count) {
        type_error(checker, ma->values->pos,
                   "assignment mismatch: %zu variables but %zu values",
                   ma->count, vcount);
        return 0;
    }

    // One type per TARGET: a one-value destructure expands into ma->count
    // field types below, so the array is sized by the targets, not the values.
    Type** vtypes = calloc(ma->count, sizeof(Type*));
    if (!vtypes) {
        type_error(checker, stmt->pos, "out of memory checking an assignment");
        return 0;
    }
    int ok = type_check_multi_assign_body(checker, ma, vcount, vtypes);
    free(vtypes);
    return ok;
}

// gofmt-syntax-b Task 1, extracted for review Fix 5b: register one label in
// the function-wide label table (duplicate-checked against every label seen
// so far, capped at 64 — labels are function-scoped in Go, so the SAME name
// used twice anywhere in one function is a duplicate even across unrelated
// sibling blocks, not merely shadowing, which Go doesn't apply to labels at
// all). Returns 1 on success, 0 (with a type_error already emitted) on
// failure. Shared by type_check_statement's AST_LABEL_STMT case (the normal
// path) and type_check_switch_like_body's clause-final labeled-fallthrough
// unwrap below (Fix 5b) so both register labels identically — duplicating
// this bookkeeping inline in both places would be exactly the kind of
// two-copies-that-drift risk that caused Task 1's own label_stmt de-merge
// analysis to need forensic reconstruction (see conflict-ledger.md).
int type_check_register_label(TypeChecker* checker, char* name, Position pos) {
    for (size_t i = 0; i < checker->tc_fctx.label_count; i++) {
        if (checker->tc_fctx.label_names[i] && name &&
            strcmp(checker->tc_fctx.label_names[i], name) == 0) {
            type_error(checker, pos, "duplicate label '%s'", name);
            return 0;
        }
    }
    if (checker->tc_fctx.label_count >= 64) {
        type_error(checker, pos, "too many labels in one function (max 64)");
        return 0;
    }
    checker->tc_fctx.label_names[checker->tc_fctx.label_count] = name;
    checker->tc_fctx.label_positions[checker->tc_fctx.label_count] = pos;
    checker->tc_fctx.label_count++;
    return 1;
}

int type_check_statement(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt) return 0;
    switch (stmt->type) {
        case AST_BLOCK_STMT:
            return type_check_block_stmt(checker, stmt);
        case AST_EXPR_STMT:
            return type_check_expr_stmt(checker, stmt);
        case AST_VAR_DECL:
            return type_check_var_decl(checker, stmt);
        case AST_CONST_DECL:
            // Local const inside a function body (`const n = 64`). Same checker
            // as a package-level const; the enclosing function scope holds it.
            return type_check_const_decl(checker, stmt);
        case AST_MULTI_ASSIGN:
            return type_check_multi_assign(checker, stmt);
        case AST_IF_STMT:
            return type_check_if_stmt(checker, stmt);
        case AST_IF_LET_STMT: {
            IfLetStmtNode* il = (IfLetStmtNode*)stmt;
            Type* nt = type_check_expression(checker, il->nullable_expr);
            if (!nt) return 0;
            if (nt->kind != TYPE_NULLABLE) {
                type_error(checker, stmt->pos, "if-let requires a nullable expression");
                return 0;
            }
            Type* inner = nt->data.nullable.base_type;
            scope_push(checker);
            if (il->var_name && inner) {
                Variable* v = variable_new(il->var_name, inner, stmt->pos);
                if (v) { v->is_initialized = 1; scope_add_variable(checker->current_scope, v); }
            }
            int ok = il->then_stmt ? type_check_statement(checker, il->then_stmt) : 1;
            scope_pop(checker);
            if (il->else_stmt) ok = ok && type_check_statement(checker, il->else_stmt);
            return ok;
        }
        case AST_FOR_STMT:
            return type_check_for_stmt(checker, stmt);
        case AST_RETURN_STMT:
            return type_check_return_stmt(checker, stmt);
        case AST_BREAK_STMT:
        case AST_CONTINUE_STMT:
            return 1;  // Always valid; loop-nesting is a codegen-time check
        case AST_BREAK_LABEL_STMT:
        case AST_CONTINUE_LABEL_STMT:
            // Whether the label exists AND encloses this break/continue is a
            // codegen-time check (stack walk over the pushed loop/break-scope
            // frames) — mirrors the bare-break/continue precedent directly
            // above, which likewise defers "outside loop" to codegen.
            return 1;
        case AST_FALLTHROUGH_STMT:
            // gofmt-syntax-b Task 3 (P1.7): reached only when `fallthrough`
            // is NOT the direct, final statement of a switch/type-switch/
            // select clause body — that position is special-cased in
            // type_check_switch_like_body above, which never recurses into
            // type_check_statement for such a node. Two remaining shapes
            // land here: truly outside any switch/select construct
            // (fallthrough_ctx == NONE), or nested one level deeper —
            // inside an if/for/block that is itself a direct statement of
            // a clause body (fallthrough_ctx still set, inherited through
            // the nested recursive dispatch). Go gives the nested shape
            // its own distinct wording ("fallthrough statement out of
            // place"); this folds it into the same "not final statement"
            // diagnostic family instead — nested is a species of "not
            // literally final" — matching the design's 5-way split (last
            // clause / not-last-statement / type switch / select /
            // outside switch), which type_check_switch_like_body's own
            // three error sites cover the rest of.
            if (checker->fallthrough_ctx == FALLTHROUGH_CTX_NONE) {
                type_error(checker, stmt->pos, "fallthrough statement outside switch");
            } else {
                type_error(checker, stmt->pos,
                    "fallthrough statement must be the final statement in a case clause");
            }
            return 0;
        case AST_LABEL_STMT: {
            // gofmt-syntax-b Task 1: registration extracted to
            // type_check_register_label (see its doc comment) — shared with
            // type_check_switch_like_body's clause-final labeled-fallthrough
            // unwrap (Fix 5b).
            LabelStmtNode* label = (LabelStmtNode*)stmt;
            if (!type_check_register_label(checker, label->name, stmt->pos)) return 0;
            if (!label->stmt) { return 1; }
            const int ok = type_check_statement(checker, label->stmt);
            // The label owns one statement. Give the block what the check
            // added after it (see short_decl_split_reuse).
            ASTNode* last = label->stmt;
            while (last->next) { last = last->next; }
            if (last != label->stmt) {
                last->next = stmt->next;
                stmt->next = label->stmt->next;
                label->stmt->next = NULL;
            }
            return ok;
        }
        case AST_GOTO_STMT: {
            // gofmt-syntax-b Task 2: `goto L` — L must be one of this
            // function's labels (collected function-wide, forward refs
            // legal, by type_check_collect_goto_labels above). Unlike
            // labeled break/continue (T1, deferred to codegen), this is a
            // type-check-time check per the spec: goto's target is a pure
            // name lookup with no "does it enclose me" question — no
            // codegen control-flow state (loop/break-scope stack) is
            // needed to answer it, so there is no reason to defer it.
            GotoStmtNode* got = (GotoStmtNode*)stmt;
            int found = 0;
            size_t found_idx = 0;
            for (size_t i = 0; i < checker->tc_fctx.goto_label_count; i++) {
                if (checker->tc_fctx.goto_label_names[i] && got->label &&
                    strcmp(checker->tc_fctx.goto_label_names[i], got->label) == 0) {
                    found = 1;
                    found_idx = i;
                    break;
                }
            }
            if (!found) {
                type_error(checker, stmt->pos, "undefined label '%s'", got->label);
                return 0;
            }
            // arena-goto fix: reject a goto that would jump INTO an arena
            // block it is not already inside. Legal iff the label's
            // recorded arena-nesting path (snapshotted by the pre-pass,
            // types.h's goto_label_arena_chain) is a prefix of — or equal
            // to — this goto's OWN current arena_chain: that is exactly
            // the "goto only ever EXITS zero or more of its enclosing
            // arenas" shape codegen can free its way out of (mirrors
            // break/continue, which by construction can only ever target
            // an ENCLOSING frame). Anything else — the label nested in
            // MORE arenas than the goto, or in a different (sibling)
            // arena chain entirely — would require silently entering an
            // arena whose goo_arena_new never ran, which is exactly the
            // double-free/UAF SIGSEGV this check exists to close off.
            size_t label_depth = checker->tc_fctx.goto_label_arena_depth[found_idx];
            int arena_ok = label_depth <= checker->tc_fctx.arena_chain_depth;
            if (arena_ok) {
                for (size_t k = 0; k < label_depth; k++) {
                    if (checker->tc_fctx.goto_label_arena_chain[found_idx][k] != checker->tc_fctx.arena_chain[k]) {
                        arena_ok = 0;
                        break;
                    }
                }
            }
            if (!arena_ok) {
                type_error(checker, stmt->pos, "goto into arena block is not supported");
                return 0;
            }
            return 1;
        }
        case AST_GO_STMT:
            return type_check_go_stmt(checker, stmt);
        case AST_DEFER_STMT:
            return type_check_defer_stmt(checker, stmt);
        case AST_SELECT_STMT:
            return type_check_select_stmt(checker, stmt);
        case AST_SWITCH_STMT:
            return type_check_switch_stmt(checker, stmt);
        case AST_TYPE_SWITCH:
            return type_check_type_switch_stmt(checker, stmt);
        case AST_COMPTIME_BLOCK: {
            // M11-types-const-stub: minimum dispatch — treat the body as
            // ordinary statements. Engine engagement (real comptime
            // evaluation via comptime_type_evaluate) is M11-types-const-
            // integrate; this arm exists to close the "Unknown statement
            // type" failure mode for bare comptime { } blocks without
            // committing to integration depth before the spike.
            ComptimeBlockNode* cb = (ComptimeBlockNode*)stmt;
            if (!cb->body) return 1;
            return type_check_statement(checker, cb->body);
        }
        case AST_ARENA_BLOCK: {
            // arena-goto fix: push/pop the same arena_chain scratch stack
            // the goto_label_names pre-pass uses (types.h doc comment) so
            // a `goto` checked while inside this block's body sees it as
            // part of its own current arena-nesting path.
            ArenaBlockNode* ab = (ArenaBlockNode*)stmt;
            if (!ab->body) return 1;
            int pushed = checker->tc_fctx.arena_chain_depth < 16;
            if (pushed) {
                checker->tc_fctx.arena_chain[checker->tc_fctx.arena_chain_depth] = ab;
                checker->tc_fctx.arena_chain_depth++;
            }
            // A scope of its own, so that each variable of the block, and no
            // other one, has the new depth (block_escape.c needs the answer).
            scope_push(checker);
            checker->current_scope->arena_depth++;
            ab->depth = checker->current_scope->arena_depth;
            int ok = type_check_statement(checker, ab->body);
            scope_pop(checker);
            if (pushed) checker->tc_fctx.arena_chain_depth--;
            return ok;
        }
        default:
            type_error(checker, stmt->pos, "Unknown statement type");
            return 0;
    }
}

int type_check_block_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_BLOCK_STMT) return 0;
    
    BlockStmtNode* block = (BlockStmtNode*)stmt;
    
    scope_push(checker);
    
    int result = 1;
    ASTNode** const outer_slot = checker->tc_fctx.stmt_slot;
    checker->tc_fctx.stmt_slot = &block->statements;
    ASTNode* current = block->statements;
    while (current) {
        if (!type_check_statement(checker, current)) {
            result = 0;
        }
        checker->tc_fctx.stmt_slot = &current->next;
        current = current->next;
    }
    checker->tc_fctx.stmt_slot = outer_slot;

    scope_pop(checker);
    return result;
}

int type_check_expr_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_EXPR_STMT) return 0;
    
    ExprStmtNode* expr_stmt = (ExprStmtNode*)stmt;
    Type* type = type_check_expression(checker, expr_stmt->expr);
    return type != NULL;
}

int type_check_if_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_IF_STMT) return 0;
    
    IfStmtNode* if_stmt = (IfStmtNode*)stmt;
    
    // Check condition
    Type* cond_type = type_check_expression(checker, if_stmt->condition);
    if (!cond_type) return 0;
    
    // Condition must be boolean. P2.8 FIX F1 (cascade-suppression
    // completeness): a poisoned condition (bound to a previously failed
    // declaration — see register_declared_names_after_failure) must not
    // spawn a SECOND diagnostic here; silently accept it (mirroring the
    // binary-op choke point's silent-pass pattern) and let the then/else
    // branches still be checked for their own, unrelated errors.
    if (cond_type->kind != TYPE_BOOL && !type_is_poison(cond_type)) {
        type_error(checker, if_stmt->condition->pos,
                  "If condition must be boolean, got %s", type_to_string(cond_type));
        return 0;
    }
    
    // Check then branch
    if (!type_check_statement(checker, if_stmt->then_stmt)) {
        return 0;
    }
    
    // Check else branch if present
    if (if_stmt->else_stmt) {
        if (!type_check_statement(checker, if_stmt->else_stmt)) {
            return 0;
        }
    }
    
    return 1;
}

int type_check_for_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_FOR_STMT) return 0;

    ForStmtNode* for_stmt = (ForStmtNode*)stmt;

    scope_push(checker);

    int result = 1;

    // For-range: register the key as int and the value (if present)
    // as the element type of the range expression, both in scope for
    // the body. Slice/array/string/map/channel range are supported; other
    // ranged types are rejected below.
    if (for_stmt->range_expr) {
        Type* range_type = type_check_expression(checker, for_stmt->range_expr);
        if (!range_type) {
            scope_pop(checker);
            return 0;
        }
        Type* elem_type = NULL;
        // Key type defaults to Go's `int` (TYPE_INT64 here) for the index of
        // a slice/array/string range; TYPE_MAP overrides this below since a
        // map's key is not an index. The string VALUE below stays int32
        // (rune).
        Type* key_type = type_checker_get_builtin(checker, TYPE_INT64);
        if (range_type->kind == TYPE_SLICE) {
            elem_type = range_type->data.slice.element_type;
        } else if (range_type->kind == TYPE_ARRAY) {
            elem_type = range_type->data.array.element_type;
        } else if (range_type->kind == TYPE_STRING) {
            // F7: range over a string. v1 iterates BYTES (rune decoding is
            // deferred): key is the byte index, value is the byte widened to
            // int32 (rune today). int32 — not uint8 — so fmt.Println accepts
            // the value, and codegen zero-extends the i8 byte into it.
            elem_type = type_checker_get_builtin(checker, TYPE_INT32);
        } else if (range_type->kind == TYPE_MAP) {
            // Range over map: key/value bind to the map's OWN key/value
            // types, read off the Type itself rather than hardcoded — the
            // runtime now admits string/int/bool/char/pointer keys (see the
            // AST_MAP_TYPE comparability gate), and the checker never baked
            // in a single key type here.
            key_type = range_type->data.map.key_type;
            elem_type = range_type->data.map.value_type;
            if (!key_type || !elem_type) {
                type_error(checker, for_stmt->range_expr->pos,
                          "range over map: missing key/value type");
                scope_pop(checker);
                return 0;
            }
        } else if (range_type->kind == TYPE_CHANNEL) {
            // Range over channel: Go permits at most one iteration variable
            // (the received element) — there is no index to offer. The
            // grammar's single-var form (`for v := range ch`) parses `v`
            // into key_name, mirroring the slice/array/string index slot
            // (the grammar predates channel range and has no dedicated
            // production for it); that slot is reinterpreted here as the
            // received element by aliasing key_type to elem_type below, so
            // the generic key_name-binding code just past this if/else
            // chain does the right thing unmodified. The two-var form
            // (`for i, v := range ch`) always sets value_name — reject it
            // outright, matching Go's "permits only one iteration variable".
            if (for_stmt->value_name) {
                type_error(checker, for_stmt->range_expr->pos,
                          "range over channel permits at most one iteration variable");
                scope_pop(checker);
                return 0;
            }
            if (!type_check_can_receive(checker, range_type, "range over", for_stmt->range_expr->pos)) {
                scope_pop(checker);
                return 0;
            }
            elem_type = range_type->data.channel.element_type;
            if (!elem_type) {
                type_error(checker, for_stmt->range_expr->pos,
                          "range over channel: missing element type");
                scope_pop(checker);
                return 0;
            }
            key_type = elem_type;
        } else if (type_is_integer(range_type)) {
            // Range over an integer (Go 1.22): the key has the type of the
            // range expression (an untyped constant is already `int` here).
            // There is no value, so the two-variable form is an error.
            if (for_stmt->value_name) {
                type_error(checker, for_stmt->range_expr->pos,
                          "range over integer permits only one iteration variable");
                scope_pop(checker);
                return 0;
            }
            // `for x = range 5` gives an untyped constant the type of x.
            key_type = range_type;
            if (for_stmt->key_target) {
                Type* target = type_check_expression(checker, for_stmt->key_target);
                const int taken = target ? untyped_const_take_int(checker, for_stmt->range_expr, target) : -1;
                if (taken < 0) { scope_pop(checker); return 0; }
                if (taken > 0) { key_type = target; }
            }
        } else if (range_type->kind == TYPE_POINTER
                   && range_type->data.pointer.pointee_type
                   && range_type->data.pointer.pointee_type->kind == TYPE_ARRAY) {
            // Range over a pointer to an array: as the array, but the array
            // is read through the pointer and not copied.
            elem_type = range_type->data.pointer.pointee_type->data.array.element_type;
        } else {
            type_error(checker, for_stmt->range_expr->pos,
                      "for-range supported only on slice/array/string/map/channel/integer/array-pointer types");
            scope_pop(checker);
            return 0;
        }
        if (for_stmt->key_name) {
            Variable* kv = variable_new(for_stmt->key_name, key_type, stmt->pos);
            if (kv) {
                kv->is_initialized = 1;
                kv->is_loop_var = 1;  // Closures Task 2: capture rejected (see Variable.is_loop_var)
                scope_add_variable(checker->current_scope, kv);
            }
        }
        if (for_stmt->value_name && elem_type) {
            Variable* vv = variable_new(for_stmt->value_name, elem_type, stmt->pos);
            if (vv) {
                vv->is_initialized = 1;
                vv->is_loop_var = 1;  // Closures Task 2: capture rejected (see Variable.is_loop_var)
                scope_add_variable(checker->current_scope, vv);
            }
        }
    }

    // Check initialization
    if (for_stmt->init) {
        if (!type_check_statement(checker, for_stmt->init)) {
            result = 0;
        } else {
            // Closures Task 2: mark the init clause's declared names as loop
            // variables so a closure capture of them is rejected (see
            // Variable.is_loop_var, types.h). The init decl routes through
            // the ORDINARY var-decl / multi-assign checkers above — which
            // have no idea they are inside a for header — so the marking
            // happens here, after the fact: the names were just registered
            // into the for's OWN scope (pushed at the top of this function),
            // so a direct walk of current_scope->variables (deliberately NOT
            // the parent-chasing scope_lookup_variable — an init decl that
            // failed to register must not mark a same-named OUTER variable)
            // finds exactly the loop-owned bindings.
            if (for_stmt->init->type == AST_VAR_DECL) {
                const VarDeclNode* vd = (const VarDeclNode*)for_stmt->init;
                for (size_t i = 0; i < vd->name_count; i++) {
                    mark_loop_var_in_scope(checker, vd->names[i]);
                }
            } else if (for_stmt->init->type == AST_MULTI_ASSIGN &&
                       ((MultiAssignNode*)for_stmt->init)->is_short_decl) {
                // Every target, however many: `for a, b, c := 0, 0, 0; …`.
                // A fixed-size name buffer here once left the names past
                // its end capturable, which is the shared-slot result.
                const MultiAssignNode* ma = (const MultiAssignNode*)for_stmt->init;
                for (const ASTNode* t = ma->targets; t != NULL; t = t->next) {
                    if (t->type == AST_IDENTIFIER) {
                        mark_loop_var_in_scope(checker, ((const IdentifierNode*)t)->name);
                    }
                }
            } else {
                // Other init statements declare no loop-owned name.
            }
        }
    }

    // Check condition
    if (for_stmt->condition) {
        Type* cond_type = type_check_expression(checker, for_stmt->condition);
        if (!cond_type || cond_type->kind != TYPE_BOOL) {
            type_error(checker, for_stmt->condition->pos,
                      "For condition must be boolean");
            result = 0;
        }
    }
    
    // Check post statement
    if (for_stmt->post) {
        if (!type_check_statement(checker, for_stmt->post)) {
            result = 0;
        }
    }
    
    // Check body
    if (for_stmt->body) {
        if (!type_check_statement(checker, for_stmt->body)) {
            result = 0;
        }
    }
    
    scope_pop(checker);
    return result;
}

static int check_result_count(TypeChecker* checker, size_t have, size_t want, Position pos) {
    if (have == want) {
        return 1;
    }
    type_error(checker, pos, "%s return values: have %zu, want %zu",
               (have > want) ? "too many" : "not enough", have, want);
    return 0;
}

static void report_result_type(TypeChecker* checker, const Type* from, const Type* to,
                               Position pos) {
    type_error(checker, pos, "return type mismatch: cannot return %s from a function returning %s",
               type_to_string(from), type_to_string(to));
}

// Whether a result of type `from` can go into a declared result of type `to`.
// Reports the mismatch.
// `value` is NULL for a forwarded result.
static int check_result_type(TypeChecker* checker, ASTNode* value, Type* from, Type* to, Position pos) {
    if (!from || type_is_poison(from)) {
        return 1;  // reported before
    }
    if (to->kind == TYPE_INTERFACE) {
        return check_interface_assign(checker, from, to, pos);
    }
    const int assignable = value_assignable(checker, value, from, to);
    if (assignable == 0) {
        report_result_type(checker, from, to, pos);
    }
    return assignable > 0 ? 1 : 0;
}

// `return a, b`: as many values as results, and each value against its own
// result.
//
// A user struct with an Error() method is refused for an `error` result: v1's
// error value is a goo_error_t*, made only by error(...), errors.New and
// fmt.Errorf. Boxed as an interface instead, it crashed at the first
// `err.Error()`.
static int check_result_values(TypeChecker* checker, ASTNode* values, const Type* results) {
    size_t count = 0;
    for (const ASTNode* v = values; v; v = v->next) {
        count++;
    }
    size_t want_count = 1U;
    if (results->kind == TYPE_VOID) {
        want_count = 0U;
    }
    if (type_is_result_list(results)) {
        want_count = results->data.struct_type.field_count;
    }
    if (!check_result_count(checker, count, want_count, values->pos)) {
        return 0;
    }
    size_t i = 0;
    for (ASTNode* v = values; v; v = v->next, i++) {
        Type* want = results->data.struct_type.fields[i].type;
        Type* have = untyped_const_to_float(checker, v, v->node_type, want);
        if (!have && v->node_type) {
            return 0;
        }
        const bool is_custom_error = type_is_error(want) && have && !type_is_poison(have) &&
                                     (have->kind != TYPE_UNKNOWN) && !type_is_error(have);
        if (is_custom_error) {
            type_error(checker, v->pos,
                       "custom error types are not supported in "
                       "v1; construct errors with error(\"...\")");
            return 0;
        }
        if (!check_result_type(checker, v, have, want, v->pos)) {
            return 0;
        }
    }
    return 1;
}

// `return f()` for an f with more than one result. No constant is involved, so
// two numeric results must have the same type.
static int check_forwarded_results(TypeChecker* checker, const Type* from, const Type* to,
                                   Position pos) {
    const size_t have = type_is_result_list(from) ? from->data.struct_type.field_count : 1U;
    const size_t want = to->data.struct_type.field_count;
    if (!check_result_count(checker, have, want, pos)) {
        return 0;
    }
    for (size_t i = 0; i < want; i++) {
        Type* source = from->data.struct_type.fields[i].type;
        Type* target = to->data.struct_type.fields[i].type;
        if (type_is_numeric(source) && type_is_numeric(target) && (source->kind != target->kind)) {
            report_result_type(checker, source, target, pos);
            return 0;
        }
        if (!check_result_type(checker, NULL, source, target, pos)) {
            return 0;
        }
    }
    return 1;
}

int type_check_return_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_RETURN_STMT) return 0;
    
    ReturnStmtNode* ret_stmt = (ReturnStmtNode*)stmt;

    // A value-less `return` from a function declared to return an error union
    // (!T) supplies neither an error(...) construction nor a value of T, so it
    // cannot satisfy the declared type. Reject it here rather than letting
    // codegen synthesize a zeroed error union (which a caller's catch would
    // never fire on, leaving the value half as garbage).
    if (!ret_stmt->values) {
        Type* expected = checker->current_return_type;
        if (expected && type_is_error_union(expected)) {
            Type* vt = expected->data.error_union.value_type;
            // `!void` (error-only, the Go `func() error` shape) is not yet
            // supported end-to-end — the success-variant codegen can't build a
            // void-valued union (invalid IR). Reject it cleanly until the
            // void-union codegen lands, rather than crash the verifier or
            // (worse) emit a zeroed union a caller's catch never fires on.
            if (vt && vt->kind == TYPE_VOID) {
                type_error(checker, stmt->pos,
                           "!void (error-only) functions are not yet supported "
                           "in v1; use !T with a value type for now");
                return 0;
            }
            // `!T` with a real value type: a bare return supplies neither an
            // error(...) construction nor a value of T.
            type_error(checker, stmt->pos,
                       "return type mismatch: bare return from a function "
                       "returning %s (expected a value of %s or an error(...) "
                       "construction)",
                       type_to_string(expected),
                       type_to_string(vt));
            return 0;
        }
        // Bare return from an UNNAMED multi-result function `func f() (int, int)`
        // is invalid in Go — a bare return is only allowed when results are
        // named. The parser tags such a result list as a TYPE_STRUCT whose
        // fields all carry synthetic `_N` names (a SINGLE named/unnamed result
        // is collapsed to a scalar in type_from_ast and never reaches here, and
        // a NAMED tuple keeps the user's field names). Reject it here rather
        // than letting codegen synthesize a zeroed aggregate (`return` would
        // silently yield 0,0 — a miscompile).
        if (expected && expected->kind == TYPE_STRUCT &&
            expected->data.struct_type.field_count > 0) {
            int all_synthetic = 1;
            for (size_t i = 0; i < expected->data.struct_type.field_count; i++) {
                if (!is_synthetic_result_name(expected->data.struct_type.fields[i].name)) {
                    all_synthetic = 0;
                    break;
                }
            }
            if (all_synthetic) {
                type_error(checker, stmt->pos,
                           "not enough return values: bare return is only allowed "
                           "when the function has named results");
                return 0;
            }
        }
        return 1;
    }

    // Type-check EVERY returned expression (the values are a ->next list for a
    // multi-value return), so codegen sees a resolved node_type on each — e.g.
    // the T(x) conversions in `return uint(a), uint(b)`. The single-value
    // compatibility logic below still keys off the first value / the tuple.
    for (ASTNode* v = ret_stmt->values; v; v = v->next) {
        if (!type_check_expression(checker, v)) return 0;
    }

    // Check return value if present
    {
        Type* return_type = type_check_expression(checker, ret_stmt->values);
        if (!return_type) return 0;

        // P2.8 T4.2 (cascade suppression): a poisoned value (bound to a
        // previously failed declaration — see
        // register_declared_names_after_failure) must not spawn a SECOND
        // diagnostic here either. Without this, `return x` on a poisoned
        // `x` fell through to the mismatch check below and leaked the
        // internal "<poisoned>" type name into a user-facing "return type
        // mismatch" message — found by this task's own try-precedence-hint
        // probe (`x := try f() + 1; return x`), not by the recon's original
        // narrower `+`/println probe shape.
        if (type_is_poison(return_type)) return 1;

        // Fix 2 (comptime-param functions are not first-class values):
        // `return fill` would hand the caller a Variable-less function VALUE
        // with no func_decl_node to check a later call's arguments against —
        // the same bypass the var-decl/assignment guards close, for the
        // return-value channel.
        if (!reject_comptime_function_value(checker, ret_stmt->values, return_type,
                                            stmt->pos, "returned")) {
            return 0;
        }

        if (ret_stmt->values->next && checker->current_return_type) {
            return check_result_values(checker, ret_stmt->values, checker->current_return_type);
        }

        // When the enclosing function returns an error union (!T), the returned
        // expression is valid iff it is an error(...) construction / another !T
        // forwarded whole (its resolved type is THE SAME error union) OR its
        // type is compatible with the union's value type T. A plain value of an
        // incompatible type (e.g. `return "str"` from an !int function) is a
        // clean type error here, before it can reach codegen / the verifier.
        //
        // The forward case must require type_equals against the enclosing union,
        // not merely type_is_error_union: a mismatched !T (e.g. forwarding an
        // !string out of an !int function) is otherwise waved through here and
        // then crashes the LLVM verifier with a return-operand type mismatch.
        // error(...) resolves to exactly current_return_type (see
        // expression_checker.c), so type_equals also accepts genuine
        // error(...) constructions.
        Type* expected = checker->current_return_type;
        if (expected && type_is_error_union(expected)) {
            Type* value_type = expected->data.error_union.value_type;
            return_type = untyped_const_to_float(checker, ret_stmt->values, return_type, value_type);
            if (!return_type) { return 0; }
            int is_error_or_forward = type_equals(return_type, expected);
            const int is_value = value_assignable(checker, ret_stmt->values, return_type, value_type);
            if (is_value < 0) { return 0; }
            if (!is_error_or_forward && !is_value) {
                type_error(checker, stmt->pos,
                           "return type mismatch: cannot return %s from a function "
                           "returning %s (expected %s or an error(...) construction)",
                           type_to_string(return_type),
                           type_to_string(expected),
                           type_to_string(value_type));
                return 0;
            }
        } else if (expected) {
            if (expected->kind != TYPE_VOID && return_type->kind == TYPE_VOID) {
                type_error(checker, ret_stmt->values->pos, "used as value");
                return 0;
            }
            // Non-error-union enclosing return type. Reject a returned value
            // whose type is incompatible with the declared return type here,
            // before it reaches codegen and crashes the LLVM verifier with a
            // "return type does not match operand type" mismatch.

            if (type_is_result_list(expected)) {
                return check_forwarded_results(checker, return_type, expected,
                                               ret_stmt->values->pos);
            }

            return_type = untyped_const_to_float(checker, ret_stmt->values, return_type, expected);
            if (!return_type) { return 0; }

            // A value returned from a function with no declared return type
            // (void) is always a mismatch (Go: "too many return values").
            if (expected->kind == TYPE_VOID) {
                type_error(checker, stmt->pos,
                           "return type mismatch: cannot return a value from a "
                           "function with no return type");
                return 0;
            }

            // An unresolved operand type (TYPE_UNKNOWN — e.g. a bare nil or an
            // expression the checker couldn't pin down) is not something we can
            // soundly reject; defer rather than risk a false positive.
            if (return_type->kind == TYPE_UNKNOWN) {
                return 1;
            }

            // type_compatible() no longer permits ANY numeric->numeric pair —
            // it now rejects float->int specifically (T3's asymmetric fix for
            // the silent bit-store: `var i int64 = float32(2.5)` used to
            // reinterpret the float's raw bits instead of converting), while
            // still permitting int<->int width mismatches and int->float. A
            // return value reaches codegen with NO trunc/ext/fptosi inserted
            // for those still-permitted numeric mismatches. So a numeric
            // return whose machine representation differs from the declared
            // return type — a wider/narrower integer (e.g. an int64 call
            // result from an int function) — would slip past type_compatible
            // and crash the LLVM verifier with a return-operand mismatch.
            // Reject those here. The sole exception
            // codegen DOES coerce is an untyped integer constant expression
            // (literal `42`, or constant arithmetic like `1 + 1` / `1 << 3`)
            // returned into a WIDER-OR-EQUAL integer type (e.g. `return 42` or
            // `return 1 + 1` from an int64 function): codegen SExt-widens the
            // i32 constant to match. It does NOT truncate, so a NARROWING target
            // (e.g. `return 65` into a byte) gets no trunc and must still be
            // rejected here — gate the exemption on expected being no narrower
            // than the operand, mirroring codegen's widen-only behavior.
            const int shift_adapted = untyped_const_adapt_shift(checker, ret_stmt->values, expected);
            if (shift_adapted < 0) { return 0; }
            if (shift_adapted > 0) { return_type = expected; }
            if (type_is_numeric(return_type) && type_is_numeric(expected)) {
                int same_kind  = (type_is_float(return_type) == type_is_float(expected));
                int same_width = (type_size(return_type) == type_size(expected));
                // An untyped integer constant expression (`return 1`,
                // `return 1 + 1`) coerces into any integer return type in
                // which it is REPRESENTABLE (Go representability rule) —
                // WIDENING (`return 0` from an int64 fn) OR NARROWING
                // (`return 1` from an int8 fn), exactly as Go accepts an
                // untyped constant into a typed context. Codegen materializes
                // the constant directly at the declared return width (SExt to
                // widen, constant-rebuild to narrow — see the return-coercion
                // path in statement_codegen.c), so no machine-representation
                // mismatch reaches the verifier. The old gate additionally
                // required expected be no NARROWER than the operand's default
                // type (int64), which wrongly rejected every `return <literal>`
                // from a sub-int64 function (int8/16/32, uint8/16/32) — a
                // single-function false positive that the return-stmt's
                // lookahead position (get_current_position in parser.y points
                // at the NEXT decl) then mis-blamed on a later sibling, giving
                // the illusion of cross-decl poisoning.
                int int_const_coerce =
                    type_is_integer(expected) &&
                    untyped_const_is_int_expr(ret_stmt->values);

                // Representability gate: an untyped constant's default type
                // has no fixed width, but its VALUE does need to fit the
                // declared return type — Go rejects `return 300` from a
                // `func() int8` at compile time ("constant 300 overflows
                // int8"), not truncate it silently. Fold the constant here
                // (the same fold codegen's return-coercion block reaches for
                // via LLVMConstIntGetSExtValue/ZExtValue, just done on the AST
                // instead of the already-built LLVM constant) and reject
                // out-of-range values before they can reach that unchecked
                // narrowing rebuild. A fold failure (e.g. a divide-by-zero
                // constant subexpression) is left to fall through unchecked —
                // out of scope for this gate.
                if (int_const_coerce) {
                    uint64_t raw;
                    int negated = const_range_is_negated(ret_stmt->values);
                    int bare_literal = const_range_is_bare_int(ret_stmt->values);
                    if (goo_fold_const_int(ret_stmt->values, &raw) &&
                        !const_range_int_fits(raw, expected, negated,
                                                  bare_literal)) {
                        type_error(checker, ret_stmt->values->pos,
                                   "constant %lld overflows %s",
                                   (long long)(int64_t)raw,
                                   type_to_string(expected));
                        return 0;
                    }
                }

                if (!int_const_coerce) {
                    bool refused = !same_kind || !same_width;
                    if (type_is_integer(return_type) && type_is_integer(expected)) {
                        const int mismatch = int_type_mismatch(checker, ret_stmt->values, return_type, expected);
                        if (mismatch < 0) { return 0; }
                        refused = mismatch > 0;
                    }
                    if (refused) {
                        // Point at the returned value, not stmt->pos: a return
                        // statement's pos is the post-parse lookahead (the next
                        // decl's line), which mis-attributes the diagnostic.
                        Position epos = ret_stmt->values ? ret_stmt->values->pos
                                                          : stmt->pos;
                        type_error(checker, epos,
                                   "return type mismatch: cannot return %s from a "
                                   "function returning %s",
                                   type_to_string(return_type),
                                   type_to_string(expected));
                        return 0;
                    }
                }
            }

            // Returning a concrete implementer into an interface return type
            // (P4-3) — accept iff it satisfies the interface.
            if (expected->kind == TYPE_INTERFACE) {
                if (!check_interface_assign(checker, return_type, expected, stmt->pos)) {
                    return 0;
                }
            } else if (!type_compatible(return_type, expected)) {
                type_error(checker, stmt->pos,
                           "return type mismatch: cannot return %s from a "
                           "function returning %s",
                           type_to_string(return_type),
                           type_to_string(expected));
                return 0;
            }
        }
    }

    return 1;
}

// go and defer make a value of the function, and a C function has none.
static bool reject_extern_statement(TypeChecker* checker, ASTNode* call, const char* statement) {
    if (call->type != AST_CALL_EXPR) {
        return true;
    }
    const Variable* function = type_check_extern_callee(checker, ((CallExprNode*)call)->function);
    if (!function) {
        return true;
    }
    type_error(checker, call->pos, "extern \"C\": %s cannot run '%s'. Call it in a Goo function, and use %s on that.",
               statement, function->name, statement);
    return false;
}

int type_check_go_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_GO_STMT) return 0;
    
    GoStmtNode* go_stmt = (GoStmtNode*)stmt;
    
    // Type check the function call expression
    if (go_stmt->call) {
        if (!reject_extern_statement(checker, go_stmt->call, "go")) {
            return 0;
        }
        Type* call_type = type_check_expression(checker, go_stmt->call);
        if (!call_type) return 0;
        
        // TODO: Validate that the expression is a function call
    }
    
    return 1;
}

// Codegen evaluates the operand x of `defer x.m()` when the statement runs. Go
// evaluates the RECEIVER then, which is `&x` for a value x and a pointer receiver,
// and `*x` for a pointer x and a value receiver. Write that operator into the
// tree: without it, m changes a copy of x, or reads x too late (issue #581). The
// escape passes read an explicit `&` already.
static bool defer_bind_receiver(TypeChecker* checker, ASTNode* callee) {
    if (!callee || callee->type != AST_SELECTOR_EXPR) { return true; }
    SelectorExprNode* sel = (SelectorExprNode*)callee;
    const Type* recv = sel->expr->node_type;
    if (!recv || recv->kind == TYPE_INTERFACE || recv->kind == TYPE_PACKAGE) { return true; }
    const char* type_name = type_receiver_name(recv);
    char* mangled = type_name ? type_method_mangled_name(type_name, sel->selector) : NULL;
    if (!mangled) { return true; }   // no method set
    const Variable* method = type_checker_lookup_method(checker, recv, sel->selector, mangled);
    free(mangled);
    if (!method || !method->type || method->type->kind != TYPE_FUNCTION) { return true; }   // a field of a function type
    GOO_ASSERT(method->type->data.function.param_count > 0U);
    const bool takes_pointer = method->type->data.function.param_types[0]->kind == TYPE_POINTER;
    const bool has_pointer = recv->kind == TYPE_POINTER;
    if (takes_pointer == has_pointer) { return true; }
    sel->expr = (ASTNode*)ast_unary_expr_new(takes_pointer ? TOKEN_BIT_AND : TOKEN_MULTIPLY, sel->expr, sel->expr->pos);
    return type_check_expression(checker, sel->expr) != NULL;
}

int type_check_defer_stmt(TypeChecker* checker, ASTNode* stmt) {
    if (!checker || !stmt || stmt->type != AST_DEFER_STMT) return 0;

    DeferStmtNode* defer_stmt = (DeferStmtNode*)stmt;

    // The grammar only produces `defer call_expr`, so `call` is a call
    // expression. Type-check it so argument types/arity are validated at the
    // defer site. Codegen snapshots the arguments here (defer-time evaluation,
    // Go semantics) and emits the call, guarded by a runtime active flag, at
    // each function-exit path.
    if (defer_stmt->call) {
        if (defer_stmt->call->type != AST_CALL_EXPR) {
            type_error(checker, stmt->pos, "defer requires a function call");
            return 0;
        }
        if (!reject_extern_statement(checker, defer_stmt->call, "defer")) {
            return 0;
        }
        Type* call_type = type_check_expression(checker, defer_stmt->call);
        if (!call_type) return 0;
        if (!defer_bind_receiver(checker, ((CallExprNode*)defer_stmt->call)->function)) { return 0; }
    }

    return 1;
}
Type* type_check_expression(TypeChecker* checker, ASTNode* expr);
