#include "src/codegen/binary_ops.h"

#include "goo_assert.h"
#include "src/codegen/coerce.h"
#include "src/codegen/equality.h"
#include "types.h"

// Widen (sign-extend) or truncate an integer value to a target LLVM type.
// Signed: Goo int literals are signed, so widening sign-extends.
static LLVMValueRef int_widen_or_trunc(CodeGenerator* codegen, LLVMValueRef v,
                                       LLVMTypeRef to_ty,
                                       unsigned from_bits, unsigned to_bits) {
    if (from_bits < to_bits)
        return LLVMBuildSExt(codegen->builder, v, to_ty, "litsext");
    if (from_bits > to_bits)
        return LLVMBuildTrunc(codegen->builder, v, to_ty, "littrunc");
    return v;
}

// Returns non-zero if `node` is a compile-time integer constant: either a
// bare AST_LITERAL or a unary minus applied to an AST_LITERAL (i.e. `-1`).
// The parser represents `-1` as AST_UNARY_EXPR(TOKEN_MINUS, AST_LITERAL),
// so both forms must be recognised as "untyped literal" for coercion.
static int is_int_literal_node(const ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_LITERAL) return 1;
    if (node->type == AST_UNARY_EXPR) {
        const UnaryExprNode* u = (const UnaryExprNode*)node;
        if (u->operator == TOKEN_MINUS && u->operand &&
            u->operand->type == AST_LITERAL)
            return 1;
    }
    return 0;
}

// If exactly one operand is an integer LITERAL and the operand widths differ,
// coerce the literal to the other operand's integer type. Go-faithful: only
// untyped literals adapt; two mismatched typed variables are left alone (that
// mismatch is a type error surfaced earlier, not silently coerced here).
void binary_op_fit_int_literal(CodeGenerator* codegen,
                               const ASTNode* left_ast, ValueInfo* left,
                               const ASTNode* right_ast, ValueInfo* right) {
    if (!left || !right || !left->goo_type || !right->goo_type) return;
    if (!type_is_integer(left->goo_type) || !type_is_integer(right->goo_type))
        return;
    LLVMTypeRef lt = LLVMTypeOf(left->llvm_value);
    LLVMTypeRef rt = LLVMTypeOf(right->llvm_value);
    if (LLVMGetTypeKind(lt) != LLVMIntegerTypeKind ||
        LLVMGetTypeKind(rt) != LLVMIntegerTypeKind) return;
    unsigned lw = LLVMGetIntTypeWidth(lt);
    unsigned rw = LLVMGetIntTypeWidth(rt);
    if (lw == rw) return;

    int left_lit  = is_int_literal_node(left_ast);
    int right_lit = is_int_literal_node(right_ast);
    if (left_lit == right_lit) return;  // neither, or both — leave alone

    if (left_lit) {
        left->llvm_value = int_widen_or_trunc(codegen, left->llvm_value, rt, lw, rw);
        left->goo_type   = right->goo_type;
    } else {
        right->llvm_value = int_widen_or_trunc(codegen, right->llvm_value, lt, rw, lw);
        right->goo_type   = left->goo_type;
    }
}

// Convert an integer operand to the type of its operation, for a node with
// takes_context_type.
void binary_op_cast_operand(CodeGenerator* codegen, ValueInfo* operand, Type* operation) {
    if (!operand->goo_type || !type_is_integer(operation) || !type_is_integer(operand->goo_type)
        || operation->kind == operand->goo_type->kind) {
        return;
    }
    LLVMTypeRef to = codegen_type_to_llvm(codegen, operation);
    GOO_ASSERT(to != NULL);
    operand->llvm_value = LLVMBuildIntCast2(codegen->builder, operand->llvm_value, to,
                                            type_is_signed(operand->goo_type), "op.cast");
    operand->goo_type = operation;
}

