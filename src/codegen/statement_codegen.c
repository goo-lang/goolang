#include "codegen.h"
#include "release_decision.h"
#include "types.h"
#include "comptime.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/alloc.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/coerce.h"
#include "src/codegen/interfaces.h"
#include "src/codegen/map_slots.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/nullable.h"
#include "src/codegen/scope_exit.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

// Statement code generation: the statement dispatcher and every
// statement kind (block, expr, if, for, return, go, defer, select,
// unsafe, asm). Split from function_codegen.c (refactor, no behavior
// change) — declarations (func/var/const) stay there.

// Defined in src/types/type_checker.c. Registers a synthetic defer-snapshot
// binding so the deferred call re-type-checked at function exit resolves its
// rewritten `__goo_deferN_argM` arguments instead of erroring. Forward-declared
// here (rather than in the shared types.h) to keep this change scoped.
void type_checker_declare_synthetic(TypeChecker* checker, const char* name, Type* type);


#if LLVM_AVAILABLE
// Loop-context stack (break/continue targets, labeled break/continue, goto
// labels): pushed on entry to a for-loop/switch/select body, popped on
// exit. Codegen hardening R1 moved this state off CodeGenerator into
// codegen->cfctx (ControlFlowContext, codegen_cfctx.h) and the push/pop/
// find/get-or-create logic that used to live here as file-static helpers
// (codegen_push_loop/codegen_pop_loop/codegen_push_break_scope/codegen_
// get_or_create_label_block) into src/codegen/cfctx.c as cfctx_push_loop/
// cfctx_pop/cfctx_push_break_scope/cfctx_get_or_create_goto_block — see
// that file and codegen_cfctx.h for the full API and field-by-field detail.

#endif

#if LLVM_AVAILABLE
static int is_blank_target(const ASTNode* t) {
    return t->type == AST_IDENTIFIER && strcmp(((const IdentifierNode*)t)->name, "_") == 0;
}

// The type of `m` when `t` is `m[k]` and `m` is a map, or NULL.
static const Type* map_type_of_target(const ASTNode* t) {
    if (t->type != AST_INDEX_EXPR) {
        return NULL;
    }
    const ASTNode* base = ((const IndexExprNode*)t)->expr;
    const Type* type = base ? base->node_type : NULL;
    return (type && (type->kind == TYPE_MAP)) ? type : NULL;
}

// The state of one target of a tuple assignment. A target that is not a name has
// an address, or it is an element of a map, which has no address. Both fields
// are empty for a name and for `_`.
typedef struct {
    ValueInfo* address;
    MapElement element;   // in use when element.handle is not NULL
    ArcReplaced replaced; // what the store to a name replaced
} AssignTarget;

// Phase 1 of Go's assignment for the targets: "the operands of index
// expressions and pointer indirections on the left ... are evaluated" before
// any store. `i, x[i] = 1, 100` must store into x[0], so the address of every
// non-identifier target is computed here, before the first store and after the
// calls and the values of the statement: a bad index in a value stops the
// program before a bad index in a target. An identifier's address is its slot,
// which no store in this statement can move, so it is resolved at its store as
// before (and emits no IR either way).
static bool multi_assign_target(CodeGenerator* codegen, TypeChecker* checker, ASTNode* t,
                                AssignTarget* out) {
    if (t->type == AST_IDENTIFIER) {
        return true;
    }
    const Type* map_type = map_type_of_target(t);
    if (map_type) {
        return codegen_map_element(codegen, checker, (IndexExprNode*)t, map_type, &out->element);
    }
    out->address = codegen_emit_lvalue_address(codegen, checker, t);
    if (!out->address || !out->address->is_lvalue) {
        codegen_error(codegen, t->pos, "multi-assign target must be an addressable lvalue");
        return false;
    }
    return true;
}

static int multi_assign_targets(CodeGenerator* codegen, TypeChecker* checker,
                                MultiAssignNode* ma, AssignTarget* early) {
    ASTNode* t = ma->targets;
    for (size_t i = 0; i < ma->count; i++) {
        GOO_ASSERT(t != NULL);
        if (!multi_assign_target(codegen, checker, t, &early[i])) {
            return 0;
        }
        t = t->next;
    }
    return 1;
}

static bool multi_assign_names_twice(const MultiAssignNode* ma, const char* name) {
    size_t found = 0;
    for (const ASTNode* t = ma->targets; t; t = t->next) {
        if ((t->type == AST_IDENTIFIER) &&
            (strcmp(((const IdentifierNode*)t)->name, name) == 0)) {
            found++;
        }
    }
    return found > 1U;
}

// Before the store of `value`, from the expression `source`, into the name `t`:
// what multi_assign_release_replaced must release. `source` is NULL for a field
// of a call result.
static ArcReplaced multi_assign_take_replaced(CodeGenerator* codegen, const MultiAssignNode* ma,
                                              const ASTNode* t, LLVMValueRef slot,
                                              LLVMValueRef value, ASTNode* source) {
    const ArcReplaced nothing = {0};
    if (t->type != AST_IDENTIFIER) {
        return nothing;
    }
    const char* name = ((const IdentifierNode*)t)->name;
    // `a, a = []int{7}, append(a, 3)`: the second value can be the array that
    // the first store replaced. Nobody writes this, so it can leak.
    if (multi_assign_names_twice(ma, name)) {
        return nothing;
    }
    if (source && release_decision_is_self_append(name, source)) {
        return codegen_arc_take_replaced_buffer(codegen, slot, value, name);
    }
    return codegen_arc_take_replaced(codegen, slot);
}

// After the last store, and not at the store that replaces the value: a later
// store can still use it. `k, m[k] = v, 1` copies the bytes of the old k, and
// `s, s[0] = v, 1` writes into the old array.
static void multi_assign_release_replaced(CodeGenerator* codegen, const MultiAssignNode* ma,
                                          AssignTarget* early) {
    for (size_t i = 0; i < ma->count; i++) {
        codegen_arc_release_replaced(codegen, &early[i].replaced);
    }
}

// The address to store target `t` through: the phase-1 address for an
// index, selector or deref target, the slot for an identifier.
static ValueInfo* multi_assign_store_address(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* t, ValueInfo* early) {
    if (early) {
        return early;
    }
    ValueInfo* target = codegen_emit_lvalue_address(codegen, checker, t);
    if (!target || !target->is_lvalue) {
        codegen_error(codegen, t->pos,
                      "multi-assign target must be an addressable lvalue");
        return NULL;
    }
    return target;
}

static int codegen_generate_multi_assign_n(CodeGenerator* codegen, TypeChecker* checker,
                                           MultiAssignNode* ma, AssignTarget* early,
                                           LLVMValueRef* rvals, Type** rtypes,
                                           ASTNode** rnodes);
#endif

#if LLVM_AVAILABLE
static bool hold_assigned_values(CodeGenerator* codegen, TypeChecker* checker,
                                 const MultiAssignNode* ma) {
    const ASTNode* target = ma->targets;
    for (ASTNode* value = ma->values; value; value = value->next) {
        GOO_ASSERT(target != NULL);
        if (!codegen_hold_for(codegen, checker, value, target->node_type)) {
            return false;
        }
        target = target->next;
    }
    return true;
}

// The type of result `i` of a function, or NULL.
static Type* result_type(const Type* results, size_t i) {
    return (results && (results->kind == TYPE_STRUCT) &&
            (i < results->data.struct_type.field_count))
               ? results->data.struct_type.fields[i].type
               : NULL;
}

static bool hold_returned_values(CodeGenerator* codegen, TypeChecker* checker, ASTNode* values,
                                 const Type* results) {
    size_t i = 0;
    for (ASTNode* value = values; value; value = value->next) {
        if (!codegen_hold_for(codegen, checker, value, result_type(results, i))) {
            return false;
        }
        i++;
    }
    return true;
}
#endif

// Multi-name `a, b, c := v1, v2, v3` / `a, b, c = v1, v2, v3` and the
// one-value destructure `a, b, c = f()`. Simultaneous-evaluation semantics:
// the calls run first (see codegen_hold_calls), pass 1 evaluates EVERY
// right-hand side to an rvalue (loading lvalue operands now, before any store),
// then the targets are evaluated (see multi_assign_targets), and pass 2
// binds/stores left to right. So `a, b = b, a`
// swaps — both rvalues are read before either target is written.
int codegen_generate_multi_assign(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_MULTI_ASSIGN) return 0;
    MultiAssignNode* ma = (MultiAssignNode*)stmt;
    GOO_ASSERT(ma->count >= 2);

    // One slot per target for each of the per-statement arrays. calloc so a
    // target with nothing to evaluate early (an identifier) reads NULL.
    AssignTarget* early = calloc(ma->count, sizeof(AssignTarget));
    LLVMValueRef* rvals = calloc(ma->count, sizeof(LLVMValueRef));
    Type** rtypes = calloc(ma->count, sizeof(Type*));
    ASTNode** rnodes = calloc(ma->count, sizeof(ASTNode*));
    int ok = 0;
    if (!early || !rvals || !rtypes || !rnodes) {
        codegen_error(codegen, stmt->pos, "out of memory in multi-assign");
    } else {
        const struct HeldValue* outer = codegen->held;
        if (codegen_hold_calls_in_list(codegen, checker, ma->targets) &&
            hold_assigned_values(codegen, checker, ma)) {
            ok = codegen_generate_multi_assign_n(codegen, checker, ma, early,
                                                 rvals, rtypes, rnodes);
        }
        codegen_drop_held(codegen, outer);
    }
    free(early);
    free(rvals);
    free(rtypes);
    free(rnodes);
    return ok;
#endif
}

#if LLVM_AVAILABLE
// Makes `value` fit a slot of type `to`: a nil gets the form of the slot, a T
// becomes a ?T, and a value goes into an interface. `source` is the expression
// of the value, or NULL when it is one result of a call.
static bool fit_value_to_slot(CodeGenerator* codegen, TypeChecker* checker, Type* to,
                              const ASTNode* source, ValueInfo* value, Position pos) {
    const bool is_nil = source && (source->type == AST_LITERAL) &&
                        (((const LiteralNode*)source)->literal_type == TOKEN_NIL);
    if (is_nil && to && ((to->kind == TYPE_NULLABLE) || type_is_nilable_ref_kind(to))) {
        ValueInfo* nil = codegen_generate_null_literal(codegen, checker, to);
        if (!nil) {
            return false;
        }
        value->llvm_value = nil->llvm_value;
        value->goo_type = to;
        value_info_free(nil);
        return true;
    }
    return codegen_coerce_arg_to_param(codegen, checker, to, value, pos) != 0;
}

