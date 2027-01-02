// Lowers the unary and binary operators.
#include "codegen.h"
#include "goo_assert.h"
#include "release_decision.h"   // release_plan_concat_operand_is_owned
#include "src/codegen/alloc.h"
#include "src/codegen/arc_locals.h"
#include "src/codegen/binary_ops.h"
#include "src/codegen/element_access.h"
#include "src/codegen/nil_check.h"
#include "src/codegen/release_calls.h"
#include "src/codegen/values.h"
#include <stdlib.h>
#include <stdio.h>
#include "src/codegen/expression_codegen_internal.h"
#include "src/codegen/interfaces.h"

#if LLVM_AVAILABLE

// Release a concat operand that is ITSELF a string `+`.
//
// `goo_string_concat` (src/runtime/runtime.c) ALWAYS returns fresh goo_alloc
// memory and COPIES both operands, so the value a nested concat produced is
// unreachable the instant the enclosing concat returns: the result aliases none
// of it, and no name was ever bound to it. Measured on bench/daemon/daemon.goo,
// whose return line is a chain of four concats — the three intermediate results
// are 126,000 bytes per 2,000 requests.
//
// TWO REASONS AN OPERAND QUALIFIES, and they need different evidence:
//
//   NESTED CONCAT   the operand node is itself a `+`. That needs no analysis at
//                   all: goo_string_concat always allocates, and no name was
//                   ever bound to a nested node's result. 126,000 bytes.
//   OWNED TEMPORARY release_decision proves the expression is a fresh temporary
//                   by condition 2's table — a shim call whose row says it
//                   copies, or a Goo call whose summary says its result derives
//                   from no argument. 144,000 bytes, and this is the half that
//                   can be wrong, which is why it defers to that module.
//
// EVERY OTHER SHAPE IS REFUSED, and that is the whole safety argument.
// `x := a + b; y := x + c` reaches here with an AST_IDENTIFIER operand, and the
// local `x` releases that same buffer at function exit — releasing it here as
// well is a double free, not a leak. A view (`s[1:]`) and a borrowed call
// result alias a buffer this code never owned; condition 2's table refuses both.
//
// The kill switch is the plan pointer: GOO_ARC_RELEASE=0 leaves it NULL
// (codegen.c) and every release in this arc must then emit nothing.
static void codegen_release_temp_concat_operand(CodeGenerator* codegen,
                                                ASTNode* operand,
                                                LLVMValueRef operand_val) {
    if (!codegen || !codegen->release_plan || !operand || !operand_val) return;

    bool nested_concat = operand->type == AST_BINARY_EXPR &&
                         ((BinaryExprNode*)operand)->operator == TOKEN_PLUS;
    if (!nested_concat) {
        if (!release_plan_concat_operand_is_owned(codegen_function_plan(codegen), operand)) { return; }
    }

    LLVMBasicBlockRef here = LLVMGetInsertBlock(codegen->builder);
    if (!here || LLVMGetBasicBlockTerminator(here)) return;

    // A goo_string_t is {data, length}; the releasable object is field 0.
    // goo_release is a no-op on NULL, on goo_zerobase and on an immortal
    // header, so the empty-operand result needs no guard here.
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, operand_val, 0,
                                              "arc.concat.tmp");
    (void)codegen_call_release(codegen, data, NULL,
                               (ReleaseNote){ .kind = RELEASE_STRING_OPERAND, .pos = &operand->pos });

    if (getenv("GOO_ARC_DEBUG")) {
        FunctionInfo* fi = codegen->current_function_info;
        fprintf(stderr, "[arc] %s: released a nested concat operand\n",
                (fi && fi->name) ? fi->name : "?");
    }
}

// Special handling for nullable == nil / nil == nullable.
// We must NOT evaluate the nil side: codegen_generate_null_literal
// without a context type emits an i8* null, which is the wrong LLVM
// type to compare against a { i1, T } nullable struct. Instead, detect
// the pattern here, evaluate ONLY the nullable operand, then read its
// has_value flag directly.
static bool check_nil_nullable(CodeGenerator* codegen, TypeChecker* checker,
                               BinaryExprNode* binary, ValueInfo** result) {
    ASTNode* nullable_node = NULL;

    // Determine which side is the nil literal and which is nullable.
    bool right_is_nil = (binary->right->type == AST_LITERAL &&
                         ((LiteralNode*)binary->right)->literal_type == TOKEN_NIL);
    bool left_is_nil  = (binary->left->type == AST_LITERAL &&
                         ((LiteralNode*)binary->left)->literal_type == TOKEN_NIL);

    if (right_is_nil) {
        // Run the type checker on the left to confirm it is ?T.
        Type* lt = type_check_expression(checker, binary->left);
        if (lt && type_is_nullable(lt)) {
            nullable_node = binary->left;
        }
    } else if (left_is_nil) {
        // nil == ?T form
        Type* rt = type_check_expression(checker, binary->right);
        if (rt && type_is_nullable(rt)) {
            nullable_node = binary->right;
        }
    }

    if (!nullable_node) { return false; }
    *result = NULL;
    // Evaluate only the nullable operand.
    ValueInfo* nv = codegen_generate_expression(codegen, checker, nullable_node);
    if (!nv) { return true; }

    // Auto-load if the result is an lvalue (e.g. identifier/selector).
    if (nv->is_lvalue && nv->goo_type) {
        LLVMTypeRef nt = codegen_type_to_llvm(codegen, nv->goo_type);
        if (nt) {
            nv->llvm_value = LLVMBuildLoad2(codegen->builder, nt, nv->llvm_value, "nullable_load");
            nv->is_lvalue = 0;
        }
    }

    // Read the has_value flag (struct index 0) via the header-declared helpers.
    LLVMValueRef value;

    if (binary->operator == TOKEN_EQ) {
        // a == nil  →  !has_value
        value = codegen_check_nullable_null(codegen, nv->llvm_value);
    } else {
        // a != nil  →  has_value
        value = codegen_nullable_has_value(codegen, nv->llvm_value);
    }

    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    value_info_free(nv);
    *result = value_info_new(NULL, value, bool_type);
    return true;
}

// funcval == nil / nil == funcval (queue #3). A function value is the fat
// pointer { i8* fn_ptr, i8* env }; its zero value has a null fn_ptr. Mirror
// check_nil_nullable: do NOT evaluate the nil side (a bare i8* null is
// the wrong shape to compare against the pair struct) — evaluate only the
// funcval operand and compare its fn-ptr word (field 0) against null. The
// env word is deliberately ignored (a nil funcval has no closure).
static bool check_nil_funcval(CodeGenerator* codegen, TypeChecker* checker,
                              BinaryExprNode* binary, ValueInfo** result) {
    bool right_is_nil = (binary->right->type == AST_LITERAL &&
                         ((LiteralNode*)binary->right)->literal_type == TOKEN_NIL);
    bool left_is_nil  = (binary->left->type == AST_LITERAL &&
                         ((LiteralNode*)binary->left)->literal_type == TOKEN_NIL);

    ASTNode* funcval_node = NULL;
    if (right_is_nil) {
        Type* lt = type_check_expression(checker, binary->left);
        if (lt && lt->kind == TYPE_FUNCTION) { funcval_node = binary->left; }
    } else if (left_is_nil) {
        Type* rt = type_check_expression(checker, binary->right);
        if (rt && rt->kind == TYPE_FUNCTION) { funcval_node = binary->right; }
    }

    if (!funcval_node) { return false; }
    *result = NULL;
    ValueInfo* fv = codegen_generate_expression(codegen, checker, funcval_node);
    if (!fv) { return true; }

    // Auto-load if the operand is an lvalue (e.g. a plain identifier),
    // yielding the { i8*, i8* } pair value itself.
    if (fv->is_lvalue && fv->goo_type) {
        LLVMTypeRef ft = codegen_type_to_llvm(codegen, fv->goo_type);
        if (ft) {
            fv->llvm_value = LLVMBuildLoad2(codegen->builder, ft, fv->llvm_value, "funcval_load");
            fv->is_lvalue = 0;
        }
    }

    LLVMValueRef fn_ptr = LLVMBuildExtractValue(codegen->builder, fv->llvm_value, 0, "funcval_fnptr");
    LLVMTypeRef i8ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef null_ptr = LLVMConstPointerNull(i8ptr);
    LLVMValueRef value = LLVMBuildICmp(codegen->builder,
        binary->operator == TOKEN_EQ ? LLVMIntEQ : LLVMIntNE,
        fn_ptr, null_ptr, "funcval_nilcmp");

    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    value_info_free(fv);
    *result = value_info_new(NULL, value, bool_type);
    return true;
}