// Codegen-local duplicate of expression_checker.c's static
// untyped_const_is_int_rooted called with for_float_context=1 (checker-internal,
// not exported via a header edit per the task-2 brief — change them
// together). Is `node` an untyped-integer-constant-rooted AST operand,
// judged for a FLOAT adaptation target: a bare int literal, a unary -/+/^
// through to one, or a {+,-,*} binop where BOTH sides are (recursively)
// such? Needed by is_float_literal_node's binop leg below (task 2): an
// int-rooted operand mixed with a float-rooted sibling in +,-,*,/ is part
// of a float-kind constant expression as a whole (Go's kind-promotion
// rule), so it counts as "untyped" for the width-coercion backstop the same
// way a bare int literal already does. Two shapes are excluded, mirroring
// the checker's float-context exclusions exactly (see its
// untyped_const_is_int_rooted doc comment for the full rationale): NO shift leg
// (a shift's operands are integer-only, so a shift-rooted subtree must
// never be treated as float-adaptable), and NO / or % in the binop leg (an
// all-int division/modulo truncates as an INT constant in Go before any
// float promotion, which stamp-and-compute can't reproduce — the checker
// rejects those shapes in float contexts, so codegen must not classify
// them as float-adaptable either).
static int is_int_rooted_float_context(const ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_LITERAL)
        return ((const LiteralNode*)node)->literal_type == TOKEN_INT;
    if (node->type == AST_UNARY_EXPR) {
        const UnaryExprNode* u = (const UnaryExprNode*)node;
        if (u->operator == TOKEN_MINUS || u->operator == TOKEN_PLUS ||
            u->operator == TOKEN_BIT_XOR)
            return is_int_rooted_float_context(u->operand);
    }
    if (node->type == AST_BINARY_EXPR) {
        const BinaryExprNode* b = (const BinaryExprNode*)node;
        if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
            b->operator == TOKEN_MULTIPLY)
            return is_int_rooted_float_context(b->left) &&
                   is_int_rooted_float_context(b->right);
    }
    return 0;
}

// Float analogue of binary_op_fit_int_literal: unify float32/float64 operand
// widths so LLVM float binary ops (fadd/fcmp/...) get two operands of the SAME
// LLVM FP type — required for the instruction to verify at all (a bare
// `g == 2.5` with g float32 built `fcmp oeq float %g, double 2.5` and failed
// verification before this fix).
//
// Go rule (deliberately NOT "always widen to the bigger type" like the int
// case above): an UNTYPED float constant adapts to the other, TYPED operand —
// so `g == 2.5` (g float32) compares at float32 precision (the 2.5 constant
// is narrowed), and `g * 2.0` yields a float32 product, not a float64 one.
// Only when NEITHER side is an untyped constant (two typed, differently-sized
// float variables/expressions) do we fall back to widening the narrower to
// the wider — real Go actually REJECTS mixing two distinctly-typed floats in
// a binary op without an explicit conversion (`d + g` with d float64, g
// float32 is a compile error in real Go); Goo's checker currently admits it
// (type_compatible treats any numeric-numeric pair as compatible), so
// extend-the-narrower is the least-surprising codegen behavior for the
// combination the checker lets through. See task-3-report.md for the
// resulting checker/codegen result-type disagreement this constant-adapts
// rule produces for arithmetic (not comparison) ops, reported rather than
// papered over.
//
// Codegen-local duplicate of expression_checker.c's static
// untyped_const_is_float_rooted (checker-internal, not exported via a header edit
// per the task-2 brief — cross-referenced by this comment rather than shared
// through include/types.h — change them together). Is `node` an untyped-
// float-constant-rooted AST operand: a bare float literal, a unary -/+
// through to one, or an arithmetic binop (+,-,*,/) where each side is
// float-rooted OR float-context int-rooted (is_int_rooted_float_context
// above — no shift, no / or % in the int subtree), with at least one side
// float-rooted (task 2 — see the checker's untyped_const_is_float_rooted for the
// full rationale, including why an all-int binop like `1+2` stays OUT of
// this predicate, and why `/` is kept HERE — a division containing a float
// literal is a float division in Go's constant arithmetic — while an
// all-int division subtree is excluded via the int side test)? This is
// the AST-untypedness test that replaced `LLVMIsConstant` below:
// LLVMIsConstant can't tell an untyped literal from a TYPED constant
// conversion (`float32(0.1)` also constant-folds to an LLVMConstReal),
// which made `float32(0.1) == 0.1` diverge from Go — the typed conversion
// was wrongly treated as "may adapt" and got widened to double instead of
// the untyped `0.1` narrowing to float32.
static int is_float_literal_node(const ASTNode* node) {
    if (!node) return 0;
    if (node->type == AST_LITERAL)
        return ((const LiteralNode*)node)->literal_type == TOKEN_FLOAT;
    if (node->type == AST_UNARY_EXPR) {
        const UnaryExprNode* u = (const UnaryExprNode*)node;
        if (u->operator == TOKEN_MINUS || u->operator == TOKEN_PLUS)
            return is_float_literal_node(u->operand);
    }
    if (node->type == AST_BINARY_EXPR) {
        const BinaryExprNode* b = (const BinaryExprNode*)node;
        if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
            b->operator == TOKEN_MULTIPLY || b->operator == TOKEN_DIVIDE) {
            int left_ok  = is_float_literal_node(b->left)  || is_int_rooted_float_context(b->left);
            int right_ok = is_float_literal_node(b->right) || is_int_rooted_float_context(b->right);
            return left_ok && right_ok &&
                   (is_float_literal_node(b->left) || is_float_literal_node(b->right));
        }
    }
    return 0;
}