static int codegen_generate_multi_assign_n(CodeGenerator* codegen, TypeChecker* checker,
                                           MultiAssignNode* ma, AssignTarget* early,
                                           LLVMValueRef* rvals, Type** rtypes,
                                           ASTNode** rnodes) {
    const ASTNode* stmt = &ma->base;

    // Destructuring assignment `a, b, c = f()`: a SINGLE multi-return value
    // (a struct) spread across the targets. Detected by a values chain shorter
    // than the target count. Evaluate the struct once, ExtractValue each
    // field, and store into the corresponding target lvalue. (The `:=`
    // single-value form is a VarDeclNode, handled elsewhere — this is the `=`
    // assignment form.)
    size_t vcount = 0;
    for (ASTNode* v = ma->values; v; v = v->next) vcount++;
    if (vcount == 1 && !ma->is_short_decl) {
        ValueInfo* rhs = codegen_generate_expression(codegen, checker, ma->values);
        if (!rhs) {
            codegen_error(codegen, stmt->pos, "Failed to evaluate destructure RHS");
            return 0;
        }
        if (!multi_assign_targets(codegen, checker, ma, early)) {
            value_info_free(rhs);
            return 0;
        }
        size_t i = 0;
        for (ASTNode* t = ma->targets; t; t = t->next, i++) {
            // `_` discards its field — no lvalue to resolve, no store.
            if (is_blank_target(t)) {
                continue;
            }
            LLVMValueRef field = LLVMBuildExtractValue(codegen->builder,
                                                       rhs->llvm_value, (unsigned)i, "destr");
            // Coerce the field to the target's width before storing (same
            // rule as the two-value pass-2 store below): an int-returning
            // f() spread into narrower targets otherwise stores 8 bytes
            // over each narrow alloca and corrupts the stack. Per-field
            // signedness comes from the multi-return's TYPE_STRUCT payload
            // (mirrors the `:=` destructure in function_codegen.c).
            Type* field_goo = (rhs->goo_type &&
                               rhs->goo_type->kind == TYPE_STRUCT &&
                               i < rhs->goo_type->data.struct_type.field_count)
                              ? rhs->goo_type->data.struct_type.fields[i].type
                              : NULL;
            if (early[i].element.handle) {
                if (!codegen_map_element_store(codegen, checker, &early[i].element, field,
                                               field_goo, t->pos)) {
                    value_info_free(rhs);
                    return 0;
                }
                continue;
            }
            ValueInfo* target = multi_assign_store_address(codegen, checker, t, early[i].address);
            if (!target) {
                value_info_free(rhs);
                return 0;
            }
            ValueInfo result = {.llvm_value = field, .goo_type = field_goo};
            if (!fit_value_to_slot(codegen, checker, target->goo_type, NULL, &result, t->pos)) {
                value_info_free(rhs);
                return 0;
            }
            field = result.llvm_value;
            if (target->goo_type) {
                LLVMTypeRef tt = codegen_type_to_llvm(codegen, target->goo_type);
                if (tt) {
                    field = codegen_coerce_to_type(codegen, field,
                                                   field_goo ? type_is_signed(field_goo) : 1,
                                                   tt);
                }
            }
            // The SECOND store site, and it needs the same release as pass 2
            // below. `a, b = f()` reaches here instead, so a fix applied only
            // to the two-value form would leak half the shape it set out to
            // close.
            //
            // NO SELF-APPEND GUARD IS NEEDED HERE, and the reason is
            // structural rather than lucky: this arm runs only when ONE value
            // feeds TWO targets, so that value is a single call returning a
            // struct. `append(a, x)` returns a slice, not a two-field
            // multi-return, and could never be spread across two targets.
            //
            // UNPROBED TODAY, and that is stated rather than implied. Nothing
            // reaches this store with a RELEASE_OK verdict: the value comes
            // from a Goo callee, and condition 2 refuses it because
            // param_escape's return_escapes describes the returned VALUE and
            // not whether the callee allocated it fresh. Measured on
            // examples/arc_multi_assign_probe.goo's `destructured`, which reads
            // RELEASE_NO_NOT_OWNED for both targets. The call is a no-op until
            // that changes, which is exactly why it is here -- the day
            // condition 2 learns to read a Goo callee's freshness, this site
            // must not be the one nobody remembered.
            early[i].replaced = multi_assign_take_replaced(codegen, ma, t, target->llvm_value,
                                                           field, NULL);
            LLVMBuildStore(codegen->builder, field, target->llvm_value);
        }
        multi_assign_release_replaced(codegen, ma, early);
        value_info_free(rhs);
        return 1;
    }

    // Pass 1: evaluate all RHS values up front (the load-bearing step).
    // rnodes keeps each value's AST node for pass 2's self-append guard. The
    // guard has to ask about the SOURCE expression, and by pass 2 only the
    // evaluated LLVM value is in hand.
    size_t n = 0;
    for (ASTNode* v = ma->values; v && n < ma->count; v = v->next) {
        ValueInfo* vi = codegen_generate_expression(codegen, checker, v);
        if (!vi) {
            codegen_error(codegen, stmt->pos, "Failed to evaluate multi-assign value");
            return 0;
        }
        rnodes[n] = v;
        // Read the current value of an lvalue operand NOW, before any store.
        if (vi->is_lvalue && vi->goo_type) {
            LLVMTypeRef vt = codegen_type_to_llvm(codegen, vi->goo_type);
            if (vt) {
                vi->llvm_value = LLVMBuildLoad2(codegen->builder, vt, vi->llvm_value, "ma_rval");
                vi->is_lvalue = 0;
            }
        }
        rvals[n] = vi->llvm_value;
        rtypes[n] = vi->goo_type;
        n++;
        value_info_free(vi);
    }
    if (!ma->is_short_decl && !multi_assign_targets(codegen, checker, ma, early)) {
        return 0;
    }

    // Pass 2: bind (`:=`) or store (`=`) each target.
    size_t i = 0;
    for (ASTNode* t = ma->targets; t; t = t->next, i++) {
        if (i >= n) {
            codegen_error(codegen, stmt->pos, "multi-assign target/value count mismatch");
            return 0;
        }

        if (multi_assign_declares(ma, t)) {
            const char* nm = ((IdentifierNode*)t)->name;
            // `_` is a discard — no slot, no binding (mirrors the typecheck).
            if (strcmp(nm, "_") == 0) {
                continue;
            }
            LLVMTypeRef llty = codegen_type_to_llvm(codegen, rtypes[i]);
            if (!llty) {
                codegen_error(codegen, t->pos, "multi-assign: no type for '%s'", nm);
                return 0;
            }
            LLVMValueRef slot = codegen_alloc_local(codegen, llty, nm);
            LLVMBuildStore(codegen->builder, rvals[i], slot);
            ValueInfo* vi = value_info_new(nm, slot, rtypes[i]);
            vi->is_lvalue = 1;
            vi->is_initialized = 1;
            vscope_add(codegen, vi);
            // Mirror the var-decl path: keep the checker scope populated so
            // later codegen re-checks of `nm` resolve (ignore dup failures).
            Variable* tv = variable_new(nm, rtypes[i], t->pos);
            if (tv) {
                tv->is_initialized = 1;
                scope_add_variable(checker->current_scope, tv);
            }
        } else {
            // `_` discards its value — no lvalue to resolve, no store.
            if (is_blank_target(t)) {
                continue;
            }
            if (early[i].element.handle) {
                if (!codegen_map_element_store(codegen, checker, &early[i].element, rvals[i],
                                               rtypes[i], t->pos)) {
                    return 0;
                }
                continue;
            }
            ValueInfo* target = multi_assign_store_address(codegen, checker, t, early[i].address);
            if (!target) {
                return 0;
            }
            ValueInfo value = {.llvm_value = rvals[i], .goo_type = rtypes[i]};
            if (!fit_value_to_slot(codegen, checker, target->goo_type, rnodes[i], &value, t->pos)) {
                return 0;
            }
            LLVMValueRef sval = value.llvm_value;
            // Coerce a mismatched-width RHS to the target's width before
            // storing (mirrors codegen_assign_value). An
            // untyped-int rvalue is an i64; storing it raw into an i8/i16/i32
            // slot writes 8 bytes over a narrower alloca — clobbering
            // adjacent locals and the epilogue (correct prints, then
            // SIGSEGV/garbage). The shared helper no-ops on kinds it doesn't
            // handle (aggregates, pointers, matching types).
            if (target->goo_type && rtypes[i]) {
                LLVMTypeRef tt = codegen_type_to_llvm(codegen, target->goo_type);
                if (tt) {
                    sval = codegen_coerce_to_type(codegen, sval,
                                                  type_is_signed(rtypes[i]), tt);
                }
            }
            // Take what this slot holds before the store drops it. The release
            // comes after the last store (multi_assign_release_replaced).
            // Without it `a, b = x, y` leaked both previous values. Measured on
            // examples/arc_multi_assign_probe.goo: 44,999 bytes in 2,000 blocks
            // leaked with release ON, which is what release OFF leaks.
            //
            // POSITION IS THE WHOLE CORRECTNESS ARGUMENT. `a, b = b, a` reads
            // BOTH rvalues in pass 1, before either store. Releasing during
            // pass 1 would free a buffer the other target is about to store,
            // and the swap would read freed memory. Here every rvalue is
            // already in hand, exactly as the single-assign arm relies on for
            // `s = s + "x"`.
            //
            // THE SELF-APPEND GUARD IS NOT OPTIONAL, and it is the SAME
            // predicate, not a second copy. `a, b = append(a, x), y` is not a
            // rebind: the result keeps a's elements, so a release-before-store
            // would free elements the new array still holds. Only the replaced
            // array goes, and only when the append moved it -- the same helper
            // the single-assign arm calls. Reimplementing the test here would
            // give two rules that must agree while different code maintains
            // them -- the shape that already cost this branch a use-after-free
            // in #284.
            //
            // THIS IS PASS 2, so every rvalue is already in hand. In
            // `a, b = append(a, x), a` the second rvalue holds a's OLD header,
            // and b keeps it after the free. Condition 7 is what refuses that
            // shape (b's recorded value names a), so `a` has no approved slot
            // here and the call below emits nothing. Release-decision row 84.
            early[i].replaced = multi_assign_take_replaced(codegen, ma, t, target->llvm_value,
                                                           sval, rnodes[i]);
            // Do NOT free `target`: for an identifier it aliases the live
            // value-table entry (freeing it would undefine the variable).
            LLVMBuildStore(codegen->builder, sval, target->llvm_value);
        }
    }
    multi_assign_release_replaced(codegen, ma, early);
    return 1;
}
#endif

static int generate_statement(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt);

int codegen_generate_statement(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
    if (!codegen || !checker || !stmt) return 0;

    // A statement can be in an expression: in a function literal, a catch or a match. Its
    // own expressions still have calls to run. What it holds is for its own code only.
    const struct HeldValue* outer = codegen->held;
    codegen->calls_held = false;
    const int ok = generate_statement(codegen, checker, stmt);
    codegen_drop_held(codegen, outer);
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
// codegen_generate_switch_stmt (statement_codegen.c) around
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
static int generate_scoped_statements(CodeGenerator* codegen, TypeChecker* checker, ASTNode* first) {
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
    return generate_scoped_statements(codegen, checker, ((BlockStmtNode*)stmt)->statements);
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
        if (!generate_scoped_statements(codegen, checker, clause->body)) {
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

    if (!generate_scoped_statements(codegen, checker, ((const TypeCaseNode*)c)->body)) {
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

#if LLVM_AVAILABLE
// Makes a slot at the end of `preheader`, the block in front of a loop, and puts
// the builder back where it was.
static LLVMValueRef alloc_in_preheader(CodeGenerator* codegen, const char* name,
                                       LLVMTypeRef llvm_type, LLVMBasicBlockRef preheader) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef end = LLVMGetBasicBlockTerminator(preheader);
    GOO_ASSERT(end != NULL);
    LLVMPositionBuilderBefore(codegen->builder, end);
    LLVMValueRef slot = codegen_alloc_local(codegen, llvm_type, name);
    codegen_set_insert_point(codegen, here);
    return slot;
}

// Makes the slot of a range variable, and binds the name. Returns NULL when the
// clause has no such variable. Go 1.22 gives each iteration its own variable, so
// call this where the iteration starts: a slot on the heap comes from an
// allocation at this point. When no address outlives an iteration, one slot
// serves all of them, and it is made in the preheader. A stack slot goes to the
// entry block in both cases.
static LLVMValueRef bind_range_var(CodeGenerator* codegen, const char* name, Type* type,
                                   LLVMTypeRef llvm_type, LLVMBasicBlockRef preheader) {
    if (!name) { return NULL; }
    LLVMValueRef slot = codegen_loop_var_needs_new_slot(codegen, name)
        ? codegen_alloc_local(codegen, llvm_type, name)
        : alloc_in_preheader(codegen, name, llvm_type, preheader);
    ValueInfo* var = value_info_new(name, slot, type);
    var->is_lvalue = 1;
    var->is_initialized = 1;
    vscope_add(codegen, var);
    return slot;
}

// ---- The header variables of `for i := 0; i < n; i++` ----
//
// Each iteration has its own variables (Go 1.22). They start with the values that
// the variables of the iteration before had in front of the post statement, and
// the post statement works on the new ones. A stack slot can serve every
// iteration, because codegen_alloc_local uses one only when no address outlives
// an iteration. A slot on the heap must be new each time, unless it is there
// only because the function has a `go` statement:
//
//   cond:  slot = phi [first slot, init] [next slot, post]
//   post:  next slot = allocate; *next slot = *slot; <post statement>
//
// The variables are the entries [first, end) of the value table.
static bool needs_new_slot(const CodeGenerator* codegen, const ValueInfo* var) {
    return var->is_lvalue && !LLVMIsAAllocaInst(var->llvm_value) &&
           codegen_loop_var_needs_new_slot(codegen, var->name);
}

static void loop_slots_enter_iteration(CodeGenerator* codegen, size_t first, size_t end,
                                       LLVMBasicBlockRef init_end) {
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        LLVMValueRef phi = LLVMBuildPhi(codegen->builder, LLVMTypeOf(var->llvm_value), var->name);
        LLVMAddIncoming(phi, &var->llvm_value, &init_end, 1);
        var->llvm_value = phi;
    }
}

static void loop_slots_copy_for_next(CodeGenerator* codegen, size_t first, size_t end) {
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        LLVMTypeRef type = codegen_type_to_llvm(codegen, var->goo_type);
        LLVMValueRef value = LLVMBuildLoad2(codegen->builder, type, var->llvm_value, var->name);
        var->llvm_value = codegen_emit_alloc(codegen, LLVMSizeOf(type), ALLOC_KIND_DEFAULT, NULL);
        LLVMBuildStore(codegen->builder, value, var->llvm_value);
    }
}

// The phis are the first instructions of `cond`, in the order of the table.
static void loop_slots_close_iteration(CodeGenerator* codegen, size_t first, size_t end,
                                       LLVMBasicBlockRef cond) {
    LLVMBasicBlockRef post_end = LLVMGetInsertBlock(codegen->builder);
    LLVMValueRef phi = LLVMGetFirstInstruction(cond);
    for (size_t i = first; i < end; i++) {
        ValueInfo* var = codegen->value_table[i];
        if (!needs_new_slot(codegen, var)) { continue; }
        GOO_ASSERT(phi != NULL && LLVMIsAPHINode(phi) != NULL);
        LLVMAddIncoming(phi, &var->llvm_value, &post_end, 1);
        phi = LLVMGetNextInstruction(phi);
    }
}
#endif

// Range-over-map codegen: cursor-based walk of the runtime's linked-list
// map via goo_map_iter_next_sv (include/runtime.h). Mirrors the
// slice/array/string range skeleton in codegen_generate_for_stmt below
// (cond/body/post/exit blocks, break/continue wiring, mirrored
// type-checker scope) but cannot share its body: that skeleton indexes a
// {ptr,len} aggregate (extractvalue + GEP), while a map is a bare
// GooMapSV* pointer (see type_mapping.c's TYPE_MAP case) whose entries are
// visited by calling the iterator, not by indexing.
//
// `map_ptr` is the already-evaluated (and auto-loaded, if the range
// expression was an lvalue) GooMapSV* value; `map_type` is its Goo Type
// (TYPE_MAP), carrying key_type/value_type. Returns 0 and leaves an error
// on codegen->diagnostics via codegen_error on failure (matching the
// slice/array/string arm's convention), else the body's success flag.
static int codegen_generate_map_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                            ForStmtNode* for_stmt, ASTNode* stmt,
                                            LLVMValueRef map_ptr, Type* map_type) {
    Type* key_type = map_type->data.map.key_type;
    Type* value_type = map_type->data.map.value_type;
    if (!value_type) {
        codegen_error(codegen, stmt->pos, "range over map: missing value type");
        return 0;
    }
    if (!key_type) {
        codegen_error(codegen, stmt->pos, "range over map: missing key type");
        return 0;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);

    // Declare the runtime externs this loop calls, if not already present
    // in the module — same fallback-declare pattern codegen_alloc_local
    // uses for goo_alloc (function_codegen.c): avoids adding these to
    // runtime_functions.def's central table, which is out of scope for
    // this change.
    LLVMValueRef init_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_init_sv");
    if (!init_fn) {
        LLVMTypeRef init_params[] = { ptr_type };
        LLVMTypeRef init_fn_type = LLVMFunctionType(ptr_type, init_params, 1, 0);
        init_fn = LLVMAddFunction(codegen->module, "goo_map_iter_init_sv", init_fn_type);
    }
    // int goo_map_iter_next_sv(GooMapEntrySV** cursor, int64_t* key_out,
    // int64_t* val_out) — both out-params are now i64 slots (Task 1's ABI
    // change); the key slot is unpacked to the declared key type via
    // codegen_map_slot_to_key below, same as the value slot always was.
    LLVMValueRef iter_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_next_sv");
    if (!iter_fn) {
        LLVMTypeRef pp_type = LLVMPointerType(ptr_type, 0);
        LLVMTypeRef i64p = LLVMPointerType(i64, 0);
        LLVMTypeRef iter_params[] = { pp_type, i64p, i64p };
        LLVMTypeRef iter_fn_type = LLVMFunctionType(i32, iter_params, 3, 0);
        iter_fn = LLVMAddFunction(codegen->module, "goo_map_iter_next_sv", iter_fn_type);
    }

    // Cursor slot: GooMapEntrySV* (opaque — entry layout stays private to
    // runtime.c). Initialized via goo_map_iter_init_sv rather than a
    // GEP+load of GooMapSV's head field: the runtime call is NULL-safe, so
    // ranging over a nil map (`var m map[string]int`, Go's zero value)
    // yields a NULL cursor ⇒ zero iterations instead of faulting on the
    // head load — and codegen carries no mirror of GooMapSV's layout.
    LLVMValueRef init_args[1] = { map_ptr };
    LLVMValueRef head_val = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(init_fn),
                                           init_fn, init_args, 1, "map_head");

    LLVMValueRef cursor_alloca = codegen_alloc_local(codegen, ptr_type, "range_mcursor");
    LLVMBuildStore(codegen->builder, head_val, cursor_alloca);

    // Out-param scratch for the iterator call, reused every iteration. Both
    // are raw i64 slots now — key_slot_alloca held a char* pre-Task-2 when
    // only string keys existed; codegen_map_slot_to_key unpacks it to K.
    LLVMValueRef key_slot_alloca = codegen_alloc_local(codegen, i64, "range_mkey_slot");
    LLVMValueRef val_slot_alloca = codegen_alloc_local(codegen, i64, "range_mval_slot");

    LLVMTypeRef val_llvm = codegen_type_to_llvm(codegen, value_type);
    LLVMTypeRef key_llvm = codegen_type_to_llvm(codegen, key_type);
    if (!val_llvm || !key_llvm) {
        codegen_error(codegen, stmt->pos, "range over map: unresolvable key/value type");
        return 0;
    }

    // Mirror loop vars to type-checker scope (parallels the slice/array/
    // string arm below).
    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* kvar = variable_new(for_stmt->key_name, key_type, stmt->pos);
        if (kvar) { kvar->is_initialized = 1; scope_add_variable(checker->current_scope, kvar); }
    }
    if (for_stmt->value_name) {
        Variable* vvar = variable_new(for_stmt->value_name, value_type, stmt->pos);
        if (vvar) { vvar->is_initialized = 1; scope_add_variable(checker->current_scope, vvar); }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "maprange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "maprange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "maprange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "maprange.exit");
    // Exhaustion ends the iterator here. break/return/goto end it themselves
    // before they branch (codegen_emit_map_iter_ends), and break lands on
    // rexit, so ending in rexit would end the iterator twice.
    LLVMBasicBlockRef rend = codegen_create_block(codegen, "maprange.end");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);

    // cond: goo_map_iter_next_sv(&cursor, &key_slot, &val_slot) != 0. The
    // call itself advances the cursor and fills the out-slots — there is no
    // separate "advance" step in the post block (see below).
    codegen_set_insert_point(codegen, rcond);
    LLVMValueRef iter_args[3] = { cursor_alloca, key_slot_alloca, val_slot_alloca };
    LLVMValueRef has_next = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(iter_fn),
                                           iter_fn, iter_args, 3, "map_has_next");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, LLVMIntNE, has_next,
                                        LLVMConstInt(i32, 0, 0), "maprange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rend);

    // body: bind key (unpack the i64 slot to the declared key type via
    // codegen_map_slot_to_key — string keys rebuild the goo string aggregate
    // via goo_string_new, same copy-semantics as before this change; inline
    // keys just cast back) and value (cast the int64 slot to the declared V,
    // same convention as m[k] reads), then run the loop body.
    codegen_set_insert_point(codegen, rbody);
    LLVMValueRef key_alloca = bind_range_var(codegen, for_stmt->key_name, key_type, key_llvm, preheader);
    LLVMValueRef val_alloca = bind_range_var(codegen, for_stmt->value_name, value_type, val_llvm, preheader);
    if (key_alloca) {
        LLVMValueRef kslot = LLVMBuildLoad2(codegen->builder, i64, key_slot_alloca, "map_kslot");
        LLVMValueRef kval = codegen_map_slot_to_key(codegen, kslot, key_type);
        LLVMBuildStore(codegen->builder, kval, key_alloca);
    }
    if (val_alloca) {
        LLVMValueRef slot = LLVMBuildLoad2(codegen->builder, i64, val_slot_alloca, "map_vslot");
        LLVMValueRef v = codegen_map_slot_to_value(codegen, slot, value_type);
        LLVMBuildStore(codegen->builder, v, val_alloca);
    }

    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    codegen->cfctx.loop_map_ptr[codegen->cfctx.loop_depth - 1] = map_ptr;
    codegen->cfctx.loop_map_body[codegen->cfctx.loop_depth - 1] = for_stmt->body;
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
        LLVMBuildBr(codegen->builder, rpost);

    // post: nothing to advance — goo_map_iter_next_sv already advanced the
    // cursor in place during the cond call. Just loop back.
    codegen_set_insert_point(codegen, rpost);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rend);
    {
        LLVMTypeRef end_ty = LLVMFunctionType(LLVMVoidTypeInContext(ctx), &ptr_type, 1, 0);
        LLVMValueRef end_fn = LLVMGetNamedFunction(codegen->module, "goo_map_iter_end_sv");
        if (!end_fn) { end_fn = LLVMAddFunction(codegen->module, "goo_map_iter_end_sv", end_ty); }
        LLVMBuildCall2(codegen->builder, end_ty, end_fn, &map_ptr, 1, "");
        LLVMBuildBr(codegen->builder, rexit);
    }

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}