// pointer/slice/map/chan == nil / nil == ... (P2.2 option A). Mirrors
// check_nil_funcval: do NOT evaluate the nil side (an untyped nil
// has no expected-type context here, so codegen_generate_expression
// would emit a generic i8* null of the wrong shape for a slice) —
// evaluate only the reference-kind operand and test its nil-ness
// directly. Pointer/map/chan lower to a bare LLVM pointer, so a
// straight icmp-eq-null suffices; slice lowers to {ptr,len,cap}, so
// extract field 0 (the backing pointer) first — Go defines `s == nil`
// as "the backing array pointer is nil", independent of len/cap (an
// empty-but-non-nil slice, e.g. `[]int{}`, is != nil).
static bool check_nil_reference(CodeGenerator* codegen, TypeChecker* checker,
                                BinaryExprNode* binary, ValueInfo** result) {
    bool right_is_nil = (binary->right->type == AST_LITERAL &&
                         ((LiteralNode*)binary->right)->literal_type == TOKEN_NIL);
    bool left_is_nil  = (binary->left->type == AST_LITERAL &&
                         ((LiteralNode*)binary->left)->literal_type == TOKEN_NIL);

    ASTNode* refkind_node = NULL;
    if (right_is_nil) {
        Type* lt = type_check_expression(checker, binary->left);
        if (lt && (lt->kind == TYPE_POINTER || lt->kind == TYPE_SLICE ||
                   lt->kind == TYPE_MAP || lt->kind == TYPE_CHANNEL)) {
            refkind_node = binary->left;
        }
    } else if (left_is_nil) {
        Type* rt = type_check_expression(checker, binary->right);
        if (rt && (rt->kind == TYPE_POINTER || rt->kind == TYPE_SLICE ||
                   rt->kind == TYPE_MAP || rt->kind == TYPE_CHANNEL)) {
            refkind_node = binary->right;
        }
    }

    if (!refkind_node) { return false; }
    *result = NULL;
    ValueInfo* rv = codegen_generate_expression(codegen, checker, refkind_node);
    if (!rv) { return true; }

    // Auto-load if the operand is an lvalue (e.g. a plain identifier).
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt2 = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt2) {
            rv->llvm_value = LLVMBuildLoad2(codegen->builder, rt2, rv->llvm_value, "refkind_load");
            rv->is_lvalue = 0;
        }
    }

    LLVMValueRef ptr_word = (rv->goo_type && rv->goo_type->kind == TYPE_SLICE)
        ? LLVMBuildExtractValue(codegen->builder, rv->llvm_value, 0, "slice_ptr")
        : rv->llvm_value;
    LLVMTypeRef i8ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef null_ptr = LLVMConstPointerNull(i8ptr);
    LLVMValueRef value = LLVMBuildICmp(codegen->builder,
        binary->operator == TOKEN_EQ ? LLVMIntEQ : LLVMIntNE,
        ptr_word, null_ptr, "refkind_nilcmp");

    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    value_info_free(rv);
    *result = value_info_new(NULL, value, bool_type);
    return true;
}

// iface == nil / nil == iface (RTTI follow-up). An interface value is the
// pair { ptr vtable, ptr data }; its nil (zero) value has both words null.
// Mirror the nullable/funcval paths: do NOT evaluate the nil side (a bare
// i8* null is the wrong shape to compare against the pair) — evaluate only
// the interface operand and test BOTH words against null, matching the
// type-switch `case nil:` test (statement_codegen.c) so `x == nil` and
// `switch x.(type){case nil:}` agree.
static bool check_nil_interface(CodeGenerator* codegen, TypeChecker* checker,
                                BinaryExprNode* binary, ValueInfo** result) {
    bool right_is_nil = (binary->right->type == AST_LITERAL &&
                         ((LiteralNode*)binary->right)->literal_type == TOKEN_NIL);
    bool left_is_nil  = (binary->left->type == AST_LITERAL &&
                         ((LiteralNode*)binary->left)->literal_type == TOKEN_NIL);

    ASTNode* iface_node = NULL;
    if (right_is_nil) {
        Type* lt = type_check_expression(checker, binary->left);
        if (lt && lt->kind == TYPE_INTERFACE) { iface_node = binary->left; }
    } else if (left_is_nil) {
        Type* rt = type_check_expression(checker, binary->right);
        if (rt && rt->kind == TYPE_INTERFACE) { iface_node = binary->right; }
    }

    if (!iface_node) { return false; }
    *result = NULL;
    ValueInfo* iv = codegen_generate_expression(codegen, checker, iface_node);
    if (!iv) { return true; }

    // Auto-load if the operand is an lvalue (e.g. a plain identifier),
    // yielding the { ptr, ptr } pair value itself.
    if (iv->is_lvalue && iv->goo_type) {
        LLVMTypeRef it = codegen_type_to_llvm(codegen, iv->goo_type);
        if (it) {
            iv->llvm_value = LLVMBuildLoad2(codegen->builder, it, iv->llvm_value, "iface_load");
            iv->is_lvalue = 0;
        }
    }

    LLVMValueRef vt   = LLVMBuildExtractValue(codegen->builder, iv->llvm_value, 0, "iface_vt");
    LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, iv->llvm_value, 1, "iface_data");
    LLVMTypeRef i8ptr = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef null_ptr = LLVMConstPointerNull(i8ptr);
    LLVMIntPredicate pred = (binary->operator == TOKEN_EQ) ? LLVMIntEQ : LLVMIntNE;
    LLVMValueRef vt_cmp   = LLVMBuildICmp(codegen->builder, pred, vt, null_ptr, "iface_vtcmp");
    LLVMValueRef data_cmp = LLVMBuildICmp(codegen->builder, pred, data, null_ptr, "iface_datacmp");
    // == nil: both words null (AND). != nil: either non-null (OR) — De
    // Morgan of the == form, so the two operators stay consistent.
    LLVMValueRef value = (binary->operator == TOKEN_EQ)
        ? LLVMBuildAnd(codegen->builder, vt_cmp, data_cmp, "iface_niseq")
        : LLVMBuildOr(codegen->builder, vt_cmp, data_cmp, "iface_nisne");

    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    value_info_free(iv);
    *result = value_info_new(NULL, value, bool_type);
    return true;
}

// The two loaded operands of a comparison with a nullable side, and the types that
// the checker recorded for them before codegen evaluated them.
typedef struct {
    ValueInfo* lv;
    ValueInfo* rv;
    Type* lt;
    Type* rt;
} NullableCompare;

// ?a == ?b. Returns the i1, or NULL after a message.
static LLVMValueRef codegen_nullable_pair_eq(CodeGenerator* codegen, const NullableCompare* c,
                                             const ASTNode* expr) {
    LLVMValueRef l_null = codegen_check_nullable_null(codegen, c->lv->llvm_value);
    LLVMValueRef r_null = codegen_check_nullable_null(codegen, c->rv->llvm_value);
    LLVMValueRef l_payload = LLVMBuildExtractValue(codegen->builder, c->lv->llvm_value, 1, "nulleq.lpayload");
    LLVMValueRef r_payload = LLVMBuildExtractValue(codegen->builder, c->rv->llvm_value, 1, "nulleq.rpayload");
    Type* l_base = c->lt->data.nullable.base_type;
    Type* r_base = c->rt->data.nullable.base_type;

    binary_op_widen_narrower(codegen, &l_payload, type_is_signed(l_base),
                             &r_payload, type_is_signed(r_base));
    // Widening may have swapped which side is now the wider
    // LLVM type; either base's Goo kind is equally valid for
    // binary_op_nullable_payload_eq's kind dispatch (the checker
    // already required the same category).
    LLVMValueRef payload_eq = binary_op_nullable_payload_eq(codegen, l_base, l_payload, r_payload, expr);
    if (!payload_eq) { return NULL; }

    LLVMValueRef both_nil = LLVMBuildAnd(codegen->builder, l_null, r_null, "nulleq.bothnil");
    LLVMValueRef l_notnull = LLVMBuildNot(codegen->builder, l_null, "nulleq.lnotnull");
    LLVMValueRef r_notnull = LLVMBuildNot(codegen->builder, r_null, "nulleq.rnotnull");
    LLVMValueRef neither_nil = LLVMBuildAnd(codegen->builder, l_notnull, r_notnull, "nulleq.neithernil");
    LLVMValueRef value_eq = LLVMBuildAnd(codegen->builder, neither_nil, payload_eq, "nulleq.valueeq");
    return LLVMBuildOr(codegen->builder, both_nil, value_eq, "nulleq.result");
}