// With the checker now adapting an untyped float literal's stamped type to
// match its typed operand (expression_checker.c's
// untyped_const_is_float_rooted/untyped_const_adapt_float, run before this
// codegen pass), codegen_generate_literal already emits the
// literal at the RIGHT width in the common literal-vs-typed case — so by
// the time we get here `lk == rk` and this function returns early. What's
// left for this function to handle is the backstop case the checker does
// NOT adapt: two TYPED, differently-sized float operands (no literal on
// either side, e.g. `d + g` with d float64, g float32) — extend the
// narrower to the wider (documented Go-rejects-this-case above). The
// AST-untypedness predicate (vs. LLVMIsConstant) is what keeps a typed
// `float32(0.1)` conversion OUT of the "may adapt" path in that comparison.
void binary_op_fit_float_widths(CodeGenerator* codegen,
                                const ASTNode* left_ast, ValueInfo* left,
                                const ASTNode* right_ast, ValueInfo* right) {
    if (!left || !right || !left->goo_type || !right->goo_type) return;
    if (!type_is_float(left->goo_type) || !type_is_float(right->goo_type)) return;
    LLVMTypeRef lt = LLVMTypeOf(left->llvm_value);
    LLVMTypeRef rt = LLVMTypeOf(right->llvm_value);
    LLVMTypeKind lk = LLVMGetTypeKind(lt), rk = LLVMGetTypeKind(rt);
    if ((lk != LLVMFloatTypeKind && lk != LLVMDoubleTypeKind) ||
        (rk != LLVMFloatTypeKind && rk != LLVMDoubleTypeKind)) return;
    if (lk == rk) return;  // already the same LLVM FP width

    int left_untyped  = is_float_literal_node(left_ast);
    int right_untyped = is_float_literal_node(right_ast);

    if (left_untyped != right_untyped) {
        // Untyped-literal-vs-typed: coerce the UNTYPED LITERAL to the typed
        // operand's width (codegen_coerce_to_type FPExt/FPTrunc's either
        // direction; src_signed is irrelevant for FP->FP so pass 1). Backstop
        // only — the checker already narrows/widens the literal's node_type
        // itself, so this branch fires only if that adaptation didn't apply.
        if (left_untyped) {
            left->llvm_value = codegen_coerce_to_type(codegen, left->llvm_value, 1, rt);
        } else {
            right->llvm_value = codegen_coerce_to_type(codegen, right->llvm_value, 1, lt);
        }
        return;
    }

    // Both untyped-literal-rooted, or both typed and differently sized:
    // extend the narrower to the wider (documented Go-rejects-this case
    // above).
    if (lk == LLVMFloatTypeKind) {
        left->llvm_value = codegen_coerce_to_type(codegen, left->llvm_value, 1, rt);
    } else {
        right->llvm_value = codegen_coerce_to_type(codegen, right->llvm_value, 1, lt);
    }
}