// Range-over-channel codegen (P3.2): repeatedly calls goo_chan_recv; a 0
// status (closed+drained — P3.1's zero-value contract memsets the
// out-buffer on that terminal call, so the loop never sees stack garbage)
// is the loop-exit condition, mirroring how Go's compiler lowers `for v :=
// range ch`. Diverges from the slice/array/string skeleton for the same
// reason maps do (see codegen_generate_map_range_loop just above): a
// channel lowers to a bare opaque pointer (type_mapping.c TYPE_CHANNEL),
// not a {ptr,len} aggregate, and there is no length to index against —
// trying a receive and checking its status IS the only way to know the
// loop is done.
//
// Grammar quirk: the single-var form `for v := range ch` parses `v` into
// ForStmtNode.key_name (the slice/array/string index slot — the grammar
// predates channel range and has no dedicated production for it). There is
// no index for a channel, so key_name is reinterpreted here as the
// received element. The two-variable form is rejected in the type checker
// before codegen ever runs (type_check_for_stmt's TYPE_CHANNEL arm), so
// value_name is always NULL by the time this function is reached.
//
// `chan_ptr` is the already-evaluated (and auto-loaded, if the range
// expression was an lvalue) channel pointer; `chan_type` is its Goo Type
// (TYPE_CHANNEL), carrying element_type. Returns 0 and leaves an error on
// codegen->diagnostics via codegen_error on failure, else the body's
// success flag — same convention as the map/slice/array/string arms.
static int codegen_generate_channel_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                                ForStmtNode* for_stmt, const ASTNode* stmt,
                                                LLVMValueRef chan_ptr, Type* chan_type) {
    Type* elem_type = chan_type->data.channel.element_type;
    if (!elem_type) {
        codegen_error(codegen, stmt->pos, "range over channel: missing element type");
        return 0;
    }

    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef elem_llvm = codegen_type_to_llvm(codegen, elem_type);
    if (!elem_llvm) {
        codegen_error(codegen, stmt->pos, "range over channel: unresolvable element type");
        return 0;
    }

    // Declare-if-needed, matching function_codegen.c's comma-ok receive
    // (~:2000-2005) — the pattern this brief points at. Each of the three
    // goo_chan_recv call sites (single-value receive in lowlevel_codegen.c,
    // comma-ok in function_codegen.c, this loop) declares independently
    // rather than sharing a central table, same trade-off
    // codegen_generate_map_range_loop makes for goo_map_iter_next_sv above.
    LLVMTypeRef recv_param_types[] = { void_ptr_type, void_ptr_type };
    LLVMTypeRef recv_func_type = LLVMFunctionType(i32, recv_param_types, 2, 0);
    LLVMValueRef recv_func = LLVMGetNamedFunction(codegen->module, "goo_chan_recv");
    if (!recv_func) {
        recv_func = LLVMAddFunction(codegen->module, "goo_chan_recv", recv_func_type);
    }

    // Mirror the loop var to type-checker scope (parallels the map/slice/
    // array/string arms).
    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* vvar = variable_new(for_stmt->key_name, elem_type, stmt->pos);
        if (vvar) { vvar->is_initialized = 1; scope_add_variable(checker->current_scope, vvar); }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "chanrange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "chanrange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "chanrange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "chanrange.exit");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);

    // cond: goo_chan_recv(ch, &elem_slot) — blocks while the channel is open
    // and empty (correct Go semantics; the deadlock detector handles a
    // producer that never sends/closes), returns 1 with the received value
    // in elem_slot, or 0 (closed+drained, elem_slot zeroed by the runtime's
    // P3.1 contract) which is the loop-exit condition.
    codegen_set_insert_point(codegen, rcond);
    // goo_chan_recv writes the element into its slot, so the slot exists before
    // the receive. A slot on the heap is thus made one time more than the body runs.
    LLVMValueRef elem_alloca =
        for_stmt->key_name ? bind_range_var(codegen, for_stmt->key_name, elem_type, elem_llvm, preheader)
                           : codegen_alloc_local(codegen, elem_llvm, "range_cv");
    LLVMValueRef elem_ptr = LLVMBuildBitCast(codegen->builder, elem_alloca, void_ptr_type, "chanrange_elem_ptr");
    LLVMValueRef recv_args[2] = { chan_ptr, elem_ptr };
    LLVMValueRef status = LLVMBuildCall2(codegen->builder, recv_func_type, recv_func,
                                         recv_args, 2, "chanrange_status");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, LLVMIntNE, status,
                                        LLVMConstInt(i32, 0, 0), "chanrange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rexit);

    // body: elem_alloca already holds the received value (loaded by
    // goo_chan_recv itself, out-parameter style) — just run the loop body.
    codegen_set_insert_point(codegen, rbody);
    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder)))
        LLVMBuildBr(codegen->builder, rpost);

    // post: nothing to advance — the next cond-block recv call does the
    // work (parallels the map arm's cursor-advances-in-the-cond-call note).
    codegen_set_insert_point(codegen, rpost);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}

static int codegen_generate_for_stmt_impl(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt);

// A for statement opens its own scope in Go: the init clause, the range
// key/value and the loop variables are visible only inside the loop. The
// value table is a flat stack, so without this mark/truncate the loop's
// binding stayed on the table after the loop and a later read of an outer
// variable of the same name found the loop's slot (`i := 5; for i := range s
// {}; print(i)` read the loop index).
int codegen_generate_for_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    return codegen_generate_for_stmt_impl(codegen, checker, stmt);
#else
    size_t pre_for_vt_size = vscope_enter(codegen);
    // The checker scope needs the same boundary. A three-clause init
    // (`for f := 0; ...`) lands in checker->current_scope through the
    // ordinary declaration path, so without this scope the header variable
    // outlived the loop: a later `f :=` in the enclosing block was refused,
    // and a re-checked call `f()` resolved to the header variable. The pop
    // sits after the impl call, so every exit path of the impl, the error
    // path included, passes through it.
    const Scope* for_parent_scope = checker->current_scope;
    scope_push(checker);
    int ok = codegen_generate_for_stmt_impl(codegen, checker, stmt);
    scope_pop(checker);
    GOO_ASSERT(checker->current_scope == for_parent_scope);
    // The loop only adds bindings, so the table never ends below the mark.
    GOO_ASSERT(codegen->value_table_size >= pre_for_vt_size);
    vscope_exit(codegen, pre_for_vt_size);
    return ok;
#endif
}

// Range over an integer (Go 1.22): `for i := range n`, `for range n`.
// `n_val` is the already-evaluated (and auto-loaded) count; its type is the
// key's type, so a `uint8` count gives a `uint8` key and an untyped constant
// gives `int`. The count is evaluated once, before the loop, and a count
// <= 0 runs zero times (signed compare for a signed type, unsigned for an
// unsigned one). A hidden counter drives the loop and the key variable is
// refreshed from it on each iteration, so a write to `i` in the body cannot
// change the number of iterations (Go 1.22 per-iteration variable).
static int codegen_generate_int_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                           ForStmtNode* for_stmt, const ASTNode* stmt,
                                           LLVMValueRef n_val, Type* int_type) {
    GOO_ASSERT(int_type != NULL && type_is_integer(int_type));
    LLVMTypeRef it = codegen_type_to_llvm(codegen, int_type);
    if (!it) {
        codegen_error(codegen, stmt->pos, "range over integer: unresolvable type");
        return 0;
    }
    int is_signed = type_is_signed(int_type);

    LLVMValueRef counter = codegen_alloc_local(codegen, it, "range_n");
    LLVMBuildStore(codegen->builder, LLVMConstInt(it, 0, 0), counter);

    scope_push(checker);
    if (for_stmt->key_name) {
        Variable* kv = variable_new(for_stmt->key_name, int_type, stmt->pos);
        if (kv) {
            kv->is_initialized = 1;
            scope_add_variable(checker->current_scope, kv);
        }
    }

    LLVMBasicBlockRef rcond = codegen_create_block(codegen, "intrange.cond");
    LLVMBasicBlockRef rbody = codegen_create_block(codegen, "intrange.body");
    LLVMBasicBlockRef rpost = codegen_create_block(codegen, "intrange.post");
    LLVMBasicBlockRef rexit = codegen_create_block(codegen, "intrange.exit");

    LLVMBasicBlockRef preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, rcond);
    codegen_set_insert_point(codegen, rcond);
    LLVMValueRef i_cur = LLVMBuildLoad2(codegen->builder, it, counter, "i");
    LLVMValueRef cond_v = LLVMBuildICmp(codegen->builder, is_signed ? LLVMIntSLT : LLVMIntULT,
                                        i_cur, n_val, "intrange_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, rbody, rexit);

    codegen_set_insert_point(codegen, rbody);
    LLVMValueRef key_slot = bind_range_var(codegen, for_stmt->key_name, int_type, it, preheader);
    if (key_slot) {
        LLVMBuildStore(codegen->builder, i_cur, key_slot);
    }
    if (!cfctx_push_loop(&codegen->cfctx, rexit, rpost)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (for_stmt->body) {
        body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    // Fall-through iteration end, before cfctx_pop (see the slice range).
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, rpost);
    }

    codegen_set_insert_point(codegen, rpost);
    LLVMValueRef i_now = LLVMBuildLoad2(codegen->builder, it, counter, "i_inc");
    LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_now, LLVMConstInt(it, 1, 0), "i_next");
    LLVMBuildStore(codegen->builder, i_next, counter);
    LLVMBuildBr(codegen->builder, rcond);

    codegen_set_insert_point(codegen, rexit);
    scope_pop(checker);
    return body_ok;
}