// T == ?b / ?a == T (mixed order, symmetric). Returns the i1, or NULL after a message.
static LLVMValueRef codegen_nullable_plain_eq(CodeGenerator* codegen, const NullableCompare* c,
                                              const ASTNode* expr) {
    const bool left_nullable = c->lt && type_is_nullable(c->lt);
    const ValueInfo* nv = left_nullable ? c->lv : c->rv;
    const ValueInfo* pv = left_nullable ? c->rv : c->lv;
    Type* nullable_type = left_nullable ? c->lt : c->rt;
    Type* plain_type = left_nullable ? c->rt : c->lt;
    Type* payload_type = nullable_type->data.nullable.base_type;

    LLVMValueRef n_null = codegen_check_nullable_null(codegen, nv->llvm_value);
    LLVMValueRef n_payload = LLVMBuildExtractValue(codegen->builder, nv->llvm_value, 1, "nulleq.npayload");
    LLVMValueRef p_value = pv->llvm_value;

    binary_op_widen_narrower(codegen, &n_payload, type_is_signed(payload_type),
                             &p_value, plain_type && type_is_signed(plain_type));

    LLVMValueRef payload_eq = binary_op_nullable_payload_eq(codegen, payload_type, n_payload, p_value, expr);
    if (!payload_eq) { return NULL; }

    LLVMValueRef n_notnull = LLVMBuildNot(codegen->builder, n_null, "nulleq.nnotnull");
    return LLVMBuildAnd(codegen->builder, n_notnull, payload_eq, "nulleq.result");
}

// ?a == ?b / T == ?b / ?a == T (T3, P2.5): tag-aware nullable equality,
// any operand order. Neither operand is a bare nil literal here (the
// check_nil_nullable already returned for that shape), so BOTH sides
// need evaluating — unlike in the nil-literal special cases, there is no "wrong LLVM shape" side to avoid touching.
// Semantics (checker-enforced, mirrored exactly):
//   ?a == ?b  =>  (both nil) || (neither nil && payload(a)==payload(b))
//   t == ?b   =>  !nil(b) && t == payload(b)      (symmetric for ?a==t)
// `!=` is computed as the negation of `==`, matching the design's
// "!= is the negation" rule and every other nil-comparison arm's
// want_equal-then-negate shape.
static bool check_nullable_equality(CodeGenerator* codegen, TypeChecker* checker,
                                    ASTNode* expr, ValueInfo** result) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    // Read the checker's recording (binary->{left,right}->node_type)
    // rather than re-invoking type_check_expression, mirroring the
    // CHANGE-TOGETHER invariant that codegen_binary_op_on applies to
    // `expr->node_type` itself (see the comment at its
    // `result_type = expr->node_type`). This isn't
    // optional here the way it's a hygiene nicety there: EVERY == / !=
    // in the program reaches this unconditional check (unlike the
    // nil-literal arms, which only re-check a side already known
    // non-literal from the AST shape), and type_check_literal
    // unconditionally resets a literal's node_type to its untyped
    // default on every call — re-invoking it here on an operand like
    // the `3` in `g != 3` (g float32) would silently undo the cross-kind
    // FLOAT32 adaptation type_check_binary_expr already stamped during
    // the one true pass, handing codegen_generate_literal a stale INT64
    // and producing a mismatched `fcmp float, i64` the LLVM verifier
    // rejects. node_type is guaranteed populated here: the whole
    // program type-checks before codegen ever runs.
    Type* lt = binary->left->node_type;
    Type* rt = binary->right->node_type;
    bool left_nullable = lt && type_is_nullable(lt);
    bool right_nullable = rt && type_is_nullable(rt);

    if (!left_nullable && !right_nullable) { return false; }
    *result = NULL;
    ValueInfo* lv = codegen_generate_expression(codegen, checker, binary->left);
    if (!lv) { return true; }
    if (lv->is_lvalue && lv->goo_type) {
        LLVMTypeRef llt = codegen_type_to_llvm(codegen, lv->goo_type);
        if (llt) {
            lv->llvm_value = LLVMBuildLoad2(codegen->builder, llt, lv->llvm_value, "nulleq.lload");
            lv->is_lvalue = 0;
        }
    }
    ValueInfo* rv = codegen_generate_expression(codegen, checker, binary->right);
    if (!rv) { value_info_free(lv); return true; }
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rlt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rlt) {
            rv->llvm_value = LLVMBuildLoad2(codegen->builder, rlt, rv->llvm_value, "nulleq.rload");
            rv->is_lvalue = 0;
        }
    }

    const NullableCompare operands = {lv, rv, lt, rt};
    LLVMValueRef eq_result = left_nullable && right_nullable
        ? codegen_nullable_pair_eq(codegen, &operands, expr)
        : codegen_nullable_plain_eq(codegen, &operands, expr);
    if (!eq_result) { value_info_free(lv); value_info_free(rv); return true; }

    LLVMValueRef value = (binary->operator == TOKEN_EQ)
        ? eq_result
        : LLVMBuildNot(codegen->builder, eq_result, "nulleq.ne");

    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    value_info_free(lv);
    value_info_free(rv);
    *result = value_info_new(NULL, value, bool_type);
    return true;
}

// The forms of == and != that do not evaluate both operands as plain values. The
// order is part of the behaviour: a nil literal is tested before the nullable form.
static bool check_equality_form(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                ValueInfo** result) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    return check_nil_nullable(codegen, checker, binary, result) ||
        check_nil_funcval(codegen, checker, binary, result) ||
        check_nil_reference(codegen, checker, binary, result) ||
        check_nil_interface(codegen, checker, binary, result) ||
        check_nullable_equality(codegen, checker, expr, result);
}

// P1-5: short-circuit && / ||. Must run BEFORE the eager operand generation of
// codegen_generate_binary_expr — the whole point is that the right operand is
// only evaluated when the result isn't already determined by the left.
//   a && b  ≡  a ? b : false
//   a || b  ≡  a ? true : b
static ValueInfo* codegen_generate_short_circuit(CodeGenerator* codegen, TypeChecker* checker,
                                                 BinaryExprNode* binary) {
    int is_and = (binary->operator == TOKEN_AND);

    // Evaluate the left operand to an i1.
    ValueInfo* lv = codegen_generate_expression(codegen, checker, binary->left);
    if (!lv) { return NULL; }
    if (lv->is_lvalue && lv->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, lv->goo_type);
        if (lt) {
            lv->llvm_value = LLVMBuildLoad2(codegen->builder, lt, lv->llvm_value, "lval");
            lv->is_lvalue = 0;
        }
    }
    LLVMValueRef lbool = lv->llvm_value;
    value_info_free(lv);

    // Capture the block the conditional branch lives in: it is the
    // PHI predecessor for the short-circuit value.
    LLVMBasicBlockRef entry_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMBasicBlockRef rhs_bb = codegen_create_block(codegen, is_and ? "and.rhs" : "or.rhs");
    LLVMBasicBlockRef merge_bb = codegen_create_block(codegen, is_and ? "and.merge" : "or.merge");

    // && : left true -> evaluate rhs; left false -> merge (result false).
    // || : left true -> merge (result true); left false -> evaluate rhs.
    if (is_and) {
        LLVMBuildCondBr(codegen->builder, lbool, rhs_bb, merge_bb);
    } else {
        LLVMBuildCondBr(codegen->builder, lbool, merge_bb, rhs_bb);
    }

    // rhs block: evaluate the right operand (only reached when needed).
    codegen_set_insert_point(codegen, rhs_bb);
    ValueInfo* rv = codegen_generate_expression(codegen, checker, binary->right);
    if (!rv) { return NULL; }
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) {
            rv->llvm_value = LLVMBuildLoad2(codegen->builder, rt, rv->llvm_value, "rval");
            rv->is_lvalue = 0;
        }
    }
    LLVMValueRef rbool = rv->llvm_value;
    value_info_free(rv);
    // The rhs may itself have introduced blocks (nested &&/||, calls);
    // the PHI predecessor is wherever rhs evaluation actually ended.
    LLVMBasicBlockRef rhs_end_bb = LLVMGetInsertBlock(codegen->builder);
    LLVMBuildBr(codegen->builder, merge_bb);

    // merge: phi over the short-circuit constant and the rhs value.
    codegen_set_insert_point(codegen, merge_bb);
    LLVMTypeRef i1 = LLVMInt1TypeInContext(codegen->context);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, i1, is_and ? "and.sc" : "or.sc");
    LLVMValueRef sc_const = LLVMConstInt(i1, is_and ? 0 : 1, 0);
    LLVMValueRef in_vals[2] = { sc_const, rbool };
    LLVMBasicBlockRef in_blocks[2] = { entry_bb, rhs_end_bb };
    LLVMAddIncoming(phi, in_vals, in_blocks, 2);

    return value_info_new(NULL, phi, type_checker_get_builtin(checker, TYPE_BOOL));
}
#endif