#if LLVM_AVAILABLE
// P1-1: lower a string `==`/`!=` to a goo_string_eq call plus an i1 conversion.
// goo_string_eq returns i32 (0/1); `want_equal` selects `== `(true iff equal,
// eqi != 0) vs `!=` (true iff not equal, eqi == 0). Returns NULL (after a
// source-located error) if the runtime symbol is missing.
LLVMValueRef binary_op_string_eq(CodeGenerator* codegen,
                                 LLVMValueRef a, LLVMValueRef b,
                                 int want_equal, const ASTNode* expr) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_eq");
    if (!fn) {
        codegen_error(codegen, expr->pos, "goo_string_eq not found in module");
        return NULL;
    }
    LLVMValueRef args[2] = { a, b };
    LLVMValueRef eqi = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                      fn, args, 2, "streq");
    LLVMValueRef zero = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    return LLVMBuildICmp(codegen->builder, want_equal ? LLVMIntNE : LLVMIntEQ,
                         eqi, zero, want_equal ? "streq_b" : "strne_b");
}

// P1-2: lower a string ordering comparison to goo_string_cmp (returns
// -1/0/1) followed by `<pred> 0`, where pred is SLT/SLE/SGT/SGE for
// < / <= / > / >= respectively.
LLVMValueRef binary_op_string_cmp(CodeGenerator* codegen,
                                  LLVMValueRef a, LLVMValueRef b,
                                  LLVMIntPredicate pred, const ASTNode* expr) {
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_cmp");
    if (!fn) {
        codegen_error(codegen, expr->pos, "goo_string_cmp not found in module");
        return NULL;
    }
    LLVMValueRef args[2] = { a, b };
    LLVMValueRef cmp = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                      fn, args, 2, "strcmp");
    LLVMValueRef zero = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    return LLVMBuildICmp(codegen->builder, pred, cmp, zero, "strcmp_b");
}

// P1-7: emit a runtime divide-by-zero guard before an integer div/rem. If the
// divisor is 0, call goo_panic('integer divide by zero') (which aborts) and
// mark the block unreachable; otherwise fall through to `divzero.cont`, where
// the builder is left positioned so the division is emitted on the safe path.
void binary_op_check_divisor(CodeGenerator* codegen, LLVMValueRef divisor,
                             ASTNode* expr) {
    (void)expr;
    LLVMValueRef panic_fn = LLVMGetNamedFunction(codegen->module, "goo_panic");
    if (!panic_fn) return;  // no panic symbol: emit the div unguarded
    LLVMValueRef zero = LLVMConstInt(LLVMTypeOf(divisor), 0, 0);
    LLVMValueRef iszero = LLVMBuildICmp(codegen->builder, LLVMIntEQ, divisor, zero, "divzero");
    LLVMBasicBlockRef panic_bb = codegen_create_block(codegen, "divzero.panic");
    LLVMBasicBlockRef cont_bb = codegen_create_block(codegen, "divzero.cont");
    LLVMBuildCondBr(codegen->builder, iszero, panic_bb, cont_bb);

    codegen_set_insert_point(codegen, panic_bb);
    LLVMValueRef msg = LLVMBuildGlobalStringPtr(codegen->builder,
                                                "integer divide by zero", "divzero_msg");
    LLVMValueRef args[1] = { msg };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic_fn), panic_fn, args, 1, "");
    LLVMBuildUnreachable(codegen->builder);

    codegen_set_insert_point(codegen, cont_bb);
}