#if LLVM_AVAILABLE
// ---- `for k[, v] := range seq` over a slice, an array or a string ----

// What the loop reads.
typedef struct {
    LLVMValueRef data;     // the address of element 0 (of the array, or of its copy)
    LLVMValueRef len;      // i64
    Type* elem_type;       // NULL when the range type gives none
    LLVMTypeRef llvm_elem; // NULL when elem_type has no LLVM type
    bool is_string;
} RangeSeq;

// The slots and blocks of the loop.
typedef struct {
    LLVMValueRef counter; // hidden i64 index; for a string, the byte offset
    LLVMValueRef width;   // string only: the byte width of the current rune
    LLVMValueRef rune;    // string only: the decoded rune
    LLVMBasicBlockRef preheader;
    LLVMBasicBlockRef cond;
    LLVMBasicBlockRef body;
    LLVMBasicBlockRef post;
    LLVMBasicBlockRef exit;
} RangeLoop;

// Pointer to array: `raw` is the (auto-loaded) pointer. It is used
// as the array's own address, so nothing is copied and a write in
// the body is visible to later iterations. The loop then runs
// as the array case. Returns the array type, or NULL for another range type.
static Type* range_through_pointer(CodeGenerator* codegen, const ForStmtNode* for_stmt,
                                   const Type* range_type, LLVMValueRef raw) {
    if (!range_type || range_type->kind != TYPE_POINTER ||
        !range_type->data.pointer.pointee_type ||
        range_type->data.pointer.pointee_type->kind != TYPE_ARRAY) {
        return NULL;
    }
    Type* ptr_arr = range_type->data.pointer.pointee_type;
    // A nil pointer ranges len times with the key only, but reading
    // a value through it panics (Go). An empty array reads nothing.
    if (for_stmt->value_name && ptr_arr->data.array.length > 0U) {
        codegen_emit_nil_check(codegen, raw, for_stmt->range_expr);
    }
    return ptr_arr;
}

// Arrays are a raw [N x T] aggregate — the iteration count is
// the STATIC length (never read from the value), and the "data
// pointer" is the array's own address, not an extracted field.
// `ptr_arr` is the array type when `raw` is a pointer to an array, else NULL.
static void array_range_seq(CodeGenerator* codegen, const ForStmtNode* for_stmt,
                            const ValueInfo* range_val, Type* ptr_arr, LLVMValueRef raw,
                            RangeSeq* seq) {
    Type* arr_type = ptr_arr ? ptr_arr : range_val->goo_type;
    seq->elem_type = arr_type->data.array.element_type;
    seq->llvm_elem = seq->elem_type ? codegen_type_to_llvm(codegen, seq->elem_type) : NULL;
    seq->len = LLVMConstInt(LLVMInt64TypeInContext(codegen->context),
                            (unsigned long long)arr_type->data.array.length, 0);
    if (ptr_arr || (range_val->is_lvalue && !for_stmt->value_name)) {
        // `raw` is the address of the array. With no value variable
        // the loop reads no element, so it needs no copy.
        seq->data = raw;
        return;
    }
    // The loop reads from its own array. Go ranges over a copy, so
    // a store in the body does not change the values that it reads.
    // An rvalue (`[3]int{...}`) has no address until it is here.
    LLVMTypeRef arr_llvm = codegen_type_to_llvm(codegen, arr_type);
    seq->data = codegen_create_entry_alloca(codegen, arr_llvm, "range_arr_tmp");
    if (range_val->is_lvalue) {
        LLVMBuildMemCpy(codegen->builder, seq->data, 1, raw, 1, LLVMSizeOf(arr_llvm));
    } else {
        LLVMBuildStore(codegen->builder, raw, seq->data);
    }
}

// Extract data pointer (field 0) and length (field 1) — both
// slices and strings share this layout.
static void slice_range_seq(CodeGenerator* codegen, const TypeChecker* checker,
                            const Type* range_type, LLVMValueRef raw, RangeSeq* seq) {
    seq->data = LLVMBuildExtractValue(codegen->builder, raw, 0, "range_data");
    seq->len = LLVMBuildExtractValue(codegen->builder, raw, 1, "range_len");

    if (range_type && range_type->kind == TYPE_SLICE) {
        seq->elem_type = range_type->data.slice.element_type;
        seq->llvm_elem = seq->elem_type ? codegen_type_to_llvm(codegen, seq->elem_type) : NULL;
    } else if (seq->is_string) {
        seq->elem_type = type_checker_get_builtin(checker, TYPE_INT32);
        seq->llvm_elem = LLVMInt32TypeInContext(codegen->context);
    }
}

// The counter of the loop, and for a string the two slots of the decoder.
static void alloc_range_slots(CodeGenerator* codegen, const TypeChecker* checker, bool is_string,
                              RangeLoop* loop) {
    // The key is Go's `int` (64-bit): i64, matching TYPE_INT64 in the
    // checker. The rune value and its width stay i32.
    LLVMTypeRef i32 = LLVMInt32TypeInContext(codegen->context);
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    // Invariant: the i64 key slot must match the checker's `int`.
    GOO_ASSERT(type_checker_get_builtin(checker, TYPE_INT64) != NULL);
    // A hidden counter drives the loop. The key variable is a separate
    // slot, refreshed from the counter at each iteration start, so a
    // write to the key in the body cannot change the iteration count
    // (Go 1.22 per-iteration variable). For a string, the counter is the
    // byte offset and the key is the offset of the current rune.
    loop->counter = codegen_alloc_local(codegen, i64t, "range_i");
    LLVMBuildStore(codegen->builder, LLVMConstInt(i64t, 0, 0), loop->counter);

    // Rune-aware string range (Go semantics): each iteration decodes the
    // UTF-8 rune at the current byte index and advances by its byte width,
    // NOT by 1. `width` carries the width from the body to the post
    // (increment) block; `rune` receives the decoded rune. Both are
    // needed even when the value var is unused (`for i := range s`) because
    // the byte-index advance still depends on the rune width.
    if (is_string) {
        loop->width = codegen_alloc_local(codegen, i32, "range_w");
        loop->rune = codegen_alloc_local(codegen, i32, "range_rune");
    }
}

// Mirror loop vars to type-checker scope.
static void declare_range_vars(TypeChecker* checker, const ForStmtNode* for_stmt,
                               Type* elem_type, Position pos) {
    if (for_stmt->key_name) {
        Variable* kv = variable_new(for_stmt->key_name,
                                    type_checker_get_builtin(checker, TYPE_INT64), pos);
        if (kv) {
            kv->is_initialized = 1;
            scope_add_variable(checker->current_scope, kv);
        }
    }
    if (for_stmt->value_name && elem_type) {
        Variable* vv = variable_new(for_stmt->value_name, elem_type, pos);
        if (vv) {
            vv->is_initialized = 1;
            scope_add_variable(checker->current_scope, vv);
        }
    }
}

// Makes the blocks, enters the condition block and emits `i < len`.
// Returns the loaded index and leaves the builder in the body block.
static LLVMValueRef open_range_loop(CodeGenerator* codegen, LLVMValueRef len64, RangeLoop* loop) {
    loop->cond = codegen_create_block(codegen, "range.cond");
    loop->body = codegen_create_block(codegen, "range.body");
    // Dedicated increment block so `continue` re-runs the index bump before
    // re-testing the condition (branching straight to cond would skip the
    // increment and loop forever).
    loop->post = codegen_create_block(codegen, "range.post");
    loop->exit = codegen_create_block(codegen, "range.exit");

    loop->preheader = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, loop->cond);
    // cond: i < len  (compare in i64 to match len)
    codegen_set_insert_point(codegen, loop->cond);
    LLVMValueRef i_loaded = LLVMBuildLoad2(
        codegen->builder, LLVMInt64TypeInContext(codegen->context), loop->counter, "i");
    LLVMValueRef cond_v =
        LLVMBuildICmp(codegen->builder, LLVMIntSLT, i_loaded, len64, "range_cond");
    LLVMBuildCondBr(codegen->builder, cond_v, loop->body, loop->exit);
    codegen_set_insert_point(codegen, loop->body);
    return i_loaded;
}

// Rune-aware (Go): decode the UTF-8 rune at data[i]. Always run
// (even with no value var) because the post block advances i by the
// returned byte width. width -> loop->width; rune -> value var.
static bool decode_range_rune(CodeGenerator* codegen, const RangeSeq* seq, const RangeLoop* loop,
                              LLVMValueRef i, LLVMValueRef val_alloca, Position pos) {
    LLVMValueRef dec = LLVMGetNamedFunction(codegen->module, "goo_utf8_decode");
    if (!dec) {
        codegen_error(codegen, pos, "goo_utf8_decode missing");
        return false;
    }
    LLVMValueRef args[4] = { seq->data, seq->len, i, loop->rune };
    LLVMValueRef width = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(dec), dec, args,
                                        4, "rune_w");
    LLVMBuildStore(codegen->builder, width, loop->width);
    if (val_alloca) {
        LLVMValueRef r = LLVMBuildLoad2(
            codegen->builder, LLVMInt32TypeInContext(codegen->context), loop->rune, "rune");
        LLVMBuildStore(codegen->builder, r, val_alloca);
    }
    return true;
}

// The start of an iteration: makes the key and value variables and fills them.
static bool bind_range_iteration(CodeGenerator* codegen, const TypeChecker* checker,
                                 const ASTNode* stmt, const RangeSeq* seq, const RangeLoop* loop,
                                 LLVMValueRef i_loaded) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    LLVMValueRef key_slot = bind_range_var(
        codegen, for_stmt->key_name, type_checker_get_builtin(checker, TYPE_INT64),
        LLVMInt64TypeInContext(codegen->context), loop->preheader);
    GOO_ASSERT(loop->counter != NULL &&
               (for_stmt->key_name == NULL || key_slot != loop->counter));
    LLVMValueRef val_alloca = NULL;
    if (seq->llvm_elem && seq->elem_type) {
        val_alloca = bind_range_var(codegen, for_stmt->value_name, seq->elem_type, seq->llvm_elem,
                                    loop->preheader);
    }
    if (seq->is_string) {
        if (!decode_range_rune(codegen, seq, loop, i_loaded, val_alloca, stmt->pos)) {
            return false;
        }
    } else if (val_alloca && seq->llvm_elem) {
        // Slice/array: load the element directly.
        LLVMValueRef indices[] = { i_loaded };
        LLVMValueRef elem_ptr = LLVMBuildGEP2(codegen->builder, seq->llvm_elem, seq->data,
                                              indices, 1, "elem_ptr");
        LLVMValueRef elem_val =
            LLVMBuildLoad2(codegen->builder, seq->llvm_elem, elem_ptr, "elem");
        LLVMBuildStore(codegen->builder, elem_val, val_alloca);
    }
    if (key_slot) {
        LLVMBuildStore(codegen->builder, i_loaded, key_slot);
    }
    return true;
}

// The body in its loop context. Returns false when the context cannot be
// pushed; `body_ok` is the success of the body.
static bool range_loop_body(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                            const RangeLoop* loop, int* body_ok) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // break exits to loop->exit; continue jumps to loop->post (the increment block).
    if (!cfctx_push_loop(&codegen->cfctx, loop->exit, loop->post)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        return false;
    }
    if (for_stmt->body) {
        *body_ok = codegen_generate_statement(codegen, checker, for_stmt->body);
    }
    // THE FALL-THROUGH ITERATION END, and the path that does nearly all the
    // reclaiming: break/continue are the exceptions, this is the rule.
    // BEFORE cfctx_pop, because cfctx.loop_depth is what names this loop.
    // Skipped on a terminated block, which a `return`-last body leaves.
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    // Only branch to the post block if the body didn't already terminate
    // (e.g. a bare `return` as the loop body's last statement) — otherwise
    // we'd emit a second terminator and produce invalid IR.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, loop->post);
    }
    return true;
}

// post: advance the byte index. A string range advances by the decoded
// rune's byte WIDTH (Go semantics); slices/arrays advance by 1.
static void advance_range_loop(CodeGenerator* codegen, bool is_string, const RangeLoop* loop) {
    LLVMTypeRef i64t = LLVMInt64TypeInContext(codegen->context);
    codegen_set_insert_point(codegen, loop->post);
    LLVMValueRef i_now = LLVMBuildLoad2(codegen->builder, i64t, loop->counter, "i_inc");
    LLVMValueRef step = LLVMConstInt(i64t, 1, 0);
    if (is_string) {
        LLVMValueRef w32 = LLVMBuildLoad2(
            codegen->builder, LLVMInt32TypeInContext(codegen->context), loop->width, "range_step");
        step = LLVMBuildSExt(codegen->builder, w32, i64t, "range_step64");
    }
    LLVMValueRef i_next = LLVMBuildAdd(codegen->builder, i_now, step, "i_next");
    LLVMBuildStore(codegen->builder, i_next, loop->counter);
    LLVMBuildBr(codegen->builder, loop->cond);
}