ValueInfo* codegen_generate_binary_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_BINARY_EXPR) return NULL;
    
    BinaryExprNode* binary = (BinaryExprNode*)expr;

    if (token_compound_base(binary->operator) != TOKEN_UNKNOWN) {
        return codegen_generate_compound_assign(codegen, checker, expr);
    }

    if (binary->operator == TOKEN_ASSIGN) {
        return codegen_generate_assign(codegen, checker, expr);
    }

    // Special handling for channel send (<-)
    if (binary->operator == TOKEN_ARROW) {
        return codegen_generate_channel_send(codegen, checker, expr);
    }

    if (binary->operator == TOKEN_EQ || binary->operator == TOKEN_NE) {
        ValueInfo* result = NULL;
        if (check_equality_form(codegen, checker, expr, &result)) { return result; }
    }

    if (binary->operator == TOKEN_AND || binary->operator == TOKEN_OR) {
        return codegen_generate_short_circuit(codegen, checker, binary);
    }

    // Generate left and right operands
    ValueInfo* left_val = codegen_generate_expression(codegen, checker, binary->left);
    if (!left_val) return NULL;

    // Auto-load any lvalue (selector / index / parameter / var read)
    // before using it as a value. codegen_generate_identifier loads
    // automatically; codegen_generate_selector_expr returns the field
    // address as an lvalue so it can also serve assignment targets,
    // which means binary_expr (and similar consumers) have to
    // dereference it themselves to get the actual scalar value.
    if (left_val->is_lvalue && left_val->goo_type) {
        LLVMTypeRef lt = codegen_type_to_llvm(codegen, left_val->goo_type);
        if (lt) {
            left_val->llvm_value = LLVMBuildLoad2(codegen->builder, lt, left_val->llvm_value, "lval");
            left_val->is_lvalue = 0;
        }
    }

    return codegen_binary_op_on(codegen, checker, expr, binary->operator, left_val);
#endif
}
#if LLVM_AVAILABLE

// Evaluates the right operand and fits the widths of literals and floats. Returns
// NULL after a message. Does not consume `left_val`.
static ValueInfo* codegen_binary_right_operand(CodeGenerator* codegen, TypeChecker* checker,
                                               BinaryExprNode* binary, ValueInfo* left_val,
                                               TokenType op) {
    ValueInfo* right_val = codegen_generate_expression(codegen, checker, binary->right);
    if (!right_val) { return NULL; }
    right_val->goo_type = codegen_instance_type(codegen, right_val->goo_type);

    // Auto-load the right operand too: a selector/index lvalue (e.g. the `p.y`
    // in `p.x + p.y`) returns the field address, so it must be dereferenced to
    // the scalar value before the binary op — mirroring the left operand above.
    if (right_val->is_lvalue && right_val->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, right_val->goo_type);
        if (rt) {
            right_val->llvm_value = LLVMBuildLoad2(codegen->builder, rt, right_val->llvm_value, "rval");
            right_val->is_lvalue = 0;
        }
    }

    // M3: reconcile an int literal operand's width to the other operand's
    // type so e.g. `int64_var == -1` compares i64-to-i64, not i64-to-i32.
    // The count of a shift has a type of its own (issue #582).
    const bool is_shift = op == TOKEN_LSHIFT || op == TOKEN_RSHIFT;
    if (!is_shift) {
        binary_op_fit_int_literal(codegen, binary->left, left_val,
                                  binary->right, right_val);
    }

    // Float analogue: reconcile float32/float64 operand widths (untyped
    // literal adapts to typed operand; typed-vs-typed extends the narrower)
    // so e.g. `g == 2.5` (g float32) compares float-to-float, not
    // float-to-double.
    binary_op_fit_float_widths(codegen, binary->left, left_val,
                               binary->right, right_val);
    return right_val;
}

// The two operands of a binary operation. The `_llvm` values start as the values
// of the operands, and the width steps replace them. `count_in_range` is set only
// for a shift of integers.
typedef struct {
    ValueInfo* left_val;
    ValueInfo* right_val;
    LLVMValueRef left_llvm;
    LLVMValueRef right_llvm;
    LLVMValueRef count_in_range;
    TokenType op;
} BinaryOperands;

// Go: a NEGATIVE shift count is a runtime panic ("runtime error:
// negative shift amount"), distinct from an in-range-but-huge count
// (which saturates — the width guard in the operator switch).
// Checked on the ORIGINAL count value BEFORE the width coercion of
// codegen_shift_count: the coercion zero-extends narrower counts and truncates
// wider ones, both of which destroy the sign bit this check needs.
// Only a SIGNED count type can be negative; unsigned counts skip the
// check entirely (zero extra IR). A count that is a compile-time
// NON-NEGATIVE constant also skips it (the common `x << 3` shape
// stays guard-free; constant NEGATIVE counts are rejected at compile
// time by the checker, so codegen never sees them — the guard here
// is the runtime-value path).
static void codegen_check_negative_shift(CodeGenerator* codegen, const Type* count_type,
                                         LLVMValueRef right_llvm) {
    if (!count_type || !type_is_signed(count_type) ||
        (LLVMIsAConstantInt(right_llvm) && LLVMConstIntGetSExtValue(right_llvm) >= 0)) {
        return;
    }
    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
    if (!panic_fn) { return; }
    LLVMValueRef zero_c = LLVMConstInt(LLVMTypeOf(right_llvm), 0, 0);
    LLVMValueRef isneg = LLVMBuildICmp(codegen->builder, LLVMIntSLT,
                                       right_llvm, zero_c, "shneg");
    LLVMBasicBlockRef panic_bb = codegen_create_block(codegen, "shneg.panic");
    LLVMBasicBlockRef cont_bb = codegen_create_block(codegen, "shneg.cont");
    LLVMBuildCondBr(codegen->builder, isneg, panic_bb, cont_bb);
    codegen_set_insert_point(codegen, panic_bb);
    LLVMValueRef msg = LLVMBuildGlobalStringPtr(codegen->builder,
        "runtime error: negative shift amount", "shneg_msg");
    LLVMValueRef pargs[1] = { msg };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn),
                   panic_fn, pargs, 1, "");
    LLVMBuildUnreachable(codegen->builder);
    codegen_set_insert_point(codegen, cont_bb);
}

// A shift requires both operands to share an LLVM integer width, but Go
// allows the count to have any integer type (and Goo's uint is 32-bit while
// the shifted value is often 64-bit, e.g. bits.RotateLeft64's `x >> s`).
// Coerce the count to the shifted value's width — zero-extend or truncate,
// a shift count is non-negative — so the shift verifies.
static void codegen_shift_count(CodeGenerator* codegen, BinaryOperands* ops) {
    LLVMValueRef right_llvm = ops->right_llvm;
    codegen_check_negative_shift(codegen, ops->right_val->goo_type, right_llvm);
    unsigned lw = LLVMGetIntTypeWidth(LLVMTypeOf(ops->left_llvm));
    unsigned rw = LLVMGetIntTypeWidth(LLVMTypeOf(right_llvm));
    // Compare BEFORE the truncation: a count of 256 is 0 in 8 bits. Each
    // integer type of a count can hold the largest width, 64.
    GOO_ASSERT(rw >= 8U && lw <= 64U);
    ops->count_in_range = LLVMBuildICmp(codegen->builder, LLVMIntULT, right_llvm,
                                       LLVMConstInt(LLVMTypeOf(right_llvm), lw, 0), "sh.inrange");
    if (rw < lw) {
        ops->right_llvm = LLVMBuildZExt(codegen->builder, right_llvm,
                                        LLVMTypeOf(ops->left_llvm), "shcnt.zext");
    } else if (rw > lw) {
        ops->right_llvm = LLVMBuildTrunc(codegen->builder, right_llvm,
                                         LLVMTypeOf(ops->left_llvm), "shcnt.trunc");
    }
}