// H3: signed MinInt / -1 and MinInt % -1 trap on x86 (SIGFPE) and are poison in
// LLVM IR. Go defines them: x / -1 wraps to 0 - x, and x % -1 is 0. Branch on
// divisor == -1 and join the two results with a phi, for every signed width.
LLVMValueRef binary_op_signed_divrem(CodeGenerator* codegen, LLVMValueRef left,
                                     LLVMValueRef right, bool is_div) {
    LLVMTypeRef ty = LLVMTypeOf(right);
    LLVMValueRef neg1 = LLVMConstAllOnes(ty);
    LLVMValueRef is_neg1 = LLVMBuildICmp(codegen->builder, LLVMIntEQ, right, neg1, "divneg1");
    LLVMBasicBlockRef neg_bb = codegen_create_block(codegen, "divneg1.wrap");
    LLVMBasicBlockRef norm_bb = codegen_create_block(codegen, "divneg1.norm");
    LLVMBasicBlockRef join_bb = codegen_create_block(codegen, "divneg1.join");
    LLVMBuildCondBr(codegen->builder, is_neg1, neg_bb, norm_bb);

    codegen_set_insert_point(codegen, neg_bb);
    // Plain Sub, no nsw: the wrap is the defined result.
    LLVMValueRef wrapped = is_div
        ? LLVMBuildSub(codegen->builder, LLVMConstInt(ty, 0, 0), left, "negwrap")
        : LLVMConstInt(ty, 0, 0);
    LLVMBuildBr(codegen->builder, join_bb);

    codegen_set_insert_point(codegen, norm_bb);
    LLVMValueRef normal = is_div
        ? LLVMBuildSDiv(codegen->builder, left, right, "sdiv")
        : LLVMBuildSRem(codegen->builder, left, right, "srem");
    LLVMBuildBr(codegen->builder, join_bb);

    codegen_set_insert_point(codegen, join_bb);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, ty, is_div ? "sdiv.res" : "srem.res");
    LLVMValueRef vals[2] = { wrapped, normal };
    LLVMBasicBlockRef bbs[2] = { neg_bb, norm_bb };
    LLVMAddIncoming(phi, vals, bbs, 2);
    return phi;
}

// T3 (P2.5): widen the narrower of an int/float pair to match the wider —
// the same widen-narrower-to-wider rule codegen_binary_op_on (expression_codegen.c)
// applies to its two operands, but standalone: the nullable-equality path
// extracts its operands from struct fields (a payload) rather than the
// plain evaluated-expression shape that inline logic operates on, so it
// can't be reused directly. Signedness for each side comes from its own
// Goo type. No-ops when the LLVM types already match, or for kinds this
// doesn't apply to (pointer, bool-as-i1, string aggregate) — those always
// arrive with matching LLVM types already (the checker's
// type_nullable_bases_comparable requires an exact type_equals for them).
void binary_op_widen_narrower(CodeGenerator* codegen,
                              LLVMValueRef* a, int a_signed,
                              LLVMValueRef* b, int b_signed) {
    LLVMTypeRef at = LLVMTypeOf(*a), bt = LLVMTypeOf(*b);
    if (at == bt) return;
    LLVMTypeKind ak = LLVMGetTypeKind(at), bk = LLVMGetTypeKind(bt);
    if (ak == LLVMIntegerTypeKind && bk == LLVMIntegerTypeKind) {
        unsigned aw = LLVMGetIntTypeWidth(at), bw = LLVMGetIntTypeWidth(bt);
        if (aw < bw) *a = codegen_coerce_to_type(codegen, *a, a_signed, bt);
        else if (bw < aw) *b = codegen_coerce_to_type(codegen, *b, b_signed, at);
        return;
    }
    if ((ak == LLVMFloatTypeKind || ak == LLVMDoubleTypeKind) &&
        (bk == LLVMFloatTypeKind || bk == LLVMDoubleTypeKind)) {
        if (ak == LLVMFloatTypeKind) *a = codegen_coerce_to_type(codegen, *a, 1, bt);
        else                          *b = codegen_coerce_to_type(codegen, *b, 1, at);
    }
}