// The indexed loop over `seq`, with its own type-checker scope.
static int codegen_generate_indexed_range_loop(CodeGenerator* codegen, TypeChecker* checker,
                                               const ASTNode* stmt, const RangeSeq* seq) {
    RangeLoop loop = {0};
    alloc_range_slots(codegen, checker, seq->is_string, &loop);

    scope_push(checker);
    declare_range_vars(checker, (const ForStmtNode*)stmt, seq->elem_type, stmt->pos);

    LLVMValueRef i_loaded = open_range_loop(codegen, seq->len, &loop);
    if (!bind_range_iteration(codegen, checker, stmt, seq, &loop, i_loaded)) {
        scope_pop(checker);
        return 0;
    }
    int body_ok = 1;
    if (!range_loop_body(codegen, checker, stmt, &loop, &body_ok)) {
        scope_pop(checker);
        return 0;
    }
    advance_range_loop(codegen, seq->is_string, &loop);

    codegen_set_insert_point(codegen, loop.exit);
    scope_pop(checker);
    return body_ok;
}

// The value of the range expression.
static LLVMValueRef load_range_operand(CodeGenerator* codegen, const ValueInfo* range_val) {
    // Auto-load if lvalue — EXCEPT for TYPE_ARRAY. An array lowers to a
    // raw LLVM [N x T] value, not a {ptr,len} struct like slices/strings,
    // so loading it here would discard the address we need for the GEP
    // and load the (possibly large) aggregate for nothing; the
    // TYPE_ARRAY branch reads range_val->llvm_value directly instead.
    LLVMValueRef raw = range_val->llvm_value;
    if (range_val->is_lvalue && range_val->goo_type && range_val->goo_type->kind != TYPE_ARRAY) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, range_val->goo_type);
        if (lt) {
            raw = LLVMBuildLoad2(codegen->builder, lt, raw, "range_load");
        }
    }
    return raw;
}

// Selects the loop for the type of the range expression.
static int range_over_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt,
                            const ValueInfo* range_val, LLVMValueRef raw) {
    ForStmtNode* for_stmt = (ForStmtNode*)stmt;
    const Type* range_type = range_val->goo_type;

    // Map range diverges immediately: `raw` here is a bare GooMapSV*
    // pointer (see type_mapping.c TYPE_MAP), not the {ptr,len}
    // aggregate the extractvalue calls of slice_range_seq assume, so it
    // gets its own loop skeleton rather than falling through.
    if (range_type && range_type->kind == TYPE_MAP) {
        return codegen_generate_map_range_loop(codegen, checker, for_stmt, stmt, raw,
                                               range_val->goo_type);
    }
    // Channel range diverges immediately too — `raw` here is the
    // channel's opaque pointer (already auto-loaded, same as the
    // map case), not a {ptr,len} aggregate.
    if (range_type && range_type->kind == TYPE_CHANNEL) {
        return codegen_generate_channel_range_loop(codegen, checker, for_stmt, stmt, raw,
                                                   range_val->goo_type);
    }
    // Integer range diverges too: no data pointer or length to extract.
    if (range_type && type_is_integer(range_type)) {
        return codegen_generate_int_range_loop(codegen, checker, for_stmt, stmt, raw,
                                               range_val->goo_type);
    }

    Type* ptr_arr = range_through_pointer(codegen, for_stmt, range_type, raw);
    // A range over a string reads its bytes and decodes one rune for each
    // iteration (decode_range_rune). Slices/arrays use their element type.
    RangeSeq seq = {0};
    seq.is_string = range_type && range_type->kind == TYPE_STRING;
    if (ptr_arr != NULL || (range_type && range_type->kind == TYPE_ARRAY)) {
        array_range_seq(codegen, for_stmt, range_val, ptr_arr, raw, &seq);
    } else {
        slice_range_seq(codegen, checker, range_type, raw, &seq);
    }
    return codegen_generate_indexed_range_loop(codegen, checker, stmt, &seq);
}

// For-range: desugar `for k[, v] := range expr { ... }` to an
// indexed loop. Evaluate the range expression once, get its
// length, then loop k from 0..len. If value_name is set, load
// the element via the slice's underlying pointer + GEP.
static int codegen_generate_range_stmt(CodeGenerator* codegen, TypeChecker* checker,
                                       ASTNode* stmt) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // Evaluate range expression once. An array stays in place here; only a
    // loop with a value variable copies it (array_range_seq).
    ValueInfo* range_val =
        codegen_generate_operand_in_place(codegen, checker, for_stmt->range_expr);
    if (!range_val) {
        return 0;
    }
    LLVMValueRef raw = load_range_operand(codegen, range_val);
    int ok = range_over_value(codegen, checker, stmt, range_val, raw);
    value_info_free(range_val);
    return ok;
}

// ---- The three-clause loop, `for init; cond; post` ----

// Ends the condition block.
static bool branch_on_loop_condition(CodeGenerator* codegen, TypeChecker* checker,
                                     ASTNode* condition_expr, LLVMBasicBlockRef body_block,
                                     LLVMBasicBlockRef exit_block) {
    if (!condition_expr) {
        // Infinite loop
        LLVMBuildBr(codegen->builder, body_block);
        return true;
    }
    ValueInfo* condition = codegen_generate_expression(codegen, checker, condition_expr);
    if (!condition) {
        return false;
    }
    // Auto-load lvalue conditions (bare field selectors) — same as the if path.
    LLVMValueRef cond_val = condition->llvm_value;
    if (condition->is_lvalue && condition->goo_type) {
        LLVMTypeRef ct = codegen_type_to_llvm(codegen, condition->goo_type);
        if (ct) {
            cond_val = LLVMBuildLoad2(codegen->builder, ct, cond_val, "cond_load");
        }
    }
    LLVMBuildCondBr(codegen->builder, cond_val, body_block, exit_block);
    value_info_free(condition);
    return true;
}

// Push the loop context so break/continue inside the body resolve to this
// loop's exit (break) and post/increment (continue) blocks. continue targets
// post_block so the increment runs before the condition is re-tested.
static bool three_clause_body(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                              LLVMBasicBlockRef exit_block, LLVMBasicBlockRef post_block) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    if (!cfctx_push_loop(&codegen->cfctx, exit_block, post_block)) {
        codegen_error(codegen, stmt->pos, "loop nesting too deep (max 32)");
        return false;
    }
    if (for_stmt->body) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->body)) {
            cfctx_pop(&codegen->cfctx);
            return false;
        }
    }
    // The fall-through iteration end. See range_loop_body for why this
    // precedes cfctx_pop.
    codegen_emit_loop_scope_releases(codegen, codegen->cfctx.loop_depth);
    cfctx_pop(&codegen->cfctx);
    // Skip the post-block branch if the body already terminated (e.g. a bare
    // `return` last statement) to avoid a second terminator / invalid IR.
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, post_block);
    }
    return true;
}

static int codegen_generate_three_clause_loop(CodeGenerator* codegen, TypeChecker* checker,
                                              const ASTNode* stmt) {
    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    // Create basic blocks
    LLVMBasicBlockRef init_block = codegen_create_block(codegen, "for.init");
    LLVMBasicBlockRef cond_block = codegen_create_block(codegen, "for.cond");
    LLVMBasicBlockRef body_block = codegen_create_block(codegen, "for.body");
    LLVMBasicBlockRef post_block = codegen_create_block(codegen, "for.post");
    LLVMBasicBlockRef exit_block = codegen_create_block(codegen, "for.exit");

    // Jump to init block
    LLVMBuildBr(codegen->builder, init_block);

    // Generate init block
    codegen_set_insert_point(codegen, init_block);
    const size_t first_header_var = codegen->value_table_size;
    if (for_stmt->init) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->init)) {
            return 0;
        }
    }
    const size_t header_var_end = codegen->value_table_size;
    LLVMBasicBlockRef init_end = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, cond_block);

    // Generate condition block
    codegen_set_insert_point(codegen, cond_block);
    loop_slots_enter_iteration(codegen, first_header_var, header_var_end, init_end);
    if (!branch_on_loop_condition(codegen, checker, for_stmt->condition, body_block,
                                  exit_block)) {
        return 0;
    }

    // Generate body block
    codegen_set_insert_point(codegen, body_block);
    if (!three_clause_body(codegen, checker, stmt, exit_block, post_block)) {
        return 0;
    }

    // Generate post block
    codegen_set_insert_point(codegen, post_block);
    loop_slots_copy_for_next(codegen, first_header_var, header_var_end);
    if (for_stmt->post) {
        if (!codegen_generate_statement(codegen, checker, for_stmt->post)) {
            return 0;
        }
    }
    loop_slots_close_iteration(codegen, first_header_var, header_var_end, cond_block);
    LLVMBuildBr(codegen->builder, cond_block);

    // Continue with exit block
    codegen_set_insert_point(codegen, exit_block);

    return 1;
}
#endif

static int codegen_generate_for_stmt_impl(CodeGenerator* codegen, TypeChecker* checker,
                                          ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_FOR_STMT) {
        return 0;
    }

    const ForStmtNode* for_stmt = (const ForStmtNode*)stmt;
    if (for_stmt->range_expr) {
        return codegen_generate_range_stmt(codegen, checker, stmt);
    }
    return codegen_generate_three_clause_loop(codegen, checker, stmt);
#endif
}

#if LLVM_AVAILABLE
// Forward declaration for error return generation
LLVMValueRef codegen_generate_error_return(CodeGenerator* codegen, LLVMValueRef return_value, 
                                         Type* return_type, Type* function_return_type);
#endif

static bool is_result_tuple(const Type* type) {
    return type && (type->kind == TYPE_STRUCT) && !type->name && !type->data.struct_type.name;
}

// `return f()` for a function f with more than one result: each result goes
// into the result type of this function, which can be another interface.
static LLVMValueRef forwarded_results(CodeGenerator* codegen, TypeChecker* checker, Type* to,
                                      const Type* from, LLVMValueRef value, Position pos) {
    if (!is_result_tuple(to) || !is_result_tuple(from) ||
        (to->data.struct_type.field_count != from->data.struct_type.field_count)) {
        return value;
    }
    LLVMValueRef results = LLVMGetUndef(codegen_type_to_llvm(codegen, to));
    for (size_t i = 0; i < to->data.struct_type.field_count; i++) {
        ValueInfo result = {
            .llvm_value = LLVMBuildExtractValue(codegen->builder, value, (unsigned)i, "fwd"),
            .goo_type = from->data.struct_type.fields[i].type,
        };
        if (!codegen_coerce_arg_to_param(codegen, checker, to->data.struct_type.fields[i].type,
                                         &result, pos)) {
            return NULL;
        }
        results = LLVMBuildInsertValue(codegen->builder, results, result.llvm_value, (unsigned)i,
                                       "fwd.to");
    }
    return results;
}

#if LLVM_AVAILABLE
// The declared result type of the function that codegen is in, or NULL.
static Type* current_return_type(const CodeGenerator* codegen) {
    return codegen->current_function_info ? codegen->current_function_info->goo_type : NULL;
}

// A bare `nil` for a `?T` slot, or (P2.2 option A) for a slot whose type is a bare
// pointer, slice, map, channel or function. Without the slot type it is lowered as a
// void* null, which does not match the slot, and module verification fails.
static bool is_typed_nil(const Type* type, const ASTNode* value) {
    return type && (type->kind == TYPE_NULLABLE || type_is_nilable_ref_kind(type)) &&
           value->type == AST_LITERAL && ((const LiteralNode*)value)->literal_type == TOKEN_NIL;
}

// One slot of the result tuple.
typedef struct {
    Type* type;             // the declared type of the slot
    LLVMTypeRef tuple_type; // the LLVM type of the whole tuple
    unsigned index;
} TupleSlot;

// Make `raw` fit a nullable or interface slot.
static bool adapt_to_slot(CodeGenerator* codegen, TypeChecker* checker, Type* slot_type,
                          const ValueInfo* vv, Position pos, LLVMValueRef* raw) {
    // Auto-wrap a bare `T` into a `?T` slot (e.g. `return 1, x` where
    // the field is nullable and x is a bare value).
    if (slot_type && slot_type->kind == TYPE_NULLABLE && vv->goo_type &&
        vv->goo_type->kind != TYPE_NULLABLE) {
        *raw = codegen_create_nullable_with_value(codegen, slot_type, *raw, vv->goo_type);
        if (!*raw) {
            return false;
        }
    }
    // Box a concrete return value into an interface-typed return
    // field. Without this the raw concrete bits land in an
    // interface-shaped slot (empty/garbage output, or a verifier
    // failure for the variable form). Mirrors the nullable
    // auto-wrap above and the map/assignment interface-box arms.
    if (codegen_needs_interface_box(codegen, slot_type, vv->goo_type)) {
        LLVMValueRef boxed =
            codegen_interface_box(codegen, checker, slot_type, vv->goo_type, *raw, pos);
        if (!boxed) {
            codegen_error(codegen, pos, "failed to box concrete return value into interface");
            return false;
        }
        *raw = boxed;
    }
    return true;
}