// Other integer binary ops (arithmetic, bitwise, comparison) require both
// operands at the same LLVM width. A mixed-width integer expression can
// survive type checking (the checker's result type is the wider operand) —
// e.g. `x & (m3 & m)` with a uint32 x and an int64 const mask in
// bits.ReverseBytes32. Widen the narrower operand to the wider, extending by
// ITS OWN signedness (sext signed / zext unsigned). String `+` is untouched:
// a goo_string is a struct, not an integer LLVM type, so the guard skips it.
static void codegen_widen_operands(CodeGenerator* codegen, BinaryOperands* ops,
                                   const Type* result_type) {
    unsigned lw = LLVMGetIntTypeWidth(LLVMTypeOf(ops->left_llvm));
    unsigned rw = LLVMGetIntTypeWidth(LLVMTypeOf(ops->right_llvm));
    // For arithmetic/bitwise ops, reconcile BOTH operands to the RESULT
    // type's width, so the operation happens at the width Go computes it at.
    // This is load-bearing for multiply/subtract where a 64-bit vs 32-bit op
    // differs: the deBruijn hash `uint32(x&-x) * deBruijn32` must wrap mod
    // 2^32 even though the untyped const deBruijn32 is int64 here (the type
    // checker already types the result uint32). Comparisons are excluded —
    // their result is bool, so they keep the widen-narrower-to-wider rule.
    int is_cmp = (ops->op == TOKEN_EQ || ops->op == TOKEN_NE ||
                  ops->op == TOKEN_LT || ops->op == TOKEN_LE ||
                  ops->op == TOKEN_GT || ops->op == TOKEN_GE);
    unsigned target_w = 0;
    LLVMTypeRef target_t = NULL;
    if (!is_cmp && type_is_integer(result_type)) {
        target_t = codegen_type_to_llvm(codegen, result_type);
        if (target_t && LLVMGetTypeKind(target_t) == LLVMIntegerTypeKind) {
            target_w = LLVMGetIntTypeWidth(target_t);
        }
    }
    if (target_w == 0) { // comparison / non-integer result: widen to the wider
        target_w = (lw > rw) ? lw : rw;
        target_t = (lw > rw) ? LLVMTypeOf(ops->left_llvm) : LLVMTypeOf(ops->right_llvm);
    }
    if (lw != target_w) {
        int sgn = ops->left_val->goo_type && type_is_signed(ops->left_val->goo_type);
        ops->left_llvm = (lw > target_w)
            ? LLVMBuildTrunc(codegen->builder, ops->left_llvm, target_t, "binl.trunc")
            : (sgn ? LLVMBuildSExt(codegen->builder, ops->left_llvm, target_t, "binl.sext")
                   : LLVMBuildZExt(codegen->builder, ops->left_llvm, target_t, "binl.zext"));
    }
    if (rw != target_w) {
        int sgn = ops->right_val->goo_type && type_is_signed(ops->right_val->goo_type);
        ops->right_llvm = (rw > target_w)
            ? LLVMBuildTrunc(codegen->builder, ops->right_llvm, target_t, "binr.trunc")
            : (sgn ? LLVMBuildSExt(codegen->builder, ops->right_llvm, target_t, "binr.sext")
                   : LLVMBuildZExt(codegen->builder, ops->right_llvm, target_t, "binr.zext"));
    }
}

// Each function below gives false after it reported a message. It gives true with
// `*result` not changed when the operator does not apply to the type.
static bool codegen_string_concat(CodeGenerator* codegen, ASTNode* expr,
                                  const BinaryOperands* ops, LLVMValueRef* result) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    // String concatenation (P3-3): both operands are goo_string_t
    // values (16-byte {data, len} structs passed by value); call
    // the runtime fn and return its goo_string_t result.
    LLVMValueRef concat_fn = LLVMGetNamedFunction(codegen->module, "goo_string_concat");
    if (!concat_fn) {
        codegen_error(codegen, expr->pos, "goo_string_concat not found in module");
        return false;
    }
    LLVMValueRef cargs[] = { ops->left_llvm, ops->right_llvm };
    *result = LLVMBuildCall2(codegen->builder,
                            LLVMGlobalGetValueType(concat_fn), concat_fn,
                            cargs, 2, "strconcat");
    // AFTER the call, never before: goo_string_concat reads both
    // operands' bytes, so a release emitted first would free a
    // buffer it is about to copy from.
    codegen_release_temp_concat_operand(codegen, binary->left, ops->left_llvm);
    codegen_release_temp_concat_operand(codegen, binary->right, ops->right_llvm);
    return true;
}

static bool codegen_binary_arithmetic(CodeGenerator* codegen, ASTNode* expr,
                                      const BinaryOperands* ops, LLVMValueRef* result) {
    switch (ops->op) {
        case TOKEN_PLUS:
            if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
                return codegen_string_concat(codegen, expr, ops, result);
            }
            if (type_is_integer(ops->left_val->goo_type)) {
                *result = LLVMBuildAdd(codegen->builder, ops->left_llvm, ops->right_llvm, "add");
            } else if (type_is_float(ops->left_val->goo_type)) {
                *result = LLVMBuildFAdd(codegen->builder, ops->left_llvm, ops->right_llvm, "fadd");
            }
            break;
        case TOKEN_MINUS:
            if (type_is_integer(ops->left_val->goo_type)) {
                *result = LLVMBuildSub(codegen->builder, ops->left_llvm, ops->right_llvm, "sub");
            } else if (type_is_float(ops->left_val->goo_type)) {
                *result = LLVMBuildFSub(codegen->builder, ops->left_llvm, ops->right_llvm, "fsub");
            }
            break;
        case TOKEN_MULTIPLY:
            if (type_is_integer(ops->left_val->goo_type)) {
                *result = LLVMBuildMul(codegen->builder, ops->left_llvm, ops->right_llvm, "mul");
            } else if (type_is_float(ops->left_val->goo_type)) {
                *result = LLVMBuildFMul(codegen->builder, ops->left_llvm, ops->right_llvm, "fmul");
            }
            break;
        case TOKEN_DIVIDE:
            if (type_is_integer(ops->left_val->goo_type)) {
                binary_op_check_divisor(codegen, ops->right_llvm, expr); // P1-7
                if (type_is_signed(ops->left_val->goo_type)) {
                    *result = binary_op_signed_divrem(codegen, ops->left_llvm, ops->right_llvm, true);
                } else {
                    *result = LLVMBuildUDiv(codegen->builder, ops->left_llvm, ops->right_llvm, "udiv");
                }
            } else if (type_is_float(ops->left_val->goo_type)) {
                *result = LLVMBuildFDiv(codegen->builder, ops->left_llvm, ops->right_llvm, "fdiv");
            }
            break;
        case TOKEN_MODULO:
            if (type_is_integer(ops->left_val->goo_type)) {
                binary_op_check_divisor(codegen, ops->right_llvm, expr); // P1-7
                if (type_is_signed(ops->left_val->goo_type)) {
                    *result = binary_op_signed_divrem(codegen, ops->left_llvm, ops->right_llvm, false);
                } else {
                    *result = LLVMBuildURem(codegen->builder, ops->left_llvm, ops->right_llvm, "urem");
                }
            }
            break;
        default:
            break;
    }
    return true;
}

static bool codegen_binary_equal(CodeGenerator* codegen, TypeChecker* checker,
                                 const ASTNode* expr, const BinaryOperands* ops,
                                 LLVMValueRef* result) {
    if (type_is_integer(ops->left_val->goo_type)) {
        *result = LLVMBuildICmp(codegen->builder, LLVMIntEQ, ops->left_llvm, ops->right_llvm, "eq");
    } else if (type_is_float(ops->left_val->goo_type)) {
        *result = LLVMBuildFCmp(codegen->builder, LLVMRealOEQ, ops->left_llvm, ops->right_llvm, "feq");
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_BOOL) {
        // P1-3: bools are i1 — integer-equality is the right lowering.
        *result = LLVMBuildICmp(codegen->builder, LLVMIntEQ, ops->left_llvm, ops->right_llvm, "booleq");
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
        // P1-1: string value equality via goo_string_eq (returns i32
        // 0/1); convert to i1 with `!= 0` (true iff equal).
        *result = binary_op_string_eq(codegen, ops->left_llvm, ops->right_llvm,
                                     /*want_equal=*/1, expr);
        if (!*result) { return false; }
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRUCT) {
        *result = binary_op_struct_eq(codegen, checker, ops->left_val->goo_type,
                                     ops->left_llvm, ops->right_llvm, 1, expr->pos);
    } else if (ops->left_val->goo_type &&
               (ops->left_val->goo_type->kind == TYPE_POINTER ||
                ops->left_val->goo_type->kind == TYPE_CHANNEL)) {
        // Reference identity (F2 follow-up to P2.2): two non-nil
        // pointers or two non-nil channels compare by address. Reached
        // only when neither operand is a nil literal (check_nil_reference
        // already returned for that case). Under LLVM's opaque-pointer model
        // every pointer/chan VALUE is already a bare `ptr` regardless of pointee/element
        // type (see codegen_get_pointer_type / codegen_get_channel_type),
        // so a direct icmp on the already-loaded operands suffices —
        // no field extraction needed (unlike slice, which is a
        // {ptr,len,cap} struct and stays nil-only comparable).
        *result = LLVMBuildICmp(codegen->builder, LLVMIntEQ, ops->left_llvm, ops->right_llvm, "refeq");
    }
    return true;
}