// T3 (P2.5): compare two already-extracted payload values for equality per
// their Goo kind, mirroring the scalar arms of the TOKEN_EQ case in the
// switch of codegen_binary_op_on (int ICmp, float FCmp, bool ICmp, string via
// goo_string_eq, pointer ICmp) — duplicated in miniature here because this
// call site needs a single i1 "payload equal" answer BEFORE it can combine
// it with the tag comparison, rather than falling out of the switch's own
// control flow. `payload_type` is one the checker already restricted to
// int/float/bool/string/pointer (type_nullable_payload_supports_equality);
// any other kind is unreachable for a program that passed type checking.
LLVMValueRef binary_op_nullable_payload_eq(CodeGenerator* codegen, const Type* payload_type,
                                           LLVMValueRef a, LLVMValueRef b, const ASTNode* expr) {
    if (payload_type->kind == TYPE_STRING) {
        return binary_op_string_eq(codegen, a, b, /*want_equal=*/1, expr);
    }
    if (payload_type->kind == TYPE_BOOL) {
        return LLVMBuildICmp(codegen->builder, LLVMIntEQ, a, b, "nulleq.booleq");
    }
    if (type_is_integer(payload_type) || payload_type->kind == TYPE_POINTER) {
        return LLVMBuildICmp(codegen->builder, LLVMIntEQ, a, b, "nulleq.eq");
    }
    if (type_is_float(payload_type)) {
        return LLVMBuildFCmp(codegen->builder, LLVMRealOEQ, a, b, "nulleq.feq");
    }
    codegen_error(codegen, expr->pos, "internal: unsupported nullable payload type for equality -- compiler bug");
    return NULL;
}
#endif

// `l == r` (want_equal) or `l != r` over two struct VALUES of the same
// comparable type. The checker already refused a struct with a slice, map,
// func or interface field (type_check_comparison_op), so every type reaching
// here has a comparator. That comparator takes the two operands by address, so
// each aggregate is spilled to an entry-block slot first. Returns an i1, or
// NULL after reporting an error.
LLVMValueRef binary_op_struct_eq(CodeGenerator* codegen, TypeChecker* checker,
                                 Type* type, LLVMValueRef l, LLVMValueRef r,
                                 int want_equal, Position pos) {
    GOO_ASSERT(codegen && type && type->kind == TYPE_STRUCT);
    LLVMTypeRef llty = codegen_type_to_llvm(codegen, type);
    LLVMValueRef cmp_fn = codegen_get_or_emit_struct_key_eq(codegen, checker, type);
    LLVMValueRef sl = llty ? codegen_create_entry_alloca(codegen, llty, "seq.l") : NULL;
    LLVMValueRef sr = llty ? codegen_create_entry_alloca(codegen, llty, "seq.r") : NULL;
    if (!cmp_fn || !sl || !sr) {
        codegen_error(codegen, pos, "internal: cannot build the struct comparison for %s",
                      type_to_string(type));
        return NULL;
    }
    LLVMBuildStore(codegen->builder, l, sl);
    LLVMBuildStore(codegen->builder, r, sr);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef args[2] = {
        LLVMBuildPtrToInt(codegen->builder, sl, i64, "seq.l.i64"),
        LLVMBuildPtrToInt(codegen->builder, sr, i64, "seq.r.i64"),
    };
    LLVMValueRef eq = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(cmp_fn),
                                     cmp_fn, args, 2, "seq");
    return LLVMBuildICmp(codegen->builder, want_equal ? LLVMIntNE : LLVMIntEQ, eq,
                         LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0),
                         want_equal ? "seq.eq" : "seq.ne");
}