// The value of a slot whose expression is not a typed nil.
static bool tuple_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* v,
                        const TupleSlot* slot, LLVMValueRef* out) {
    ValueInfo* vv = codegen_generate_expression(codegen, checker, v);
    if (!vv) {
        return false;
    }
    LLVMValueRef raw = vv->llvm_value;
    if (vv->is_lvalue && vv->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, vv->goo_type);
        if (lt) {
            raw = LLVMBuildLoad2(codegen->builder, lt, raw, "ret_load");
        }
    }
    if (!adapt_to_slot(codegen, checker, slot->type, vv, v->pos, &raw)) {
        value_info_free(vv);
        return false;
    }
    // Width-coerce a plain number to the result slot. An untyped
    // integer constant is generated as i64 and a float constant as
    // double, so `return 'A', 0` from a `(rune, int)` function
    // produced `ret { i32, i64 } { i64 65, i64 0 }` — element 0
    // declared i32, constant i64. That is not valid LLVM IR:
    // `opt -passes=verify` rejects it, and at -O2 the backend
    // aborted with "Cannot emit physreg copy instruction" on some
    // shapes. goostd/utf8 returns `RuneError, 0` from a
    // `(rune, int)` function, so EVERY program importing strings
    // carried it. int8/int16/int32/rune/float32 were all affected;
    // bool already worked, which is why nothing caught it.
    //
    // codegen_coerce_to_type is the single owner of this rule (its
    // own doc comment lists the four sites that previously
    // re-broke it) — this was a fifth site that never adopted it.
    // It returns the value unchanged for matching types, pointers
    // and aggregates, so the nullable and interface arms of
    // adapt_to_slot are unaffected. Runs AFTER them on purpose: both
    // already produce a value whose type matches the slot.
    LLVMTypeRef slot_ty = LLVMStructGetTypeAtIndex(slot->tuple_type, slot->index);
    if (slot_ty) {
        int src_signed = vv->goo_type ? type_is_signed(vv->goo_type) : 1;
        raw = codegen_coerce_to_type(codegen, raw, src_signed, slot_ty);
    }
    *out = raw;
    value_info_free(vv);
    return true;
}

// Evaluate one result and put it into its slot of the tuple `*agg`.
static bool return_tuple_field(CodeGenerator* codegen, TypeChecker* checker, ASTNode* v,
                               const TupleSlot* slot, LLVMValueRef* agg) {
    // The tuple slot's declared type. A nullable slot (e.g. `error`
    // is ?*int8, so `(int, error)` has a nullable 2nd field) needs a
    // context-typed value: a bare `nil`/value lowered without it is
    // an i8* null / scalar that mismatches the {i1,T} slot and emits
    // malformed IR (crashes the LLVM backend). Mirrors the single-
    // return nil intercept and composite-literal nullable auto-wrap.
    if (is_typed_nil(slot->type, v)) {
        ValueInfo* nil_vi = codegen_generate_null_literal(codegen, checker, slot->type);
        if (!nil_vi) {
            return false;
        }
        *agg = LLVMBuildInsertValue(codegen->builder, *agg, nil_vi->llvm_value, slot->index,
                                    "ret_field");
        value_info_free(nil_vi);
        return true;
    }

    LLVMValueRef raw = NULL;
    if (!tuple_value(codegen, checker, v, slot, &raw)) {
        return false;
    }
    *agg = LLVMBuildInsertValue(codegen->builder, *agg, raw, slot->index, "ret_field");
    return true;
}

// Multi-value return: `return a, b` parses as values=[a]->next=b.
// Build an anonymous struct via LLVMBuildInsertValue, then ret that
// struct. The function's declared return type is already a TYPE_STRUCT
// (anonymous, from the parser's multi_return_type_list rule).
static int return_several(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt) {
    const ReturnStmtNode* return_stmt = (const ReturnStmtNode*)stmt;
    Type* function_return_type = current_return_type(codegen);
    if (!hold_returned_values(codegen, checker, return_stmt->values, function_return_type)) {
        return 0;
    }
    if (!function_return_type || function_return_type->kind != TYPE_STRUCT) {
        codegen_error(codegen, stmt->pos,
                      "Multi-value return but function return type is not a tuple");
        return 0;
    }
    LLVMTypeRef ret_llvm = codegen_type_to_llvm(codegen, function_return_type);
    LLVMValueRef agg = LLVMGetUndef(ret_llvm);
    unsigned i = 0;
    for (ASTNode* v = return_stmt->values; v; v = v->next, i++) {
        TupleSlot slot = {result_type(function_return_type, i), ret_llvm, i};
        if (!return_tuple_field(codegen, checker, v, &slot, &agg)) {
            return 0;
        }
    }
    codegen_emit_return(codegen, agg);
    return 1;
}

// Auto-load an lvalue: a selector/index returns the field address, which
// must be dereferenced to the value before it is used as one.
static void load_lvalue_in_place(CodeGenerator* codegen, ValueInfo* value, const char* name) {
    if (value->is_lvalue && value->goo_type) {
        LLVMTypeRef type = codegen_type_to_llvm(codegen, value->goo_type);
        if (type) {
            value->llvm_value =
                LLVMBuildLoad2(codegen->builder, type, value->llvm_value, name);
            value->is_lvalue = 0;
        }
    }
}

// The one returned value in the form of the declared return type: error union,
// nullable, forwarded results or interface. NULL if it cannot be made.
static LLVMValueRef adapt_returned_value(CodeGenerator* codegen, TypeChecker* checker,
                                         Type* function_return_type,
                                         const ValueInfo* return_value, Position pos) {
    LLVMValueRef final_return_value = return_value->llvm_value;
    if (function_return_type) {
        final_return_value = codegen_generate_error_return(
            codegen, return_value->llvm_value, return_value->goo_type, function_return_type);
    }

    // Nullable auto-wrap: `return Point{...}` inside a `?Point` function.
    // When the function's declared return type is ?T (TYPE_NULLABLE) and the
    // actual return value has the inner type T (not already nullable), wrap it
    // in an {has_value=1, value} aggregate — same InsertValue pattern used in
    // var_decl for `var hit ?int = 42`. This is the core ABI fix for M4 Task 3:
    // the {i1, BigStruct} wrapper struct is what LLVM's backend sees as the
    // "large" return type (>16 bytes on x86-64), so fixing the wrapper here
    // makes the by-pointer return convention apply to the correct aggregate.
    if (function_return_type && function_return_type->kind == TYPE_NULLABLE &&
        return_value->goo_type && return_value->goo_type->kind != TYPE_NULLABLE) {
        // Delegate to the shared nullable-wrap helper (the same one
        // the multi-value return, call-arg, and struct/array-literal
        // wrap sites use) instead of reimplementing the InsertValue
        // pair inline. The helper's coercion covers both narrow->wide
        // int widening (what the old inline SExt guard here handled)
        // and cross-kind int->float coercion (which the old guard
        // did not) — fixes `return n` (typed int) into a ?float64
        // return slot, which crashed the LLVM verifier the same way
        // the var-decl path did before it was routed through this
        // helper. A `return` always executes inside a function body,
        // so the builder is guaranteed positioned here.
        final_return_value = codegen_create_nullable_with_value(
            codegen, function_return_type, final_return_value, return_value->goo_type);
    }

    final_return_value = forwarded_results(codegen, checker, function_return_type,
                                           return_value->goo_type, final_return_value, pos);
    if (!final_return_value) {
        return NULL;
    }

    // Interface return-boxing (P4-5): `return Sq{...}` from a function whose
    // declared return type is an interface — box the concrete value into the
    // {vtable, data} interface value before returning it.
    if (codegen_needs_interface_box(codegen, function_return_type, return_value->goo_type)) {
        return codegen_interface_box(codegen, checker, function_return_type,
                                     return_value->goo_type, final_return_value, pos);
    }
    return final_return_value;
}

// Integer width coercion: match the return value to the function's
// declared LLVM return type. Widening (`return 0` as i32 from an i64
// function) always applies. Narrowing (`return 1` from an int8
// function) is only reachable for an untyped integer CONSTANT that
// the checker has already confirmed is representable at the target
// width (Go representability rule) — a non-constant narrowing return,
// or a constant that doesn't fit, is rejected before codegen (see the
// int_const_coerce gate and its const_range_int_fits range check in
// type_check_return_stmt) — so here we rebuild the constant at the
// target width rather than emit a Trunc on a runtime value. Mirrors
// var_decl's narrowing/widening const path.
static LLVMValueRef fit_return_width(CodeGenerator* codegen, LLVMValueRef value,
                                     const Type* from) {
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMTypeRef fn_ret = LLVMGetReturnType(LLVMGlobalGetValueType(cur_fn));
    LLVMTypeRef val_ty = LLVMTypeOf(value);
    if (LLVMGetTypeKind(val_ty) != LLVMIntegerTypeKind ||
        LLVMGetTypeKind(fn_ret) != LLVMIntegerTypeKind) {
        return value;
    }
    unsigned from_bits = LLVMGetIntTypeWidth(val_ty);
    unsigned to_bits = LLVMGetIntTypeWidth(fn_ret);
    int is_signed = from ? type_is_signed(from) : 1;
    if (from_bits < to_bits) {
        // Arc 10 (o): extend by the VALUE's own signedness — an
        // unconditional SExt turned a uint8 const 200 returned
        // from an int16 function into -56. Mirrors the
        // narrowing arm's convention below (default signed when
        // no goo_type is attached).
        return is_signed ? LLVMBuildSExt(codegen->builder, value, fn_ret, "ret_sext")
                          : LLVMBuildZExt(codegen->builder, value, fn_ret, "ret_zext");
    }
    if (from_bits > to_bits && LLVMIsConstant(value)) {
        unsigned long long raw = is_signed ? (unsigned long long)LLVMConstIntGetSExtValue(value)
                                           : LLVMConstIntGetZExtValue(value);
        return LLVMConstInt(fn_ret, raw, is_signed);
    }
    if (from_bits > to_bits) {
        // Arc 10 (o): a checker-admitted narrowing return that
        // did NOT materialize as an LLVM constant — a const
        // identifier codegen resolves through its slot load.
        // The checker's shared-core gate only admits values
        // representable at the target width, so the Trunc is
        // exact; every other narrowing shape is still rejected
        // before codegen.
        return LLVMBuildTrunc(codegen->builder, value, fn_ret, "ret_trunc");
    }
    return value;
}

// `return x` with one value.
static int return_one(CodeGenerator* codegen, TypeChecker* checker, ASTNode* value) {
    // Get function return type early — needed for the nil-return
    // intercept below (before the expression is evaluated).
    Type* function_return_type = current_return_type(codegen);

    // Nil-return intercept: generate the correct {has_value=0, zero_value}
    // struct (or bare zero value) and return it directly — same pattern as
    // var_decl's `var b ?T = nil` fix.
    if (is_typed_nil(function_return_type, value)) {
        ValueInfo* nil_vi =
            codegen_generate_null_literal(codegen, checker, function_return_type);
        if (!nil_vi) {
            return 0;
        }
        codegen_emit_return(codegen, nil_vi->llvm_value);
        value_info_free(nil_vi);
        return 1;
    }

    ValueInfo* return_value = codegen_generate_expression(codegen, checker, value);
    if (!return_value) {
        return 0;
    }
    // Without the load, `return p.x` emits `ret ptr`.
    load_lvalue_in_place(codegen, return_value, "retval");
    LLVMValueRef final_return_value = adapt_returned_value(
        codegen, checker, function_return_type, return_value, value->pos);
    if (!final_return_value) {
        value_info_free(return_value);
        return 0;
    }
    codegen_emit_return(codegen,
                        fit_return_width(codegen, final_return_value, return_value->goo_type));
    value_info_free(return_value);
    return 1;
}

// Named return parameters (P3-5): `func f() (x int, y int) { ...; return }`
// returns what the named results hold. As in Go, a local that hides a
// result makes a bare return an error, because it looks like the result.
static int return_named_results(CodeGenerator* codegen, const FunctionInfo* fi, Position pos) {
    for (size_t i = 0; i < fi->named_result_count; i++) {
        const NamedResult* result = &fi->named_results[i];
        const ValueInfo* visible = codegen_lookup_value(codegen, result->name);
        if (strcmp(result->name, "_") != 0 &&
            (!visible || visible->llvm_value != result->slot)) {
            codegen_error(codegen, pos, "named result '%s' not in scope for bare return",
                          result->name);
            return 0;
        }
    }
    codegen_emit_return(codegen, NULL);
    return 1;
}

// `return` with no value.
static int return_bare(CodeGenerator* codegen, Position pos) {
    LLVMValueRef cur_fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(codegen->builder));
    LLVMTypeRef fn_ret = LLVMGetReturnType(LLVMGlobalGetValueType(cur_fn));

    const FunctionInfo* fi = codegen->current_function_info;
    if (fi && fi->named_result_count > 0) {
        return return_named_results(codegen, fi, pos);
    }

    // Otherwise: if the enclosing function has a non-void LLVM signature
    // (e.g. the entry-point main, lowered to `i32 @main`), return a zero of
    // that type so the IR stays well-typed; otherwise a plain void return.
    codegen_emit_deferred_calls(codegen);
    if (LLVMGetTypeKind(fn_ret) != LLVMVoidTypeKind) {
        LLVMBuildRet(codegen->builder, LLVMConstNull(fn_ret));
    } else {
        LLVMBuildRetVoid(codegen->builder);
    }
    return 1;
}
#endif

int codegen_generate_return_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_RETURN_STMT) {
        return 0;
    }

    ReturnStmtNode* return_stmt = (ReturnStmtNode*)stmt;
    if (!return_stmt->values) {
        return return_bare(codegen, stmt->pos);
    }
    if (return_stmt->values->next) {
        return return_several(codegen, checker, stmt);
    }
    return return_one(codegen, checker, return_stmt->values);
#endif
}

// Task C (explicit generic instantiation, f[T](...)): per-file static copy
// of call_codegen.c's identically-named/identically-bodied helper (this
// codebase's own convention for a small cross-TU-duplicated helper — see
// e.g. str_dup's doc comment in monomorphize.c; no header declares a shared
// non-static version). Recognizes a call's function node as either a bare
// AST_IDENTIFIER (`f(...)`) or an AST_INDEX_EXPR wrapping one (`f[int]
// (...)`, Go's own grammar shape for explicit instantiation — see the
// checker-side dispatch in expression_checker.c), so the go/defer call-
// rewiring branches below stay mirrored guard changes rather than
// duplicated branches per shape. Returns NULL for anything else.
static IdentifierNode* codegen_call_ident_callee(ASTNode* func_node) {
    if (!func_node) return NULL;
    if (func_node->type == AST_IDENTIFIER) return (IdentifierNode*)func_node;
    if (func_node->type == AST_INDEX_EXPR) {
        ASTNode* base = ((IndexExprNode*)func_node)->expr;
        if (base && base->type == AST_IDENTIFIER) return (IdentifierNode*)base;
    }
    return NULL;
}

#if LLVM_AVAILABLE
typedef struct {
    LLVMValueRef value;
    const char*  dtor;       // of a held object: its destructor, or NULL
} GoBoxItem;