static bool codegen_binary_not_equal(CodeGenerator* codegen, TypeChecker* checker,
                                     const ASTNode* expr, const BinaryOperands* ops,
                                     LLVMValueRef* result) {
    if (type_is_integer(ops->left_val->goo_type)) {
        *result = LLVMBuildICmp(codegen->builder, LLVMIntNE, ops->left_llvm, ops->right_llvm, "ne");
    } else if (type_is_float(ops->left_val->goo_type)) {
        // Go: x != y is true when either operand is NaN, so the
        // predicate is unordered-or-not-equal (une), not one.
        *result = LLVMBuildFCmp(codegen->builder, LLVMRealUNE, ops->left_llvm, ops->right_llvm, "fne");
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_BOOL) {
        // P1-3: bool inequality.
        *result = LLVMBuildICmp(codegen->builder, LLVMIntNE, ops->left_llvm, ops->right_llvm, "boolne");
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
        // P1-1: string inequality — true iff goo_string_eq == 0.
        *result = binary_op_string_eq(codegen, ops->left_llvm, ops->right_llvm,
                                     /*want_equal=*/0, expr);
        if (!*result) { return false; }
    } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRUCT) {
        *result = binary_op_struct_eq(codegen, checker, ops->left_val->goo_type,
                                     ops->left_llvm, ops->right_llvm, 0, expr->pos);
    } else if (ops->left_val->goo_type &&
               (ops->left_val->goo_type->kind == TYPE_POINTER ||
                ops->left_val->goo_type->kind == TYPE_CHANNEL)) {
        // Reference identity, inequality direction — see
        // codegen_binary_equal for the full rationale; same lowering,
        // opposite predicate.
        *result = LLVMBuildICmp(codegen->builder, LLVMIntNE, ops->left_llvm, ops->right_llvm, "refne");
    }
    return true;
}

static bool codegen_binary_less(CodeGenerator* codegen, const ASTNode* expr,
                                const BinaryOperands* ops, LLVMValueRef* result) {
    if (ops->op == TOKEN_LT) {
        if (type_is_integer(ops->left_val->goo_type)) {
            if (type_is_signed(ops->left_val->goo_type)) {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntSLT, ops->left_llvm, ops->right_llvm, "slt");
            } else {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntULT, ops->left_llvm, ops->right_llvm, "ult");
            }
        } else if (type_is_float(ops->left_val->goo_type)) {
            *result = LLVMBuildFCmp(codegen->builder, LLVMRealOLT, ops->left_llvm, ops->right_llvm, "flt");
        } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
            *result = binary_op_string_cmp(codegen, ops->left_llvm, ops->right_llvm, LLVMIntSLT, expr);
            if (!*result) { return false; }
        }
    } else {
        if (type_is_integer(ops->left_val->goo_type)) {
            if (type_is_signed(ops->left_val->goo_type)) {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntSLE, ops->left_llvm, ops->right_llvm, "sle");
            } else {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntULE, ops->left_llvm, ops->right_llvm, "ule");
            }
        } else if (type_is_float(ops->left_val->goo_type)) {
            *result = LLVMBuildFCmp(codegen->builder, LLVMRealOLE, ops->left_llvm, ops->right_llvm, "fle");
        } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
            *result = binary_op_string_cmp(codegen, ops->left_llvm, ops->right_llvm, LLVMIntSLE, expr);
            if (!*result) { return false; }
        }
    }
    return true;
}

static bool codegen_binary_greater(CodeGenerator* codegen, const ASTNode* expr,
                                   const BinaryOperands* ops, LLVMValueRef* result) {
    if (ops->op == TOKEN_GT) {
        if (type_is_integer(ops->left_val->goo_type)) {
            if (type_is_signed(ops->left_val->goo_type)) {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntSGT, ops->left_llvm, ops->right_llvm, "sgt");
            } else {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntUGT, ops->left_llvm, ops->right_llvm, "ugt");
            }
        } else if (type_is_float(ops->left_val->goo_type)) {
            *result = LLVMBuildFCmp(codegen->builder, LLVMRealOGT, ops->left_llvm, ops->right_llvm, "fgt");
        } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
            *result = binary_op_string_cmp(codegen, ops->left_llvm, ops->right_llvm, LLVMIntSGT, expr);
            if (!*result) { return false; }
        }
    } else {
        if (type_is_integer(ops->left_val->goo_type)) {
            if (type_is_signed(ops->left_val->goo_type)) {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntSGE, ops->left_llvm, ops->right_llvm, "sge");
            } else {
                *result = LLVMBuildICmp(codegen->builder, LLVMIntUGE, ops->left_llvm, ops->right_llvm, "uge");
            }
        } else if (type_is_float(ops->left_val->goo_type)) {
            *result = LLVMBuildFCmp(codegen->builder, LLVMRealOGE, ops->left_llvm, ops->right_llvm, "fge");
        } else if (ops->left_val->goo_type && ops->left_val->goo_type->kind == TYPE_STRING) {
            *result = binary_op_string_cmp(codegen, ops->left_llvm, ops->right_llvm, LLVMIntSGE, expr);
            if (!*result) { return false; }
        }
    }
    return true;
}

// Go defines shift by count >= the operand's width as "shifted 1 bit
// at a time, n times" — which saturates to 0 (both directions,
// unsigned right shift) or to the sign (0 / -1, signed right shift).
// LLVM's shl/lshr/ashr are POISON for such a count, not 0 — a
// divergence that's invisible at -O0 (x86 shift instructions mask
// the count mod the operand width in hardware, so the poison value
// often happens to look right) but exploitable once real
// optimization passes run and assume in-range shifts (found via the
// P3.10 -O0/-O2 differential golden gate: math/bits Div64's s==0
// fast path does lo >> (64-s) == lo >> 64, corrupted only at -O2).
// Guard explicitly with select rather than relying on hardware
// wraparound. codegen_shift_count already coerced right_llvm to
// left_llvm's width, so a single same-width comparison suffices.
//
// A NEGATIVE count is a separate case, handled separately: it panics
// at runtime ("runtime error: negative shift amount") rather than
// saturating. codegen_check_negative_shift emits that guard before the
// width coercion, on the count's original (uncoerced, sign-preserving)
// value — by the time control reaches here, any negative count has
// already been caught, so the ULT comparison below only ever needs
// to distinguish in-range from huge-but-non-negative.
static bool codegen_binary_shift(CodeGenerator* codegen, const BinaryOperands* ops,
                                 LLVMValueRef* result) {
    GOO_ASSERT(ops->count_in_range != NULL);
    LLVMTypeRef shty = LLVMTypeOf(ops->left_llvm);
    if (ops->op == TOKEN_LSHIFT) {
        LLVMValueRef raw = LLVMBuildShl(codegen->builder, ops->left_llvm, ops->right_llvm, "shl");
        *result = LLVMBuildSelect(codegen->builder, ops->count_in_range, raw,
                                 LLVMConstInt(shty, 0, 0), "shl.guarded");
    } else {
        unsigned width = LLVMGetIntTypeWidth(shty);
        if (type_is_signed(ops->left_val->goo_type)) {
            LLVMValueRef raw = LLVMBuildAShr(codegen->builder, ops->left_llvm, ops->right_llvm, "ashr");
            // Out-of-range saturates to the sign fill (0 or -1), exactly
            // what ashr by width-1 produces — and width-1 is always a
            // valid, non-poison shift amount.
            LLVMValueRef sat = LLVMBuildAShr(codegen->builder, ops->left_llvm,
                                             LLVMConstInt(shty, width - 1, 0), "ashr.sat");
            *result = LLVMBuildSelect(codegen->builder, ops->count_in_range, raw, sat, "ashr.guarded");
        } else {
            LLVMValueRef raw = LLVMBuildLShr(codegen->builder, ops->left_llvm, ops->right_llvm, "lshr");
            *result = LLVMBuildSelect(codegen->builder, ops->count_in_range, raw,
                                     LLVMConstInt(shty, 0, 0), "lshr.guarded");
        }
    }
    return true;
}

