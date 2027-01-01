// Lowers an assignment to several targets.
#include "codegen.h"
#include "release_decision.h"
#include "types.h"
#include "value_scope.h"
#include "goo_assert.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/coerce.h"
#include "src/codegen/local_slots.h"
#include "src/codegen/nullable.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/statement_codegen_internal.h"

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
Type* codegen_result_type_at(const Type* results, size_t i) {
    return (results && (results->kind == TYPE_STRUCT) &&
            (i < results->data.struct_type.field_count))
               ? results->data.struct_type.fields[i].type
               : NULL;
}

bool hold_returned_values(CodeGenerator* codegen, TypeChecker* checker, ASTNode* values,
                          const Type* results) {
    size_t i = 0;
    for (ASTNode* value = values; value; value = value->next) {
        if (!codegen_hold_for(codegen, checker, value, codegen_result_type_at(results, i))) {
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
bool fit_value_to_slot(CodeGenerator* codegen, TypeChecker* checker, Type* to,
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