// The heap block that carries a `go` call to its goroutine: the evaluated
// arguments first, then each object that the goroutine holds a reference to.
typedef struct {
    GoBoxItem* items;
    size_t     count;
    size_t     arg_count;    // items[arg_count..count) are the held objects
} GoBox;

static void go_box_push(GoBox* box, LLVMValueRef value, const char* dtor) {
    box->items = xrealloc(box->items, (box->count + 1U) * sizeof(GoBoxItem));
    box->items[box->count].value = value;
    box->items[box->count].dtor = dtor;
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
static bool go_box_retain_held(CodeGenerator* codegen, const ASTNode* call, GoBox* box) {
    const FunctionInfo* fi = codegen->current_function_info;
    if (!fi) {
        return true;
    }
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef retain_ty = LLVMFunctionType(LLVMVoidTypeInContext(codegen->context),
                                             &ptr_ty, 1, 0);
    for (size_t i = 0; i < fi->arc_release_count; i++) {
        const ArcReleaseSite* site = &fi->arc_release_slots[i];
        if (!release_plan_go_call_holds(codegen->release_plan, codegen_plan_key(codegen), call, site->name)) {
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
        go_box_push(box, obj, site->dtor);
        if (getenv("GOO_ARC_DEBUG")) {
            fprintf(stderr, "[arc] %s: a go call holds %s\n", fi->name, site->name);
        }
    }
    return true;
}
#endif

#if LLVM_AVAILABLE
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
static void emit_goo_go(CodeGenerator* codegen, LLVMValueRef entry, LLVMValueRef arg) {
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
        go_box_push(box, args[i], NULL);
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
static void go_emit_free(CodeGenerator* codegen, LLVMValueRef cell) {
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
        (void)codegen_arc_release_object(codegen, box->items[i].value, box->items[i].dtor);
    }

    if (box->count > 0) {
        go_emit_free(codegen, box_param);
    }
}

static void go_thunk_name(char* name, size_t size) {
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

// Defined after the lowering of defer, which it uses.
static int go_package_function(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                               CallExprNode* call);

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
static int go_package_function(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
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
    // call of every active function. The pre-pass (function_codegen.c,
    // codegen_setup_defer_frame) ran before the body and made the frame.
    if (fi->has_defer) {
        return codegen_generate_defer_stmt_stack(codegen, checker, stmt, fi, call);
    }

    codegen_error(codegen, stmt->pos, "internal: defer statement in a function with no defer frame "
                  "(the defer pre-pass missed it, see defer_prepass_walk)");
    return 0;
#endif
}

#if LLVM_AVAILABLE
// The LLVM values of one select statement, one slot per case.
typedef struct {
    size_t case_count;
    LLVMValueRef cases_array;       // the goo_select_case_t table
    LLVMBasicBlockRef* case_blocks;
    // gofmt-syntax-b Task 4 (P1.10): the receive `recv_space` alloca
    // codegen_setup_select_case builds for each receive case (calloc'd to
    // all-NULL so send cases and the default's unused slot stay NULL — a
    // binding can only exist on a receive case, enforced in the type
    // checker). The dispatch loop reads back through this array to
    // copy the ALREADY-RECEIVED value into the bound name/lvalue — goo_select
    // has already performed the one and only receive by the time any case
    // block runs, so this is a plain load, never a second goo_chan_recv.
    LLVMValueRef* recv_spaces;
    LLVMBasicBlockRef default_block; // NULL when there is no default case
    LLVMBasicBlockRef end_block;
    int has_default;
} SelectTable;

// `goo_select(cases, case_count, timeout_ns)`.
static LLVMValueRef emit_goo_select(CodeGenerator* codegen, LLVMValueRef cases,
                                    unsigned long long case_count, unsigned long long timeout_ns,
                                    const char* result_name) {
    LLVMContextRef ctx = codegen->context;
    LLVMValueRef select_func = codegen_get_select_function(codegen);
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(ctx);
    LLVMTypeRef param_types[] = {
        void_ptr_type,   // goo_select_case_t* cases
        i64_ty,          // size_t num_cases
        i64_ty           // int64_t timeout_ns
    };
    LLVMTypeRef func_type = LLVMFunctionType(LLVMInt32TypeInContext(ctx), param_types, 3, 0);
    LLVMValueRef args[] = { cases, LLVMConstInt(i64_ty, case_count, 0),
                            LLVMConstInt(i64_ty, timeout_ns, 0) };
    return LLVMBuildCall2(codegen->builder, func_type, select_func, args, 3, result_name);
}

// The block of the default case, and its inactive slot.
static void select_default_case(CodeGenerator* codegen, SelectTable* table, size_t case_index) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    table->has_default = 1;
    table->default_block =
        LLVMAppendBasicBlockInContext(ctx, codegen->current_function, "select_default");
    table->case_blocks[case_index] = table->default_block;

    // Mark this slot inactive: goo_select skips cases whose channel is
    // NULL, so the default never counts as "ready" during polling.
    LLVMValueRef d_idx = LLVMConstInt(LLVMInt64TypeInContext(ctx), case_index, 0);
    LLVMValueRef d_slot = LLVMBuildGEP2(codegen->builder, select_case_type, table->cases_array,
                                        &d_idx, 1, "default_slot");
    LLVMValueRef d_chan = LLVMBuildStructGEP2(codegen->builder, select_case_type, d_slot, 0,
                                              "default_chan_field");
    LLVMBuildStore(codegen->builder,
                   LLVMConstNull(LLVMPointerType(LLVMInt8TypeInContext(ctx), 0)), d_chan);
}

// Make the block of each case, and fill its slot of the table.
static bool select_prepare_cases(CodeGenerator* codegen, TypeChecker* checker, ASTNode* cases,
                                 SelectTable* table) {
    ASTNode* case_node = cases;
    size_t case_index = 0;
    while (case_node && case_index < table->case_count) {
        SelectCaseNode* select_case = (SelectCaseNode*)case_node;

        if (select_case->comm == NULL) {
            if (table->has_default) {
                codegen_error(codegen, case_node->pos,
                              "Select statement can only have one default case");
                return false;
            }
            select_default_case(codegen, table, case_index);
        } else {
            // Regular case
            char case_name[40];  // "select_case_" plus a 20-digit size_t plus NUL
            snprintf(case_name, sizeof(case_name), "select_case_%zu", case_index);
            table->case_blocks[case_index] = LLVMAppendBasicBlockInContext(
                codegen->context, codegen->current_function, case_name);

            // Setup select case data
            if (!codegen_setup_select_case(codegen, checker, table->cases_array, case_index,
                                           select_case, &table->recv_spaces[case_index])) {
                return false;
            }
        }

        case_node = case_node->next;
        case_index++;
    }
    return true;
}

// Call goo_select to determine which case is ready, and switch on the result.
static void select_dispatch(CodeGenerator* codegen, const ASTNode* cases,
                            const SelectTable* table) {
    // We pass the FULL case count (the default's slot is skipped at runtime via
    // its NULL channel) so the returned index lines up with case_blocks[].
    // timeout encodes blocking
    // policy: 0 => non-blocking because a default is present (fire it if nothing
    // is ready); -1 => block until a case becomes ready.
    LLVMValueRef selected_case = emit_goo_select(
        codegen, table->cases_array, table->case_count,
        table->has_default ? 0ULL : (unsigned long long)(-1LL), "selected_case");

    // Create switch based on the result. -1 (nothing ready, default present) and
    // any unmatched value fall through to the default (or end) block.
    LLVMValueRef switch_inst = LLVMBuildSwitch(
        codegen->builder, selected_case,
        table->has_default ? table->default_block : table->end_block,
        (unsigned)table->case_count);

    size_t case_index = 0;
    const ASTNode* case_node = cases;
    while (case_node && case_index < table->case_count) {
        const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;

        if (select_case->comm != NULL) {
            // Regular case - add to switch (full-list index matches the runtime).
            LLVMValueRef case_val =
                LLVMConstInt(LLVMInt32TypeInContext(codegen->context), case_index, 0);
            LLVMAddCase(switch_inst, case_val, table->case_blocks[case_index]);
        }

        case_node = case_node->next;
        case_index++;
    }
}

// `case name := <-ch`: a fresh alloca, scoped to this case body (mirrors
// the if-let / multi-assign short-decl binding pattern elsewhere in this
// file). The value table is truncated back after the body, so this binding
// does not leak into a later case or past the select.
static void select_declare_binding(CodeGenerator* codegen, TypeChecker* checker,
                                   const ASTNode* case_node, LLVMValueRef loaded,
                                   Type* elem_type) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    LLVMValueRef slot = codegen_alloc_local(codegen, LLVMTypeOf(loaded), select_case->bind_name);
    LLVMBuildStore(codegen->builder, loaded, slot);
    ValueInfo* vi = value_info_new(select_case->bind_name, slot, elem_type);
    vi->is_lvalue = 1;
    vi->is_initialized = 1;
    vscope_add(codegen, vi);
    // Keep the checker scope equal, as every other binding
    // does. Without it, a later re-check of the name finds an
    // outer variable or nothing.
    Variable* cv = variable_new(select_case->bind_name, elem_type, case_node->pos);
    if (cv) {
        cv->is_initialized = 1;
        scope_add_variable(checker->current_scope, cv);
    }
}

// `case name = <-ch`: store into the existing variable's alloca. The
// type checker already proved bind_name is a declared,
// type-compatible variable in an enclosing scope.
static bool select_assign_binding(CodeGenerator* codegen, TypeChecker* checker,
                                  const ASTNode* case_node, LLVMValueRef loaded,
                                  Type* elem_type) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    ValueInfo* existing = codegen_lookup_value(codegen, select_case->bind_name);
    if (!existing || !existing->is_lvalue) {
        codegen_error(codegen, case_node->pos,
                      "select case: '%s' is not an assignable variable",
                      select_case->bind_name);
        return false;
    }
    ValueInfo received = {.llvm_value = loaded, .goo_type = elem_type};
    if (!fit_value_to_slot(codegen, checker, existing->goo_type, NULL, &received,
                           case_node->pos)) {
        return false;
    }
    LLVMBuildStore(codegen->builder, received.llvm_value, existing->llvm_value);
    return true;
}

// gofmt-syntax-b Task 4 (P1.10): copy the already-received value into
// the bound name/lvalue BEFORE the body runs. goo_select has already
// performed the ONE AND ONLY receive for this case (`recv_space` is the
// buffer codegen_setup_select_case wrote it into) — this
// is a plain load + store/alloca, never a second goo_chan_recv (the
// P0.1 miscompile class). `recv_space` is NULL for every
// case that arc's pre-existing fixtures exercised (no bind_name), so
// this is a no-op for them.
static bool select_bind_received(CodeGenerator* codegen, TypeChecker* checker,
                                 const ASTNode* case_node, LLVMValueRef recv_space) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    if (!select_case->bind_name || !recv_space) {
        return true;
    }
    // `_` is a discard, like every other short-decl form (mirrors
    // the type checker's skip-declare-for-`_`) — the receive
    // already happened via goo_select; nothing further to bind.
    if (select_case->is_declare && strcmp(select_case->bind_name, "_") == 0) {
        return true;
    }
    Type* elem_type = select_case->comm->node_type;
    LLVMTypeRef elem_llvm = elem_type
        ? codegen_type_to_llvm(codegen, elem_type)
        // mirrors select_recv_operand's own i32 fallback
        : LLVMInt32TypeInContext(codegen->context);
    LLVMValueRef loaded =
        LLVMBuildLoad2(codegen->builder, elem_llvm, recv_space, "select_bind_load");
    if (select_case->is_declare) {
        select_declare_binding(codegen, checker, case_node, loaded, elem_type);
        return true;
    }
    return select_assign_binding(codegen, checker, case_node, loaded, elem_type);
}

// Generate one case block. After a failure the value table keeps its entries.
static bool select_case_body(CodeGenerator* codegen, TypeChecker* checker,
                             const ASTNode* case_node, const SelectTable* table,
                             size_t case_index) {
    const SelectCaseNode* select_case = (const SelectCaseNode*)case_node;
    LLVMPositionBuilderAtEnd(codegen->builder, table->case_blocks[case_index]);

    // Case scope: a `:=` bind must not outlive this case's body —
    // neither past the select (if it shadows an outer variable) nor into
    // a later case's body of the same select (codegen emits every case
    // block regardless of which one runs at runtime, so an untruncated
    // value table lets a later case's lookup see an earlier case's
    // never-stored alloca). Snapshot the high-water mark now and
    // truncate back after the body, same mechanism as the match-arm
    // teardown in composite_codegen.c and the block-stmt teardown
    // in this file — the type checker already guarantees no legal
    // cross-case reference to this binding exists, so truncation alone
    // (no explicit lookup needed) is safe.
    size_t pre_case_vt_size = vscope_enter(codegen);

    scope_push(checker);
    if (!select_bind_received(codegen, checker, case_node, table->recv_spaces[case_index])) {
        scope_pop(checker);
        return false;
    }
    const int body_ok = generate_scoped_statements(codegen, checker, select_case->body);
    scope_pop(checker);
    if (!body_ok) {
        return false;
    }

    // Branch to end, unless the body already terminated (e.g. return/break).
    if (!LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(codegen->builder))) {
        LLVMBuildBr(codegen->builder, table->end_block);
    }

    // Restore the value table: this case's `:=` bind (if any) must not
    // be visible to the next case's bind/body codegen, nor after the
    // select once the last case is done.
    vscope_exit(codegen, pre_case_vt_size);
    return true;
}

static bool select_case_bodies(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                               const SelectTable* table) {
    // `break` inside a select case must terminate the SELECT (Go semantics),
    // not the enclosing loop. Push a break-only scope targeting end_block;
    // `continue` still threads through to the enclosing loop (or errors if none).
    if (!cfctx_push_break_scope(&codegen->cfctx, table->end_block)) {
        codegen_error(codegen, stmt->pos, "select nested too deeply for break handling");
        return false;
    }

    size_t case_index = 0;
    const ASTNode* case_node = ((const SelectStmtNode*)stmt)->cases;
    while (case_node && case_index < table->case_count) {
        if (!select_case_body(codegen, checker, case_node, table, case_index)) {
            cfctx_pop(&codegen->cfctx);
            return false;
        }
        case_node = case_node->next;
        case_index++;
    }
    cfctx_pop(&codegen->cfctx);
    return true;
}