// Whether this is `==` or `!=` with an interface on one side or on both.
static bool compares_interfaces(const BinaryOperands* ops) {
    const Type* left = ops->left_val->goo_type;
    const Type* right = ops->right_val->goo_type;
    return (ops->op == TOKEN_EQ || ops->op == TOKEN_NE) && left && right &&
           (left->kind == TYPE_INTERFACE || right->kind == TYPE_INTERFACE);
}

// Generate the operation from the operator and the types. Gives false after a
// message, and `*result` stays NULL when no operation applies.
static bool codegen_apply_operator(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   const BinaryOperands* ops, LLVMValueRef* result) {
    if (compares_interfaces(ops)) {
        LLVMValueRef equal = codegen_interface_equal(codegen, checker, ops->left_val,
                                                     ops->right_val, expr->pos);
        if (!equal) { return false; }
        *result = (ops->op == TOKEN_EQ) ? equal : LLVMBuildNot(codegen->builder, equal, "ifne");
        return true;
    }
    switch (ops->op) {
        // Arithmetic operators
        case TOKEN_PLUS:
        case TOKEN_MINUS:
        case TOKEN_MULTIPLY:
        case TOKEN_DIVIDE:
        case TOKEN_MODULO:
            return codegen_binary_arithmetic(codegen, expr, ops, result);

        // Comparison operators
        case TOKEN_EQ:
            return codegen_binary_equal(codegen, checker, expr, ops, result);
        case TOKEN_NE:
            return codegen_binary_not_equal(codegen, checker, expr, ops, result);
        case TOKEN_LT:
        case TOKEN_LE:
            return codegen_binary_less(codegen, expr, ops, result);
        case TOKEN_GT:
        case TOKEN_GE:
            return codegen_binary_greater(codegen, expr, ops, result);

        // Logical operators: handled by codegen_generate_short_circuit, which
        // returns before this switch. These cases are unreachable;
        // keep them defensive so a future refactor can't silently fall back
        // to eager (non-short-circuiting) And/Or.
        case TOKEN_AND:
        case TOKEN_OR:
            codegen_error(codegen, expr->pos,
                          "internal: && / || must be lowered by the short-circuit path");
            return false;

        // Bitwise operators
        case TOKEN_BIT_AND:
            *result = LLVMBuildAnd(codegen->builder, ops->left_llvm, ops->right_llvm, "bitand");
            break;

        case TOKEN_AND_NOT: {
            // Go bit-clear `a &^ b` == `a & ~b`.
            LLVMValueRef notr = LLVMBuildNot(codegen->builder, ops->right_llvm, "andnot_not");
            *result = LLVMBuildAnd(codegen->builder, ops->left_llvm, notr, "andnot");
            break;
        }

        case TOKEN_BIT_OR:
            *result = LLVMBuildOr(codegen->builder, ops->left_llvm, ops->right_llvm, "bitor");
            break;
            
        case TOKEN_BIT_XOR:
            *result = LLVMBuildXor(codegen->builder, ops->left_llvm, ops->right_llvm, "xor");
            break;

        case TOKEN_LSHIFT:
        case TOKEN_RSHIFT:
            return codegen_binary_shift(codegen, ops, result);

        default:
            codegen_error(codegen, expr->pos, "Unsupported binary operator");
            return false;
    }
    return true;
}

// The value of a binary operation, or NULL after a message.
static ValueInfo* codegen_binary_result(CodeGenerator* codegen, const ASTNode* expr,
                                        LLVMValueRef result, Type* result_type) {
    if (!result) {
        codegen_error(codegen, expr->pos, "Failed to generate binary operation");
        return NULL;
    }

    // CHANGE-TOGETHER (task 2, checker/codegen hygiene): this USED TO be a
    // silent "composite cross-kind self-correction" that overwrote
    // `result_type`'s CATEGORY (int vs float32 vs float64) from the actual
    // LLVM value's type kind whenever they disagreed. It existed because the
    // old `result_type` came from a REDUNDANT re-check of `expr` (see the
    // comment at `result_type` in codegen_binary_op_on) that ran AFTER operands
    // were already built — for a fully-int-rooted sub-expression like the `1+2`
    // in `(1+2) * g` (g float32), that isolated re-check lost the outer
    // cross-kind context and re-derived plain INT64 for a node the first,
    // real checker pass had stamped FLOAT32, while `result` itself (built
    // from operands read with the FLOAT32 stamp before the re-check ran)
    // genuinely was a float register — a category-only mismatch between
    // `result_type` and `result`.
    //
    // With that re-check gone, `result_type` IS `expr->node_type` —
    // the SAME single-pass recording that drove codegen_generate_literal's
    // operand emission — so this mismatch has no known
    // mechanism left to produce it: verified empirically (temporarily
    // reinstrumented, locally, not committed) that this branch fires ZERO
    // times post-swap across the full 188-probe golden suite, including the
    // exact #102 shapes (`(1+2)*g`, `(1+1)+0.5`) that used to trip it twice
    // per binop_stamp_probe run under the old (re-check) mechanism. Demoted
    // from a silent correction to a loud defensive check: reaching this
    // branch now means the checker's recorded category and the LLVM value
    // codegen actually built have diverged — an invariant violation (e.g. a
    // future regression reintroducing a re-check, or a bug in the
    // untyped-operand adapters) that deserves a compiler-bug error, not a
    // silent second guess.
    if (!type_is_float(result_type)) {
        LLVMTypeKind result_kind = LLVMGetTypeKind(LLVMTypeOf(result));
        if (result_kind == LLVMFloatTypeKind || result_kind == LLVMDoubleTypeKind) {
            codegen_error(codegen, expr->pos,
                          "internal: checker recorded a non-float result type "
                          "(%s) but codegen built a %s value -- compiler bug",
                          type_to_string(result_type),
                          result_kind == LLVMFloatTypeKind ? "float32" : "float64");
            return NULL;
        }
    }

    return value_info_new(NULL, result, result_type);
}

// `left op right`, where `expr` is a BinaryExprNode, `left_val` is the loaded
// value of its left operand, and the right operand is still to be evaluated.
// `op` is the operator to apply: for a compound assignment `x op= e` that is
// the base operator, and `left_val` is what x holds, so x is not evaluated
// again. Consumes `left_val`.
ValueInfo* codegen_binary_op_on(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                TokenType op, ValueInfo* left_val) {
    BinaryExprNode* binary = (BinaryExprNode*)expr;
    if (!left_val) { return NULL; }
    // In an instance of a generic function an operand can have the type T. The operator
    // selects its instruction by the type (signed, float, string), so it needs the type
    // argument. The checker's node_type stays T, because every instance reads that node.
    left_val->goo_type = codegen_instance_type(codegen, left_val->goo_type);
    ValueInfo* right_val = codegen_binary_right_operand(codegen, checker, binary, left_val, op);
    if (!right_val) {
        value_info_free(left_val);
        return NULL;
    }

    // CHANGE-TOGETHER (task 2, checker/codegen hygiene): read the checker's
    // recording instead of re-invoking it here. This USED TO be `Type*
    // result_type = type_check_binary_expr(checker, expr);` — a full
    // re-check, called AFTER left_val/right_val were already
    // generated. That ordering was the bug: type_check_literal
    // unconditionally overwrites a literal's node_type to its untyped
    // default (INT64/FLOAT64) on every call, so re-checking `expr`'s
    // children from scratch here clobbered any outer-context adaptation the
    // FIRST (real) checker pass had stamped on them — e.g. the `1+2` in
    // `(1+2) * g` (g float32): the outer `*` node's cross-kind adaptation
    // stamps `1+2` and its leaves FLOAT32 during the one true pass, but a
    // later isolated re-check of `1+2` alone (no visibility of sibling `g`)
    // re-derives plain INT64 and stomps that stamp back down (see #101/#102
    // review history, and expression_checker.c's invariant comment on
    // type_check_binary_expr). The checker always runs before codegen, so a
    // NULL recording here means a successful-return path there forgot to
    // set node_type — a compiler bug, not a user-facing error.
    Type* result_type = expr->node_type;
    if (!result_type) {
        codegen_error(codegen, expr->pos,
                      "internal: binary expression not typed by checker "
                      "(missing node_type) -- compiler bug");
        value_info_free(left_val);
        value_info_free(right_val);
        return NULL;
    }

    // The left operand decides the sign of the operation, and the width of a shift.
    // The width steps after this convert the width of the right operand.
    if (binary->takes_context_type) { binary_op_cast_operand(codegen, left_val, result_type); }

    BinaryOperands ops = {left_val, right_val, left_val->llvm_value, right_val->llvm_value,
                          NULL, op};
    if (LLVMGetTypeKind(LLVMTypeOf(ops.left_llvm)) == LLVMIntegerTypeKind &&
        LLVMGetTypeKind(LLVMTypeOf(ops.right_llvm)) == LLVMIntegerTypeKind) {
        if (op == TOKEN_LSHIFT || op == TOKEN_RSHIFT) {
            codegen_shift_count(codegen, &ops);
        } else {
            codegen_widen_operands(codegen, &ops, result_type);
        }
    }
    LLVMValueRef result = NULL;
    const bool applied = codegen_apply_operator(codegen, checker, expr, &ops, &result);
    value_info_free(left_val);
    value_info_free(right_val);
    if (!applied) { return NULL; }

    return codegen_binary_result(codegen, expr, result, result_type);
}
#endif

ValueInfo* codegen_generate_unary_expr(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_UNARY_EXPR) return NULL;
    
    UnaryExprNode* unary = (UnaryExprNode*)expr;
    
    // Special handling for channel receive
    if (unary->operator == TOKEN_ARROW) {
        return codegen_generate_channel_recv(codegen, checker, expr);
    }

    // &*e folds to e (Go parity, ADR 0001 carried Minor): no nil check at
    // the &* site and e is evaluated exactly once. The nil check is not
    // lost — it fires at whatever later dereferences the result. Must run
    // BEFORE the eager operand evaluation below, which would otherwise
    // recurse into the TOKEN_MULTIPLY case and fire the star-read nil
    // check, then re-evaluate the operand a second time via
    // codegen_emit_lvalue_address in the TOKEN_BIT_AND arm.
    if (unary->operator == TOKEN_BIT_AND && unary->operand &&
        unary->operand->type == AST_UNARY_EXPR &&
        ((UnaryExprNode*)unary->operand)->operator == TOKEN_MULTIPLY) {
        ASTNode* inner = ((UnaryExprNode*)unary->operand)->operand;
        ValueInfo* pv = codegen_generate_expression(codegen, checker, inner);
        if (!pv) return NULL;
        if (!pv->goo_type || pv->goo_type->kind != TYPE_POINTER) {
            codegen_error(codegen, expr->pos,
                          "Cannot take address of non-lvalue");
            value_info_free(pv);
            return NULL;
        }
        if (pv->is_lvalue) {
            LLVMTypeRef pt = codegen_type_to_llvm(codegen, pv->goo_type);
            if (pt) {
                pv->llvm_value = LLVMBuildLoad2(codegen->builder, pt,
                                                pv->llvm_value, "ptrld");
                pv->is_lvalue = 0;
            }
        }
        return pv;
    }

    // `&x` needs the storage of x and not its value. A read of x here would run
    // the calls in x (`&xs[f()]`) a second time. A struct literal has no storage,
    // so the TOKEN_BIT_AND arm below needs its value.
    if (unary->operator == TOKEN_BIT_AND && unary->operand &&
        unary->operand->type != AST_STRUCT_LITERAL) {
        const ValueInfo* addr = codegen_emit_lvalue_address(codegen, checker, unary->operand);
        if (!addr || !addr->is_lvalue) {
            codegen_error(codegen, expr->pos, "Cannot take address of non-lvalue");
            return NULL;
        }
        return value_info_new(NULL, addr->llvm_value, type_pointer(addr->goo_type));
    }

    // Generate operand
    ValueInfo* operand = codegen_generate_expression(codegen, checker, unary->operand);
    if (!operand) return NULL;
    
    // Get result type. A second check does not know the context of `-(1 << n)`, and it
    // would give the literals below the node their default type.
    Type* result_type = unary->takes_context_type ? operand->goo_type
                                                  : type_check_unary_expr(checker, expr);
    if (!result_type) {
        value_info_free(operand);
        return NULL;
    }
    
    LLVMValueRef result = NULL;
    LLVMValueRef operand_llvm = operand->llvm_value;
    // Auto-load an lvalue operand (bare field selector / index result) for
    // value-consuming operators: -x, !x, ^x, *x all need the VALUE. The
    // address-of case is excluded: only a struct literal gets here, and its
    // arm loads explicitly.
    if (unary->operator != TOKEN_BIT_AND && operand->is_lvalue && operand->goo_type) {
        LLVMTypeRef ot = codegen_type_to_llvm(codegen, operand->goo_type);
        if (ot) operand_llvm = LLVMBuildLoad2(codegen->builder, ot, operand_llvm, "unary_load");
    }

    switch (unary->operator) {
        case TOKEN_PLUS:
            // Unary plus is a no-op
            result = operand_llvm;
            break;
            
        case TOKEN_MINUS:
            if (type_is_integer(operand->goo_type)) {
                result = LLVMBuildNeg(codegen->builder, operand_llvm, "neg");
            } else if (type_is_float(operand->goo_type)) {
                result = LLVMBuildFNeg(codegen->builder, operand_llvm, "fneg");
            }
            break;
            
        case TOKEN_NOT:
            result = LLVMBuildNot(codegen->builder, operand_llvm, "not");
            break;

        case TOKEN_BIT_XOR:   // ^x  (Go bitwise complement)
        case TOKEN_BIT_NOT:   // ~x
            result = LLVMBuildNot(codegen->builder, operand_llvm, "bitnot");
            break;
            
        case TOKEN_MULTIPLY:
            // Dereference pointer. operand_llvm is the pointer value; the
            // pointee LLVM type comes from the goo type (LLVMGetElementType is
            // unusable under opaque pointers).
            if (operand->goo_type->kind == TYPE_POINTER) {
                codegen_emit_nil_check(codegen, operand_llvm, expr);
                LLVMTypeRef pointee = codegen_type_to_llvm(codegen, operand->goo_type->data.pointer.pointee_type);
                result = LLVMBuildLoad2(codegen->builder, pointee, operand_llvm, "deref");
            } else {
                codegen_error(codegen, expr->pos, "Cannot dereference non-pointer type");
                value_info_free(operand);
                return NULL;
            }
            break;

        case TOKEN_BIT_AND: {
            // &StructType{...}: Go's addressable-rvalue special case. The
            // literal has no storage — give it leaked heap storage
            // (goo_alloc, the same lifetime model as escaping locals in
            // function_codegen.c) and yield the pointer. The generic
            // operand generation above already produced the aggregate
            // value; reuse it rather than re-generating (re-generation
            // would double-evaluate side effects in field expressions).
            if (unary->operand->type == AST_STRUCT_LITERAL &&
                operand->goo_type && operand->goo_type->kind == TYPE_STRUCT) {
                LLVMTypeRef struct_llvm = codegen_type_to_llvm(codegen, operand->goo_type);
                if (!struct_llvm) {
                    codegen_error(codegen, expr->pos, "&literal: cannot lower struct type");
                    value_info_free(operand);
                    return NULL;
                }
                LLVMValueRef lit_val = operand_llvm;
                if (operand->is_lvalue) {
                    lit_val = LLVMBuildLoad2(codegen->builder, struct_llvm,
                                             lit_val, "addr_lit_load");
                }
                LLVMValueRef size = LLVMSizeOf(struct_llvm);
                LLVMValueRef heap_ptr = codegen_emit_alloc(codegen, size, ALLOC_KIND_DEFAULT, expr);
                codegen_build_store(codegen, lit_val, heap_ptr);
                result = heap_ptr;
                result_type = type_pointer(operand->goo_type);
                break;
            }
            codegen_error(codegen, expr->pos, "Cannot take address of non-lvalue");
            value_info_free(operand);
            return NULL;
        }
            
        default:
            codegen_error(codegen, expr->pos, "Unsupported unary operator");
            value_info_free(operand);
            return NULL;
    }
    
    value_info_free(operand);
    
    if (!result) {
        codegen_error(codegen, expr->pos, "Failed to generate unary operation");
        return NULL;
    }
    
    return value_info_new(NULL, result, result_type);
#endif
}