// A select with at least one case.
static int select_with_cases(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* stmt,
                             size_t case_count) {
    ASTNode* cases = ((const SelectStmtNode*)stmt)->cases;
    // Create array of select cases (one slot per case; the default case's slot
    // is marked inactive with a NULL channel so the runtime skips it). All types
    // are built in codegen->context — the same fix M7 applied to channels.
    SelectTable table = {.case_count = case_count};
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    table.cases_array = codegen_create_entry_alloca(
        codegen, LLVMArrayType(select_case_type, (unsigned)case_count), "select_cases");

    // Create basic blocks for each case and the end
    table.case_blocks = xcalloc(case_count, sizeof(LLVMBasicBlockRef));
    table.recv_spaces = calloc(case_count, sizeof(LLVMValueRef));
    table.end_block = LLVMAppendBasicBlockInContext(codegen->context, codegen->current_function,
                                                    "select_end");

    int ok = 0;
    if (select_prepare_cases(codegen, checker, cases, &table)) {
        select_dispatch(codegen, cases, &table);
        if (select_case_bodies(codegen, checker, stmt, &table)) {
            // Position builder at end block
            LLVMPositionBuilderAtEnd(codegen->builder, table.end_block);
            ok = 1;
        }
    }
    free(table.case_blocks);
    free(table.recv_spaces);
    return ok;
}
#endif

int codegen_generate_select_stmt(CodeGenerator* codegen, TypeChecker* checker, ASTNode* stmt) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, stmt->pos, "LLVM support not available for select statements");
    return 0;
#else
    if (!codegen || !checker || !stmt || stmt->type != AST_SELECT_STMT) {
        return 0;
    }

    // Count the number of cases
    SelectStmtNode* select_stmt = (SelectStmtNode*)stmt;
    size_t case_count = 0;
    const ASTNode* case_node = select_stmt->cases;
    while (case_node) {
        case_count++;
        case_node = case_node->next;
    }

    if (case_count == 0) {
        // Go: `select {}` blocks forever. goo_select with zero cases and a
        // negative timeout parks the caller and never returns, so no select
        // table or case block is built. A default-only select has one slot
        // (case_count == 1), so it never reaches this branch.
        LLVMTypeRef bp = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
        emit_goo_select(codegen, LLVMConstNull(bp), 0, (unsigned long long)(-1LL),
                        "select_block_forever");
        return 1;
    }

    // The empty-select branch above returned, so every path here has a case slot.
    GOO_ASSERT(case_count > 0);
    return select_with_cases(codegen, checker, stmt, case_count);
#endif
}

#if LLVM_AVAILABLE
// Helper function to get select case type. Layout must match goo_select_case_t
// in runtime.h exactly: { goo_channel_t*, void*, int is_send, int ready }.
LLVMTypeRef codegen_get_select_case_type(CodeGenerator* codegen) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    LLVMTypeRef i32 = LLVMInt32TypeInContext(ctx);
    LLVMTypeRef field_types[] = {
        void_ptr_type,  // goo_channel_t* channel
        void_ptr_type,  // void* data
        i32,            // int is_send
        i32             // int ready
    };
    return LLVMStructTypeInContext(ctx, field_types, 4, 0);
}
#endif

#if LLVM_AVAILABLE
// Helper function to get goo_select function
LLVMValueRef codegen_get_select_function(CodeGenerator* codegen) {
    LLVMValueRef select_func = LLVMGetNamedFunction(codegen->module, "goo_select");
    if (!select_func) {
        // Declare goo_select if not already declared
        LLVMContextRef ctx = codegen->context;
        LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
        LLVMTypeRef i64 = LLVMInt64TypeInContext(ctx);
        LLVMTypeRef param_types[] = {
            void_ptr_type,   // goo_select_case_t* cases
            i64,             // size_t num_cases
            i64              // int64_t timeout_ns
        };
        LLVMTypeRef func_type = LLVMFunctionType(LLVMInt32TypeInContext(ctx), param_types, 3, 0);
        select_func = LLVMAddFunction(codegen->module, "goo_select", func_type);
    }
    return select_func;
}
#endif

#if LLVM_AVAILABLE
// The channel operand of a select case, as the channel pointer. NULL on failure.
static ValueInfo* select_channel_operand(CodeGenerator* codegen, TypeChecker* checker,
                                         ASTNode* operand, const char* load_name) {
    ValueInfo* channel_val = codegen_generate_expression(codegen, checker, operand);
    if (!channel_val) {
        return NULL;
    }
    // Task #9: auto-load an lvalue channel operand — a struct-field
    // or index selector (`case b.ch <- v:`, `case v := <-b.ch:`) returns the
    // channel's storage ADDRESS, not the pointer value goo_select expects.
    // Same guard as the plain paths (codegen_generate_channel_send and
    // codegen_generate_channel_recv, lowlevel_codegen.c).
    load_lvalue_in_place(codegen, channel_val, load_name);
    return channel_val;
}

// A send value that has no address: store it in a slot of the element type.
static bool select_send_temp(CodeGenerator* codegen, TypeChecker* checker,
                             Position pos, const ValueInfo* channel_val,
                             ValueInfo* value_val, LLVMValueRef* data_ptr) {
    // Determine the alloca type from the channel's declared
    // element type — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c).
    // Using LLVMTypeOf(value_val->llvm_value) is wrong: a loaded
    // int32 field (or a literal 42) may arrive as i32 while the
    // channel's element type is i64. goo_select memcpys elem_size
    // bytes from the pointer; if the alloca is narrower, that is
    // a stack-overread (UB). Use the channel's element LLVM type
    // instead and widen/truncate integer values to match.
    Type* chan_goo_s = channel_val->goo_type;
    Type* elem_goo_s = (chan_goo_s && chan_goo_s->kind == TYPE_CHANNEL)
                       ? chan_goo_s->data.channel.element_type : NULL;
    if (!codegen_coerce_arg_to_param(codegen, checker, elem_goo_s, value_val, pos)) {
        return false;
    }
    LLVMTypeRef elem_llvm_s = elem_goo_s
        ? codegen_type_to_llvm(codegen, elem_goo_s)
        : LLVMTypeOf(value_val->llvm_value);  // fallback: keep value's own type

    // Coerce the value to match the channel's element width —
    // int<->int (SExt/ZExt/Trunc), int->float, and float<->float
    // (FPExt/FPTrunc) — via the shared width-coercion helper
    // (codegen_coerce_to_type). Signedness signal (matters for
    // the int<->int arm only): the Goo type of the value being
    // sent; fall back to the channel's element type when none is
    // attached — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c).
    Type* widen_ty = value_val->goo_type ? value_val->goo_type : elem_goo_s;
    int use_sext = widen_ty ? type_is_signed(widen_ty) : 1;
    LLVMValueRef send_value =
        codegen_coerce_to_type(codegen, value_val->llvm_value, use_sext, elem_llvm_s);

    // Store value temporarily
    LLVMValueRef temp_alloca =
        codegen_create_entry_alloca(codegen, elem_llvm_s, "temp_send_value");
    LLVMBuildStore(codegen->builder, send_value, temp_alloca);
    *data_ptr = temp_alloca;
    return true;
}

// Channel send: ch <- value. False when an operand fails.
static bool select_send_operand(CodeGenerator* codegen, TypeChecker* checker,
                                ASTNode* comm, LLVMValueRef* channel, LLVMValueRef* data_ptr) {
    BinaryExprNode* binary = (BinaryExprNode*)comm;
    if (binary->operator != TOKEN_ARROW) {
        return true;
    }

    // Generate channel and value
    ValueInfo* channel_val =
        select_channel_operand(codegen, checker, binary->left, "select_send_chan_load");
    if (!channel_val) {
        return false;
    }
    *channel = channel_val->llvm_value;

    ValueInfo* value_val = codegen_generate_expression(codegen, checker, binary->right);
    if (!value_val) {
        return false;
    }

    // Auto-load lvalue send values (a field selector returns the
    // field's ADDRESS) — same as the plain-send path
    // (codegen_generate_channel_send in lowlevel_codegen.c):
    // loading here snapshots the value at evaluation time and
    // avoids memcpy'ing extra bytes from adjacent memory when the
    // field is narrower than the channel element.
    load_lvalue_in_place(codegen, value_val, "send_load");

    // Get pointer to the value
    bool ok = true;
    if (value_val->is_lvalue) {
        *data_ptr = value_val->llvm_value;
    } else {
        ok = select_send_temp(codegen, checker, comm->pos, channel_val, value_val, data_ptr);
    }

    value_info_free(channel_val);
    value_info_free(value_val);
    return ok;
}

// Channel receive: <-ch. False when the channel operand fails.
static bool select_recv_operand(CodeGenerator* codegen, TypeChecker* checker,
                                ASTNode* comm, LLVMValueRef* channel, LLVMValueRef* data_ptr) {
    UnaryExprNode* unary = (UnaryExprNode*)comm;
    if (unary->operator != TOKEN_ARROW) {
        return true;
    }

    ValueInfo* channel_val =
        select_channel_operand(codegen, checker, unary->operand, "select_recv_chan_load");
    if (!channel_val) {
        return false;
    }
    *channel = channel_val->llvm_value;

    // Allocate space for the received value sized to the channel's
    // element type (not a hardcoded i32, which truncates int64/structs).
    LLVMTypeRef recv_ty = LLVMInt32TypeInContext(codegen->context);  // fallback
    const Type* chan_goo = channel_val->goo_type;
    if (chan_goo && chan_goo->kind == TYPE_CHANNEL && chan_goo->data.channel.element_type) {
        LLVMTypeRef et = codegen_type_to_llvm(codegen, chan_goo->data.channel.element_type);
        if (et) {
            recv_ty = et;
        }
    }
    *data_ptr = codegen_create_entry_alloca(codegen, recv_ty, "recv_space");

    value_info_free(channel_val);
    return true;
}

// Set the three fields of the goo_select_case_t at `case_ptr`.
static void select_fill_slot(CodeGenerator* codegen, LLVMValueRef case_ptr, LLVMValueRef channel,
                             LLVMValueRef data_ptr, int is_send) {
    LLVMContextRef ctx = codegen->context;
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    // Cast pointers to void*
    LLVMTypeRef void_ptr_type = LLVMPointerType(LLVMInt8TypeInContext(ctx), 0);
    channel = LLVMBuildBitCast(codegen->builder, channel, void_ptr_type, "channel_void_ptr");
    data_ptr = LLVMBuildBitCast(codegen->builder, data_ptr, void_ptr_type, "data_void_ptr");

    // case_ptr->channel = channel
    LLVMValueRef channel_field_ptr = LLVMBuildStructGEP2(
        codegen->builder, select_case_type, case_ptr, 0, "channel_field");
    LLVMBuildStore(codegen->builder, channel, channel_field_ptr);

    // case_ptr->data = data_ptr
    LLVMValueRef data_field_ptr =
        LLVMBuildStructGEP2(codegen->builder, select_case_type, case_ptr, 1, "data_field");
    LLVMBuildStore(codegen->builder, data_ptr, data_field_ptr);

    // case_ptr->is_send = is_send. The struct field is i32 (matching C `int`),
    // so the constant must be i32 — storing an i1 here would write only one byte
    // and leave the upper three bytes as uninitialized garbage, which the
    // runtime would read as a nonzero (and wrong) is_send.
    LLVMValueRef is_send_field_ptr = LLVMBuildStructGEP2(
        codegen->builder, select_case_type, case_ptr, 2, "is_send_field");
    LLVMValueRef is_send_val = LLVMConstInt(LLVMInt32TypeInContext(ctx), is_send, 0);
    LLVMBuildStore(codegen->builder, is_send_val, is_send_field_ptr);
}

// Helper function to setup select case data
//
// gofmt-syntax-b Task 4 (P1.10): out_recv_space, when non-NULL, receives the
// `recv_space` alloca of a RECEIVE case (untouched for a send
// case or the default's inactive slot) — select_bind_received
// reads it back to copy the already-received
// value into a select-case value binding, without ever calling
// goo_chan_recv a second time.
int codegen_setup_select_case(CodeGenerator* codegen, TypeChecker* checker,
                              LLVMValueRef cases_array, size_t case_index,
                              SelectCaseNode* select_case,
                              LLVMValueRef* out_recv_space) {
    // Get pointer to the case struct in the array. cases_array is a pointer to
    // the first select_case_type element (from codegen_create_entry_alloca), so the
    // i-th case is a single-index GEP — NOT a two-index [0, i] which would
    // wrongly select field i of element 0.
    LLVMTypeRef select_case_type = codegen_get_select_case_type(codegen);
    LLVMValueRef elem_index =
        LLVMConstInt(LLVMInt64TypeInContext(codegen->context), case_index, 0);
    LLVMValueRef case_ptr = LLVMBuildGEP2(codegen->builder, select_case_type, cases_array,
                                          &elem_index, 1, "case_ptr");

    // Parse the communication operation
    if (!select_case->comm) {
        return 0;
    }

    LLVMValueRef channel = NULL;
    LLVMValueRef data_ptr = NULL;
    int is_send = 0;

    // Determine if this is a send or receive operation
    if (select_case->comm->type == AST_BINARY_EXPR) {
        is_send = 1;
        if (!select_send_operand(codegen, checker, select_case->comm, &channel, &data_ptr)) {
            return 0;
        }
    } else if (select_case->comm->type == AST_UNARY_EXPR) {
        if (!select_recv_operand(codegen, checker, select_case->comm, &channel, &data_ptr)) {
            return 0;
        }
        if (data_ptr && out_recv_space) {
            *out_recv_space = data_ptr;
        }
    }

    if (!channel || !data_ptr) {
        codegen_error(codegen, select_case->comm->pos, "Invalid channel operation in select case");
        return 0;
    }

    select_fill_slot(codegen, case_ptr, channel, data_ptr, is_send);
    return 1;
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
