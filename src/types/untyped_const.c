#include "src/types/untyped_const.h"
#include "src/types/const_fold.h"
#include "src/types/const_range.h"
#include "types.h"
#include <errno.h>   // literal_strtoull: ERANGE from strtoull
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

// An untyped constant gets a type (untyped_const.h). The rootedness predicates say if an
// expression can take the type of its context, and the adapters give it that type.
//
// Task 3 (constant representability): the adapters RANGE-CHECK a
// literal against its stamp target before stamping it (see
// literal_fits_type's doc comment in const_range.c), so they can fail — return 0 (a
// type_error was already emitted) instead of silently truncating/wrapping.
// Every caller must propagate that failure (return NULL/0) rather
// than proceed to codegen with a partially-adapted tree. `negated` tracks
// whether the node being adapted sits under an odd number of enclosing
// unary MINUS operators (threaded through the SAME recursion legs #101
// threaded for_float_context through — flipped only at the unary-MINUS leg;
// PLUS/binop legs pass it through unchanged, since they never change a
// literal's effective sign). `checkable` (int adapter only) disables the
// range check — but NOT the stamping — for an entire `^`-rooted subtree:
// Go folds `^` on the CONSTANT before overflow-checking it, which this
// stamp-and-compute checker cannot reproduce, so checking the RAW literal
// under a `^` would be outright wrong rather than merely imprecise (see the
// task-3 deviation note). Top-level callers always start with negated=0,
// checkable=1 — the recursion updates both as it descends.

// strtoull on a literal's text, with the same errno handling as const_range_parse_float.
static unsigned long long literal_strtoull(const char* text, bool* clamped) {
    bool range_error = false;
    errno = 0;
    unsigned long long v = strtoull(text, NULL, 0);
    if (errno == ERANGE) {
        range_error = true;
    }
    if (clamped) {
        *clamped = range_error;
    }
    return v;
}

// Returns non-zero if `node` is an untyped integer constant expression: a bare
// integer literal, a unary minus applied to one (`-1`), or a binary/shift
// expression whose operands are themselves untyped integer constant
// expressions (`1 + 1`, `1 << 3`). Codegen materializes all of these as an
// integer constant and then coerces it to the declared integer return type
// (SExt to widen, constant-rebuild to narrow — see the return-coercion path in
// statement_codegen.c). Such a return coerces into any integer return type in
// which the constant is representable (Go representability rule); the caller
// (`int_const_coerce`) accepts both widening and narrowing targets, but only
// after const_range_int_fits confirms the folded value fits — see there.
int untyped_const_is_int_expr(ASTNode* node) {
    if (!node) { return 0; }
    if (node->type == AST_LITERAL) {
        return ((LiteralNode*)node)->literal_type == TOKEN_INT;
    }
    if (node->type == AST_UNARY_EXPR) {
        UnaryExprNode* u = (UnaryExprNode*)node;
        return u->operator == TOKEN_MINUS && u->operand &&
               untyped_const_is_int_expr(u->operand);
    }
    if (node->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)node;
        return b->left && b->right &&
               untyped_const_is_int_expr(b->left) &&
               untyped_const_is_int_expr(b->right);
    }
    return 0;
}

static bool is_bitwise_op(TokenType op) {
    return op == TOKEN_BIT_AND || op == TOKEN_BIT_OR || op == TOKEN_BIT_XOR || op == TOKEN_AND_NOT;
}

// Is `n` an untyped-integer-constant-rooted operand — a bare int literal, a
// unary -/+/^ through to one, a shift whose (recursively) left operand is one
// (integer contexts only), or an arithmetic binop where BOTH sides are
// (recursively) int-rooted? A shift's Go result type is its LEFT operand's
// type, so `1<<32` is untyped-rooted through the `1`; an arithmetic binop's
// result type is the promoted operand type, so `(1+2)*3` is untyped-rooted
// through ALL its literals, not just one — this is what lets a
// parenthesized/chained untyped constant expression adapt to a sized context
// AS A UNIT (task 2), rather than only a single leaf literal. Used to decide
// whether an operand can adapt to the other, sized operand's type.
//
// for_float_context selects which shapes are safe for the ADAPTATION TARGET
// kind, and each leg passes it through unchanged to every recursive call, so
// an offending node buried anywhere in the subtree (e.g. the `1<<2` in
// `(1<<2)+3`, or the `1/2` in `(1/2)+3`) excludes the WHOLE expression:
//
//   for_float_context=0 (integer target: the int-int width block and the
//   call-arg adaptation pass, both in expression_checker.c): shifts allowed, arithmetic ops
//   {+,-,*,/,%} and bitwise ops {&,|,^,&^} allowed — everything stays integer-typed, so every shape
//   Go permits in an untyped int constant is safe to stamp.
//
//   for_float_context=1 (float target: the cross-kind block in
//   type_check_binary_expr, and untyped_const_is_float_rooted's binop leg
//   below): NO shift leg — a shift must NEVER be stamped to a float type
//   (a shift's operands are integer-only, LLVM `shl`/`ashr` have no float
//   form, and Go itself doesn't let a shift float-adapt in a mixed
//   comparison either, so `1<<2 > g`, g float32, stays rejected) — and the
//   arithmetic leg shrinks to {+,-,*}, EXCLUDING / and %. Rationale (task-2
//   review adjudication): Go resolves an untyped INT constant division by
//   TRUNCATION before any later float promotion (`(1/2)*g` is exactly 0 in
//   Go), but this checker doesn't constant-fold — stamping `1/2`'s literals
//   float would compute an exact float division (0.5) instead, a silently
//   wrong VALUE on Go-legal code; and a float-stamped `%` node dies in
//   codegen (TOKEN_MODULO is integer-only, no frem is emitted). +,-,* have
//   no such divergence: integer and float arithmetic agree exactly for
//   values representable in both domains. Excluded shapes fall through to
//   the operator's own check (a clean "incompatible types"-class rejection
//   — stricter than Go for the / and % cases, wrong-value-proof).
//
// is_int_rooted_float_context in binary_ops.c duplicates the
// for_float_context=1 shape of this function. Change them together.
//
// A constant that contains a bitwise op is NOT rooted: `600/3 | 0` fits a uint8,
// and its leaf 600 does not. The callers check and convert its value as a whole.
#define INT_SHAPE_ROOTED 1U
#define INT_SHAPE_VARIABLE 2U   // a shift by a count that is not constant
#define INT_SHAPE_BITWISE 4U
#define INT_SHAPE_NAMED 8U      // a leaf is an untyped constant with a name

// Is `n` constant? Named constants count, as in `1 << K`. A comptime parameter does
// not: its value differs for each instance.
static bool is_constant_int(TypeChecker* checker, ASTNode* n) {
    GooConstInt folded;
    if (checker != NULL && goo_expr_references_comptime_param(checker, n)) { return false; }
    return goo_fold_const_int_signed(checker, n, &folded) != 0;
}

// Is the count of a shift constant? It can have a type of its own, as in `1 << uint(5)`.
static bool is_constant_count(TypeChecker* checker, ASTNode* count) {
    GooConstInt folded;
    if (is_constant_int(checker, count)) { return true; }
    return checker != NULL && !goo_expr_references_comptime_param(checker, count) &&
           goo_fold_typed_const_int(checker, count, &folded);
}

// `const k = 1`, not `const k int = 1`: only the first takes the type of its context.
// Returns the constant, or NULL.
static const Variable* untyped_int_const(TypeChecker* checker, ASTNode* n) {
    if (checker == NULL) { return NULL; }
    const Variable* var = NULL;
    if (n->type == AST_IDENTIFIER) {
        var = type_checker_lookup_variable(checker, ((const IdentifierNode*)n)->name);
    } else if (n->type == AST_SELECTOR_EXPR) {
        var = goo_lookup_pkg_const(checker, n);
    } else {
        return NULL;
    }
    const bool is_untyped = var != NULL && var->is_untyped_int && var->has_const_int_value && type_is_integer(var->type);
    return is_untyped ? var : NULL;
}

static unsigned untyped_int_shape(TypeChecker* checker, ASTNode* n, int for_float_context);

// `min(a, b)` of untyped constants is an untyped constant. It has no literal to stamp, and
// so the callers treat it as a constant with a name.
static bool is_constant_minmax(TypeChecker* checker, ASTNode* n) {
    ASTNode* args = goo_minmax_args(checker, n);
    if (!args || !is_constant_int(checker, n)) { return false; }
    for (ASTNode* a = args; a; a = a->next) {
        if (untyped_int_shape(checker, a, 0) == 0U) { return false; }
    }
    return true;
}

static unsigned untyped_int_shape(TypeChecker* checker, ASTNode* n, int for_float_context) {
    if (!n) { return 0U; }
    if (n->type == AST_LITERAL && ((LiteralNode*)n)->literal_type == TOKEN_INT) {
        return INT_SHAPE_ROOTED;
    }
    if (untyped_int_const(checker, n) != NULL || is_constant_minmax(checker, n)) {
        return INT_SHAPE_ROOTED | INT_SHAPE_NAMED;
    }
    if (n->type == AST_UNARY_EXPR) {
        // Unary -/+/^ result type is the operand's type, so `-1`, `^0` are
        // untyped-rooted through the operand (lets a negative literal arg like
        // `f(-1)` adapt to an int32/rune parameter).
        UnaryExprNode* u = (UnaryExprNode*)n;
        if (u->operator == TOKEN_MINUS || u->operator == TOKEN_PLUS ||
            u->operator == TOKEN_BIT_XOR) {
            return untyped_int_shape(checker, u->operand, for_float_context);
        }
    }
    if (n->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)n;
        if (!for_float_context &&
            (b->operator == TOKEN_LSHIFT || b->operator == TOKEN_RSHIFT)) {
            const unsigned shape = untyped_int_shape(checker, b->left, for_float_context);
            return (shape == 0U || is_constant_count(checker, b->right)) ? shape : (shape | INT_SHAPE_VARIABLE);
        }
        if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
            b->operator == TOKEN_MULTIPLY ||
            (!for_float_context &&
             (b->operator == TOKEN_DIVIDE || b->operator == TOKEN_MODULO || is_bitwise_op(b->operator)))) {
            const unsigned left = untyped_int_shape(checker, b->left, for_float_context);
            const unsigned right = (left == 0U) ? 0U : untyped_int_shape(checker, b->right, for_float_context);
            if (right == 0U) { return 0U; }
            return left | right | (is_bitwise_op(b->operator) ? INT_SHAPE_BITWISE : 0U);
        }
    }
    return 0U;
}

bool untyped_const_is_int(TypeChecker* checker, ASTNode* n) {
    return untyped_int_shape(checker, n, 0) != 0U;
}

static bool constant_fits(const GooConstInt* value, const Type* target) {
    if (value->sign == GOO_CONST_SIGN_UNKNOWN) {
        // A part left the 64 bits of the folder, so `bits` can be wrong. Refuse only
        // what no reading of them permits.
        return value->bits > (uint64_t)INT64_MAX || const_range_int_fits(value->bits, target, 0, 0);
    }
    const bool is_negative = value->sign == GOO_CONST_NEG;
    return const_range_int_fits(value->bits, target, is_negative, !is_negative) != 0;
}

static bool has_rune_kind(TypeChecker* checker, ASTNode* n) {
    if (!n) { return false; }
    if (n->type == AST_LITERAL) { return ((const LiteralNode*)n)->is_rune; }
    if (n->type == AST_UNARY_EXPR) { return has_rune_kind(checker, ((UnaryExprNode*)n)->operand); }
    if (n->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)n;
        const bool is_shift = b->operator == TOKEN_LSHIFT || b->operator == TOKEN_RSHIFT;
        return has_rune_kind(checker, b->left) || (!is_shift && has_rune_kind(checker, b->right));
    }
    for (ASTNode* a = goo_minmax_args(checker, n); a; a = a->next) {
        if (has_rune_kind(checker, a)) { return true; }
    }
    const Variable* named = untyped_int_const(checker, n);
    return named != NULL && named->type->kind == TYPE_INT32;
}

Type* untyped_const_common_int(TypeChecker* checker, ASTNode* const* nodes, size_t count) {
    Type* rune = type_checker_get_builtin(checker, TYPE_INT32);
    bool is_rune = false;
    bool fits_rune = true;
    for (size_t i = 0; i < count; i++) {
        GooConstInt value;
        if (goo_fold_const_int_signed(checker, nodes[i], &value)) {
            if (goo_const_int_needs_uint64(&value, nodes[i])) {
                return type_checker_get_builtin(checker, TYPE_UINT64);
            }
            // A value that left the 64 bits of the folder does not fit.
            fits_rune = fits_rune && value.sign != GOO_CONST_SIGN_UNKNOWN && constant_fits(&value, rune);
        }
        is_rune = is_rune || has_rune_kind(checker, nodes[i]);
    }
    return (is_rune && fits_rune) ? rune : type_checker_get_builtin(checker, TYPE_INT64);
}

Type* untyped_const_pair_int(TypeChecker* checker, ASTNode* left, ASTNode* right) {
    ASTNode* const pair[] = {left, right};
    Type* common = untyped_const_common_int(checker, pair, 2);
    for (size_t i = 0; i < 2U; i++) {
        const Type* own = pair[i]->node_type;
        GooConstInt value;
        if (own && own->kind != common->kind && goo_fold_const_int_signed(checker, pair[i], &value) &&
            value.sign != GOO_CONST_SIGN_UNKNOWN) {
            // A negative value does not fit a uint64, and an int64 has the same width.
            const bool fits = constant_fits(&value, common);
            (void)untyped_const_take_int(checker, pair[i],
                                         fits ? common : type_checker_get_builtin(checker, TYPE_INT64));
        }
    }
    return common;
}

Type* untyped_const_settle_rune(TypeChecker* checker, ASTNode* n, Type* type) {
    if (!type_is_integer(type) || !untyped_const_is_int(checker, n)) { return type; }
    Type* own = untyped_const_common_int(checker, &n, 1);
    const bool differs = (own->kind == TYPE_INT32) != (type->kind == TYPE_INT32);
    return (differs && untyped_const_store_int(checker, n, own)) ? own : type;
}

bool untyped_const_declares_int(TypeChecker* checker, ConstDeclNode* decl) {
    return decl->type == NULL &&
           (untyped_const_is_int(checker, decl->values) ||
            goo_fold_untyped_const(checker, decl->values, NULL) == GOO_UNTYPED_INT);
}

int untyped_const_is_int_rooted(TypeChecker* checker, ASTNode* n, int for_float_context) {
    const unsigned shape = untyped_int_shape(checker, n, for_float_context);
    const bool constant_bits = (shape & INT_SHAPE_BITWISE) != 0U && (shape & INT_SHAPE_VARIABLE) == 0U;
    // A name has no literal to stamp. Only untyped_const_adapt_named_shift takes one.
    return (shape != 0U && !constant_bits && (shape & INT_SHAPE_NAMED) == 0U) ? 1 : 0;
}

// Retype an untyped-int-rooted operand — and, for a shift, the shift node and
// its left operand recursively, or for an arithmetic binop (+,-,*,/,%), the
// binop node and BOTH sides recursively — to `target`. This makes `1<<32` in
// `x >= 1<<32` (x uint64) compute at 64 bits instead of overflowing an int32
// shift to 0, and makes `(1+2)*g` (g float32) stamp `1`, `2`, AND the `1+2`
// node itself to float32 (task 2) so the whole parenthesized sub-expression
// computes at that width, not just a leaf literal feeding a still-int add.
// No for_float_context parameter here (unlike untyped_const_is_int_rooted): this
// is only ever called after that predicate confirmed the shape is adaptable
// FOR THE CALLER'S CONTEXT, so it just recurses through whatever shift/binop
// structure is actually there — in a float context the predicate already
// guaranteed no shift, /, or % exists anywhere in the subtree, so those
// arms simply never fire on a float target.
//
// Task 3: a literal leaf is now range-checked (const_range_check_literal) against
// `target` before being stamped, honoring `negated`/`checkable` (see this
// file's top-of-file doc comment on the forward declarations for both
// parameters' semantics). Returns 0 the moment a checked literal doesn't
// fit (the type_error was already emitted); every recursive call and every
// external caller must check this return and propagate failure rather than
// treat the tree as fully adapted.
static int adapt_untyped_int_rec(TypeChecker* checker, ASTNode* n, Type* target,
                                 int negated, int checkable);

// An operand of `parent`. If `parent` is constant, so is each operand, and the
// entry function judges the value of the whole. If it is not, Go converts a
// constant operand by its value: 600/3 fits a uint8 although 600 does not. Such an
// operand keeps its type, and codegen converts it to the type of the operation.
static int adapt_int_operand_of(TypeChecker* checker, const BinaryExprNode* parent, ASTNode* n, Type* target,
                                int negated, int checkable) {
    if (!parent->takes_context_type) {
        return adapt_untyped_int_rec(checker, n, target, negated, checkable);
    }
    if (n->type == AST_LITERAL || !is_constant_int(checker, n)) {
        return adapt_untyped_int_rec(checker, n, target, 0, checkable);
    }
    return (!checkable || untyped_const_check_int_fits(checker, n, target) >= 0) ? 1 : 0;
}

static int adapt_untyped_int_rec(TypeChecker* checker, ASTNode* n, Type* target,
                                 int negated, int checkable) {
    if (!n) { return 1; }
    if (n->type == AST_LITERAL && ((LiteralNode*)n)->literal_type == TOKEN_INT) {
        if (checkable &&
            !const_range_check_literal(checker, (LiteralNode*)n, target, negated, n->pos)) {
            return 0;
        }
        n->node_type = target;
        return 1;
    }
    if (n->type == AST_UNARY_EXPR) {
        UnaryExprNode* u = (UnaryExprNode*)n;
        u->takes_context_type = !is_constant_int(checker, n);
        if (u->operator == TOKEN_MINUS) {
            // Sign flips for a range check ONLY at unary MINUS — PLUS and
            // BIT_XOR (below) never change a literal's effective magnitude
            // the way MINUS does.
            if (!adapt_untyped_int_rec(checker, u->operand, target, !negated, checkable)) {
                return 0;
            }
            n->node_type = target;
        } else if (u->operator == TOKEN_PLUS || u->operator == TOKEN_BIT_XOR) {
            // `^`-rooted literals are excluded from range checking (never
            // re-enabled once excluded, hence it starts from `checkable`
            // and not from a constant) — see this function's doc comment and the
            // task-3 deviation note. The stamping side effect is unchanged
            // for `^`, matching pre-task-3 behavior exactly. In `^(300 << n)`
            // the 300 is an operand of the shift, so its check stays.
            int child_checkable = checkable;
            if (u->operator == TOKEN_BIT_XOR && !u->takes_context_type) {
                child_checkable = 0;
            }
            if (!adapt_untyped_int_rec(checker, u->operand, target, negated, child_checkable)) {
                return 0;
            }
            n->node_type = target;
        } else {
            // Another operator: the node keeps its type.
        }
    }
    if (n->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)n;
        b->takes_context_type = !is_constant_int(checker, n);
        if (b->operator == TOKEN_LSHIFT || b->operator == TOKEN_RSHIFT) {
            if (!adapt_int_operand_of(checker, b, b->left, target, negated, checkable)) {  // shift type = left type
                return 0;
            }
            n->node_type = target;
        } else if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
                   b->operator == TOKEN_MULTIPLY || b->operator == TOKEN_DIVIDE ||
                   b->operator == TOKEN_MODULO || is_bitwise_op(b->operator)) {
            // Each side keeps ITS OWN negated/checkable state — a binary
            // MINUS does not flip either operand's sign for range-check
            // purposes (only a unary MINUS wrapping a leaf does that). The
            // per-leaf checks alone let `100 + 100` into int8 through
            // uncaught (each 100 individually fits) — the WHOLE-expression
            // folded value is judged once, at the top-level entry in the
            // untyped_const_adapt_int wrapper below (arc 13).
            if (!adapt_int_operand_of(checker, b, b->left, target, negated, checkable)) {
                return 0;
            }
            if (!adapt_int_operand_of(checker, b, b->right, target, negated, checkable)) {  // binop result = operand type
                return 0;
            }
            n->node_type = target;
        } else {
            // Not a rooted shape: the node keeps its type.
        }
    }
    return 1;
}

// Is `n` an operation on constants, below any number of signs? A bare literal or a
// signed one is none: the check of the literal judges it and names it.
static bool is_compound_constant(TypeChecker* checker, ASTNode* n) {
    const ASTNode* top = n;
    while (top->type == AST_UNARY_EXPR) {
        top = ((const UnaryExprNode*)top)->operand;
    }
    return top->type == AST_BINARY_EXPR && is_constant_int(checker, n);
}

// Name the expression as well as its value, because the value is nowhere in the source.
static void report_constant_overflow(TypeChecker* checker, const ASTNode* n, const GooConstInt* value, Type* target) {
    ASTNode* literal = goo_int_literal_of(value, target, n->pos);
    char* number = ast_expr_to_source(literal);
    char* source = ast_expr_to_source(n);
    if (source) {
        type_error(checker, n->pos, "constant %s (%s) overflows %s", source, number, type_to_string(target));
    } else {
        type_error(checker, n->pos, "constant %s overflows %s", number, type_to_string(target));
    }
    free(source);
    free(number);
    ast_node_free(literal);
}

bool untyped_const_store_int(TypeChecker* checker, ASTNode* value, Type* target) {
    GooConstInt folded;
    ASTNode** slot = ast_constant_slot(value);
    if (!slot || !is_constant_int(checker, value) || !goo_fold_const_int_signed(checker, value, &folded) ||
        folded.sign == GOO_CONST_SIGN_UNKNOWN) {
        return false;
    }
    // The context can ask for another type than the one that the operation had alone.
    if (!checker->in_codegen && (!*slot || (*slot)->node_type != target)) {
        ast_node_free(*slot);
        *slot = goo_int_literal_of(&folded, target, value->pos);
    }
    return true;
}

// Go computes a constant exactly and then converts the result, so `300 - 200` fits a
// uint8, and `100000*100000/100000` is 100000 in an int32. A type on each part of the
// expression cannot give that. So the value of the whole is judged, and the node gets the
// literal of its result, as in untyped_const_to_float. The parts get their type too,
// for a reader of the tree that is not codegen, but they are not judged.
//
// `^` of a constant that does not fit keeps the old rule: `^(1 << 3)` in a uint32 gives
// the inverted bits, where Go refuses the negative number.
int untyped_const_adapt_int(TypeChecker* checker, ASTNode* n, Type* target,
                                      int negated, int checkable) {
    GooConstInt folded;
    if (type_is_integer(target) && is_compound_constant(checker, n) &&
        goo_fold_const_int_signed(checker, n, &folded)) {
        const bool fits = constant_fits(&folded, target);
        const bool is_inverted = n->type == AST_UNARY_EXPR && ((const UnaryExprNode*)n)->operator == TOKEN_BIT_XOR;
        if (!fits && !is_inverted) {
            report_constant_overflow(checker, n, &folded, target);
            return 0;
        }
        if (fits && untyped_const_store_int(checker, n, target)) {
            return adapt_untyped_int_rec(checker, n, target, negated, 0);
        }
    }
    return adapt_untyped_int_rec(checker, n, target, negated, checkable);
}

// Float analogue of untyped_const_is_int_rooted: is `n` an untyped-float-constant-
// rooted operand — a bare float literal, a unary -/+ through to one, or an
// arithmetic binop (+,-,*,/ — floats have no `%`) where EACH side is float-
// rooted OR int-rooted for a float context (untyped_const_is_int_rooted(side, 1):
// no shift, and no / or % anywhere in the int subtree — see that function's
// doc comment for both exclusions), with AT LEAST ONE side float-rooted? An
// all-int binop like `1+2` stays int-rooted only (see untyped_const_is_int_rooted)
// — this leg is for a MIXED int+float constant expression, which Go's kind-
// promotion rule makes float overall (e.g. `1 + 0.5`, or `1` meeting an
// already-float-rooted `(2.0*3.0)` sibling). Floats have no shift/^
// operator, so those legs of the int version don't apply here.
//
// Note the asymmetry for `/`: THIS function's own binop leg keeps `/` —
// a division that itself contains a float literal (`0.5 / 2`) is a FLOAT
// division in Go's constant arithmetic (kind promotion happens before the
// divide), exact-or-precision-class, so it may adapt — while an all-INT
// division subtree (`1/2` in `0.5 * (1/2)`) is truncating in Go and is
// excluded via the int-rooted side test above, falling through to a clean
// rejection instead of a silently wrong value.
//
// binary_ops.c's is_float_literal_node duplicates this exact shape
// (cross-referenced by comment rather than shared through a header edit —
// see task-2 brief for the rationale) — change them together.
int untyped_const_take_int(TypeChecker* checker, ASTNode* n, Type* target) {
    if (!type_is_integer(target) || !untyped_const_is_int(checker, n)) { return 0; }
    if (untyped_const_is_int_rooted(checker, n, 0) || !is_constant_int(checker, n)) {
        return untyped_const_adapt_int(checker, n, target, 0, 1) ? 1 : -1;
    }
    if (untyped_const_check_int_fits(checker, n, target) < 0) { return -1; }
    if (!untyped_const_store_int(checker, n, target)) { return 0; }
    n->node_type = target;
    return 1;
}

int untyped_const_is_float_rooted(ASTNode* n) {
    if (!n) { return 0; }
    if (n->type == AST_LITERAL && ((LiteralNode*)n)->literal_type == TOKEN_FLOAT) {
        return 1;
    }
    if (n->type == AST_UNARY_EXPR) {
        // Unary -/+ result type is the operand's type, so `-0.1`, `+0.1` are
        // untyped-rooted through the operand.
        UnaryExprNode* u = (UnaryExprNode*)n;
        if (u->operator == TOKEN_MINUS || u->operator == TOKEN_PLUS) {
            return untyped_const_is_float_rooted(u->operand);
        }
    }
    if (n->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)n;
        if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
            b->operator == TOKEN_MULTIPLY || b->operator == TOKEN_DIVIDE) {
            const bool left_ok  = untyped_const_is_float_rooted(b->left)  || untyped_const_is_int_rooted(NULL, b->left, 1);
            const bool right_ok = untyped_const_is_float_rooted(b->right) || untyped_const_is_int_rooted(NULL, b->right, 1);
            return left_ok && right_ok &&
                   (untyped_const_is_float_rooted(b->left) || untyped_const_is_float_rooted(b->right));
        }
    }
    return 0;
}

// Retype an untyped-float-rooted operand — and, for unary -/+, the unary node
// and its operand recursively, or for an arithmetic binop (+,-,*,/), the
// binop node and BOTH sides recursively — to `target`. Mirrors
// untyped_const_adapt_int. Only ever called after untyped_const_is_float_rooted(n)
// confirmed true, so a binop's sides are each guaranteed float-rooted or
// float-context int-rooted (no shift, /, or %) by that precondition; a
// float-rooted side recurses here, an int-rooted side dispatches to
// untyped_const_adapt_int (which
// stamps node_type = target regardless of target's own kind, so handing it a
// float target is exactly how an int leg of a mixed `1 + 0.5` gets stamped
// float here).
//
// Task 3: `negated` mirrors untyped_const_adapt_int's (flipped only at
// unary MINUS, unchanged at PLUS/binop legs); a float literal leaf is
// range-checked via const_range_check_literal before stamping (float has no `^`,
// so there is no `checkable` parameter to thread here — every float literal
// this function reaches is always checkable). An int-rooted binop side
// dispatches to untyped_const_adapt_int with checkable=1 (that function's
// own `^` handling takes over from there if the side happens to be
// `^`-rooted). Returns 0 the moment a checked literal doesn't fit (error
// already emitted); callers must propagate the failure.
int untyped_const_adapt_float(TypeChecker* checker, ASTNode* n, Type* target,
                                        int negated) {
    if (!n) { return 1; }
    if (n->type == AST_LITERAL && ((LiteralNode*)n)->literal_type == TOKEN_FLOAT) {
        if (!const_range_check_literal(checker, (LiteralNode*)n, target, negated, n->pos)) {
            return 0;
        }
        n->node_type = target;
        return 1;
    }
    if (n->type == AST_UNARY_EXPR) {
        UnaryExprNode* u = (UnaryExprNode*)n;
        if (u->operator == TOKEN_MINUS || u->operator == TOKEN_PLUS) {
            int child_negated = negated;
            if (u->operator == TOKEN_MINUS) {
                child_negated = 1 - negated;  // negated is 0 or 1
            }
            if (!untyped_const_adapt_float(checker, u->operand, target, child_negated)) {  // unary result = operand type
                return 0;
            }
            n->node_type = target;
        }
    }
    if (n->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)n;
        if (b->operator == TOKEN_PLUS || b->operator == TOKEN_MINUS ||
            b->operator == TOKEN_MULTIPLY || b->operator == TOKEN_DIVIDE) {
            int ok = untyped_const_is_float_rooted(b->left)
                ? untyped_const_adapt_float(checker, b->left, target, negated)
                : untyped_const_adapt_int(checker, b->left, target, negated, 1);
            if (!ok) { return 0; }
            ok = untyped_const_is_float_rooted(b->right)
                ? untyped_const_adapt_float(checker, b->right, target, negated)
                : untyped_const_adapt_int(checker, b->right, target, negated, 1);
            if (!ok) { return 0; }
            n->node_type = target; // binop result = operand type
        }
    }
    return 1;
}

// The float type that a context of type `t` gives to a constant, or NULL. For a
// nullable type it is the type inside: codegen wraps the number after that.
Type* untyped_const_float_of_context(Type* t) {
    Type* inner = (t && t->kind == TYPE_NULLABLE) ? t->data.nullable.base_type : t;
    return (inner && type_is_float(inner)) ? inner : NULL;
}

// Does `n` take its type from an operand of the float kind `other`? The two
// predicates find a constant that has no value, for example `1e308 * 10`, so that
// the adapters report it. They read the whole of `n`, and a long chain of
// operands has one kind, so they run only when the kinds differ.
bool untyped_const_is_for_float(TypeChecker* checker, ASTNode* n, const Type* type, const Type* other) {
    if (goo_fold_untyped_const(checker, n, NULL) != GOO_UNTYPED_NONE) { return true; }
    return type->kind != other->kind && (untyped_const_is_float_rooted(n) || untyped_const_is_int_rooted(checker, n, 1));
}

// Gives an untyped constant `value` the float type of its `context`: the type of
// a parameter, a result, a field, an operand. Returns the type that the value has
// after that: the float type, or `type` (its present type) when `value` is no
// untyped constant or the context no float, or NULL after a diagnostic (`1e39`
// in a float32).
//
// Go computes the constant first and then converts the result, so `7 / 2` is 3
// in a float32 too. A float type on each part of the expression cannot give
// that, so the node gets the literal of its result (ast_constant_slot). A bare
// literal needs none. The two adapters at the end take what the fold leaves,
// for example a result that is not finite, and report it.
Type* untyped_const_to_float(TypeChecker* checker, ASTNode* value, Type* type, Type* context) {
    Type* target = untyped_const_float_of_context(context);
    if (!value || !target) { return type; }
    ASTNode** slot = ast_constant_slot(value);
    double folded = 0.0;
    if (slot && !*slot && !checker->in_codegen &&
        goo_fold_untyped_const(checker, value, &folded) != GOO_UNTYPED_NONE) {
        *slot = goo_float_literal_of(folded, value->pos);
    }
    ASTNode* constant = (slot && *slot) ? *slot : value;
    if (untyped_const_is_float_rooted(constant)) {
        if (!untyped_const_adapt_float(checker, constant, target, 0)) { return NULL; }
    } else if (untyped_const_is_int_rooted(checker, constant, 1)) {
        if (!untyped_const_adapt_int(checker, constant, target, 0, 1)) { return NULL; }
    } else {
        return type;
    }
    value->node_type = target;
    return target;
}

// Task 3 bridge for type_checker.c's type_check_var_decl (:800) — a var-decl
// initializer is the ONE typed sink in this checker that does NOT already
// route through the adapters above: type_check_var_decl calls
// type_check_expression on the initializer and leaves it at its checker-
// default INT64/FLOAT64 stamp, relying on codegen_apply_local_init_pipeline's
// later width-coerce step to narrow it to the declared type — which
// TRUNCATES/WRAPS instead of rejecting (`var b int8 = 300` -> 44, the
// original task-3 bug). Mirrors adapt_field_init_value's int/float/
// cross-kind dispatch shape (same untyped_const_is_int_rooted/is_untyped_float_
// rooted gating), but for a var-decl's single initializer expression against
// its declared type, and shares the exact SAME range-checking/stamping code
// (untyped_const_adapt_int/untyped_const_adapt_float) rather than
// duplicating it.
//
// Returns 1 on success (adapted-and-in-range, or nothing adaptable — a
// typed variable/call/conversion RHS, or a non-numeric declared type, is
// left untouched exactly as before), 0 on a range violation (the adapter
// already emitted "constant ... overflows ...").
//
// Review fix: a NULLABLE declared type (`?int8`) wraps a numeric base at
// the type level, but is itself TYPE_NULLABLE, not numeric — so
// `type_is_numeric(declared)` used to bail immediately and `var gz ?int8 =
// 300` skipped range-checking entirely, deferring to codegen's width-coerce
// step, which truncates/wraps instead of rejecting (printed 44). Unwrap to
// the base type FIRST and range-check/stamp against THAT: the literal gets
// stamped as the plain (non-nullable) base type, exactly as it would for a
// non-nullable `var b int8 = 300`. Codegen's nullable auto-wrap
// (codegen_create_nullable_with_value) then receives an already-valid,
// already-narrowed value and just inserts it into the { i1, T } struct's
// slot 1 — it never needs to know a nullable declared type was involved.
int untyped_const_adapt_initializer(TypeChecker* checker, ASTNode* value, Type* declared) {
    if (!value || !declared) { return 1; }
    Type* target = (declared->kind == TYPE_NULLABLE) ? declared->data.nullable.base_type
                                                       : declared;
    if (!target || !type_is_numeric(target)) { return 1; }
    if (type_is_float(target)) {
        return untyped_const_to_float(checker, value, target, target) != NULL;
    }
    if (type_is_integer(target)) {
        if (untyped_const_is_int_rooted(checker, value, 0)) {
            return untyped_const_adapt_int(checker, value, target, 0, 1);
        }
        // Arc 5 (h) sibling: a CONST IDENTIFIER is not a literal leaf, so
        // ident-bearing constant initializers (`const a = 300; var v int8 =
        // a`, or `a + 1`) skipped the per-literal adapter above entirely and
        // codegen's width-coerce step truncated the store (printed 44).
        // Judge the FOLDED value via the shared core (check_const_int_expr_
        // fits — same admission as the arc-4 chan-send gate and the arc-5
        // const-decl gate). The two branches are DISJOINT: is_untyped_int_
        // rooted admits no identifier leaf, so every pure-literal shape
        // keeps the adapter's semantics bit-for-bit (arc 13 closed the old
        // `100 + 100`-into-int8 per-leaf deviation with the whole-fold
        // wrapper) — only shapes the
        // adapter never handled gain a check. Not-applicable (0) — plain
        // variables, calls, comptime-param-tainted — is for the caller,
        // which refuses another integer type (value_assignable).
        if (untyped_const_check_int_fits(checker, value, target) < 0) {
            return 0;
        }
    }
    return 1;
}

int untyped_const_adapt_to_word(TypeChecker* checker, ASTNode* value) {
    if (untyped_int_shape(checker, value, 0) == 0U || !is_constant_int(checker, value)) { return 0; }
    GooConstInt folded;
    if (!goo_fold_const_int_signed(checker, value, &folded)) { return 0; }
    // int32 and uint32 together: -2147483648 to 4294967295.
    const bool negative = folded.sign == GOO_CONST_NEG;
    bool fits = (folded.sign == GOO_CONST_NONNEG) && (folded.bits <= (uint64_t)UINT32_MAX);
    if (negative) {
        fits = (int64_t)folded.bits >= INT32_MIN;
    }
    if (!fits) {
        type_error(checker, value->pos,
                   "extern \"C\": a constant in the variable part has 32 bits. Write int64(x) or uint64(x).");
        return -1;
    }
    const bool is_unsigned = !negative && folded.bits > (uint64_t)INT32_MAX;
    Type* word = type_checker_get_builtin(checker, is_unsigned ? TYPE_UINT32 : TYPE_INT32);
    (void)untyped_const_store_int(checker, value, word);
    value->node_type = word;
    return 1;
}

// Arc 14 (f) bridge for type_checker.c's type_check_switch_stmt: a float-
// literal case expression compared against an INTEGER switch tag (`switch n
// { case 2.5: }`, n an int) needs an adapter, because the constant can be
// integral (`case 2.0:`). Go's rule for a float CONSTANT meeting an integer context is
// the conversion rule (`int(2.5)`'s rule): magnitude must fit AND the value
// must be integral — reuse const_range_check_conversion (the exact check
// a conversion already gets) instead of duplicating it, then stamp the case
// subtree to the tag's width so codegen emits an integer constant in place
// of a float one.
//
// Tri-state, mirroring untyped_const_check_int_fits's contract (the
// other bridge with the same "does this gate even apply" question):
// 0 when `case_expr` is not float-rooted (gate doesn't apply — caller falls
// back to its ordinary type_check_comparison_op path so a genuine kind
// mismatch like a string case still rejects there); 1 when it is float-
// rooted and fits (stamped); -1 when it is float-rooted but rejected (a
// positioned diagnostic was already emitted by check_conversion_operand_
// range, e.g. "constant 2.5 truncated to integer").
int untyped_const_adapt_float_case(TypeChecker* checker, ASTNode* case_expr,
                                      Type* tag_type) {
    if (!case_expr || !tag_type || !untyped_const_is_float_rooted(case_expr)) { return 0; }
    if (!const_range_check_conversion(checker, case_expr, tag_type, 0)) {
        return -1; // overflow or truncation — diagnostic already emitted
    }
    untyped_const_stamp_int(checker, case_expr, tag_type);
    return 1;
}

// A bridge for a shift of a constant by a variable: in `return 1 << n` and
// `uint8(1 << n)`, the constant takes the type of the context (issue #582). A
// constant such as `1 << K` keeps the path of the caller, after a range check.
int untyped_const_adapt_shift(TypeChecker* checker, ASTNode* value, Type* expected) {
    uint64_t folded = 0;
    if (!value || !expected || !type_is_integer(expected) || !untyped_const_is_int_rooted(checker, value, 0)
        || goo_fold_const_int(value, &folded)) {
        return 0;
    }
    if (is_constant_int(checker, value)) {
        return untyped_const_check_int_fits(checker, value, expected) < 0 ? -1 : 0;
    }
    return untyped_const_adapt_int(checker, value, expected, 0, 1) ? 1 : -1;
}

// untyped_const_adapt_shift for `k << n`, with the same results. A constant operand keeps
// its type here, and codegen converts it to the type of the operation.
int untyped_const_adapt_named_shift(TypeChecker* checker, ASTNode* value, Type* expected) {
    const unsigned wanted = INT_SHAPE_NAMED | INT_SHAPE_VARIABLE;
    if ((untyped_int_shape(checker, value, 0) & wanted) != wanted) { return 0; }
    return untyped_const_adapt_int(checker, value, expected, 0, 1) ? 1 : -1;
}

// Retype an untyped-int-constant-rooted case expression — is_untyped_int_
// const_expr's exact shape (a bare literal, a unary MINUS through to one, or
// a binary op whose sides are both recursively const-rooted) — to `target`
// at EVERY level, not just the leaf literal. It is the same-shape companion of
// untyped_const_adapt_int. Only ever
// called AFTER const_range_int_fits has
// confirmed representability (see type_check_switch_stmt, type_checker.c), so no
// range check happens here — pure stamping. codegen_generate_literal reads
// node_type off exactly the literal leaf to pick the emitted constant's
// LLVM width (see expression_codegen.c's TOKEN_INT arm), so stamping the
// whole subtree — not just top-level — is what makes a compound case
// expression (`-5`, `1+2`) emit at the switch tag's width, matching a bare
// literal case (`'\n'`, `300`).
//
// A part can be larger than the target although the whole fits it, so the node gets the
// literal of its result also.
static void stamp_parts(ASTNode* node, Type* target) {
    if (!node) { return; }
    node->node_type = target;
    if (node->type == AST_UNARY_EXPR) {
        stamp_parts(((UnaryExprNode*)node)->operand, target);
    } else if (node->type == AST_BINARY_EXPR) {
        BinaryExprNode* b = (BinaryExprNode*)node;
        stamp_parts(b->left, target);
        stamp_parts(b->right, target);
    } else {
        // A leaf has no parts.
    }
}

void untyped_const_stamp_int(TypeChecker* checker, ASTNode* node, Type* target) {
    (void)untyped_const_store_int(checker, node, target);
    stamp_parts(node, target);
}

// Correctness arc 4 (j): the shared chan-send representability gate, deduped
// from the two send sinks that each carried an inline copy of arc 3's
// literal-only gate (type_check_channel_send_op in expression_checker.c and
// the select-comm send path in type_check_select_stmt, type_checker.c) — and extended
// to close the const-IDENTIFIER fail-open both copies shared: their
// untyped_const_is_int_expr admission is an AST-shape predicate that never
// matches AST_IDENTIFIER, so `const k = 300; ch <- k` into a chan int8 fell
// through to the blanket any-int type_compatible and the receiver printed 44.
// Admission is now "does the checker-aware folder fold it": goo_fold_const_
// int_ctx succeeds exactly when the expression is built entirely from integer
// literals and cached-const identifiers, a superset of the old shape
// predicate (it also folds ^/~ unaries the shape walk never admitted — those
// now get the same representability treatment instead of silently wrapping).
//
// const_range_int_fits wants the negated/bare_literal AST-shape signals of
// the ORIGINAL expression (see its doc comment), which a folded identifier no
// longer has — reconstruction is by shape class:
//   - bare identifier: the resolved const's own type is authoritative (the
//     arc-4 T1 decl fix is what makes its signedness trustworthy for
//     negative folds): a signed const folding negative IS genuinely negative
//     (negated=1); an unsigned const holding a raw > INT64_MAX IS a huge
//     positive, unrepresentable in every signed width (bare_literal=1).
//   - pure literal shape (untyped_const_is_int_expr): arc 3's exact
//     conventions, bit-compatible — including the subtree stamp that makes
//     codegen emit the constant at the element width.
//   - compound with identifier leaves (`k + 100`): top-level shape checks
//     only, bare_literal=0 — inheriting the same documented under-reject
//     deviation class as `0 - 1` (a fold that lands in [2^63, 2^64) via
//     arithmetic reads as huge-positive). NOT stamped: identifier leaves
//     load at their variable's own width, so stamping the literal leaves
//     would fight untyped_const_adapt_int's earlier stamp and hand binary
//     codegen mixed-width operands. Unstamped is safe — codegen_generate_
//     channel_send coerces the send value to the element width regardless,
//     and truncation of a representable value is exact.
//
// Returns 0 if the gate does not apply (caller falls through to its ordinary
// type_compatible check), 1 if the send is representable and handled, -1 if
// rejected (diagnostic already reported at value_expr's position).
//
// Arc 5 (h): the screen->fold->reconstruct->fit core moved to
// untyped_const_check_int_fits below when the typed-const/var decl gates became
// its second and third consumers; this wrapper keeps only what is genuinely
// send-specific — the kind-DIFFERENCE precondition (a same-kind send cannot
// be unrepresentable: the decl gates have no such precondition because
// `const k int64 = 18446744073709551615` is a same-kind, value-level hole)
// and the pure-literal-shape stamp that makes codegen emit the constant at
// the element width.
int untyped_const_gate_send(TypeChecker* checker, ASTNode* value_expr,
                             const Type* value_type, Type* elem_type) {
    if (!checker || !value_expr || !value_type || !elem_type) { return 0; }
    if (!type_is_integer(elem_type) || !type_is_integer(value_type) ||
        elem_type->kind == value_type->kind) {
        return 0;
    }
    int fit = untyped_const_check_int_fits(checker, value_expr, elem_type);
    if (fit > 0 && untyped_const_is_int_expr(value_expr)) {
        untyped_const_stamp_int(checker, value_expr, elem_type);
    }
    return fit;
}

// The shared representability core for every ident-aware constant sink
// (chan-send gate above; typed-const and var decl gates, arc 5 item (h)):
// does `expr`, IF it is a compile-time integer constant the checker-aware
// folder can resolve, fit integer type `target`? Returns 0 when the gate
// simply does not apply — not a foldable constant, a non-integer target, or
// comptime-param-tainted — so callers fall back to their ordinary path; 1
// when the folded value fits; -1 when it does not (the "constant %lld
// overflows %s" diagnostic is emitted here, at expr's position, so all
// consumers report identically).
//
// Comptime-value-param screen (arc-4 review fix): inside a comptime
// function's TEMPLATE body the param is a Variable with a PLACEHOLDER
// const_int_value (1, bound purely for type-validity), which goo_fold_
// const_int_ctx resolves like any cached const — so without this screen
// the gate judged `ch <- 1000000 / n` from n=1 (hard-rejecting valid
// instances, or blessing invalid ones). Same guard the folder's other
// consumers use (see goo_expr_references_comptime_param's doc comment);
// such expressions fall back to the caller's path, judged per-instance by
// codegen as before these gates existed.
//
// const_range_int_fits wants the negated/bare_literal AST-shape signals
// of the ORIGINAL expression (see its doc comment), which a folded
// identifier no longer has — reconstruction is by shape class:
//   - bare identifier: the resolved const's own type is authoritative (the
//     arc-4 T1 decl fix is what makes its signedness trustworthy for
//     negative folds): a signed const folding negative IS genuinely
//     negative (negated=1); an unsigned const holding a raw > INT64_MAX IS
//     a huge positive, unrepresentable in every signed width
//     (bare_literal=1).
//   - pure literal shape (untyped_const_is_int_expr): the arc-3
//     conventions, bit-compatible.
//   - compound with identifier leaves (`k + 100`): top-level shape checks
//     only, bare_literal=0 — inheriting the same documented under-reject
//     deviation class as `0 - 1` (a fold that lands in [2^63, 2^64) via
//     arithmetic reads as huge-positive).
int untyped_const_check_int_fits(TypeChecker* checker, ASTNode* expr,
                              const Type* target) {
    if (!checker || !expr || !target || !type_is_integer(target)) { return 0; }
    if (goo_expr_references_comptime_param(checker, expr)) { return 0; }
    GooConstInt folded;
    if (!goo_fold_const_int_signed(checker, expr, &folded)) {
        return 0;
    }
    const uint64_t raw = folded.bits;

    int negated, bare_literal;
    Variable* pkg_const = goo_lookup_pkg_const(checker, expr);
    if (expr->type == AST_IDENTIFIER || pkg_const) {
        // Arc 12 (p): a `pkg.K` selector const reconstructs its shape
        // signals exactly like a bare local const identifier — the
        // resolved const's own type is authoritative for signedness.
        const Variable* var = pkg_const
            ? pkg_const
            : type_checker_lookup_variable(
                  checker, ((IdentifierNode*)expr)->name);
        const bool var_signed = var && var->type && type_is_signed(var->type);
        negated = 0;
        if (var_signed && (int64_t)raw < 0) {
            negated = 1;
        }
        bare_literal = 0;
        if (!var_signed && raw > (uint64_t)INT64_MAX) {
            bare_literal = 1;
        }
    } else if (untyped_const_is_int_expr(expr)) {
        negated = const_range_is_negated(expr);
        bare_literal = const_range_is_bare_int(expr);
    } else {
        negated = const_range_is_negated(expr);
        bare_literal = 0;
    }
    // The folded sign is exact, so it beats the AST-shape guess: `3 - 10`
    // and `-7 / 2` are negative though neither is a top-level unary minus.
    if (folded.sign == GOO_CONST_NEG) {
        negated = 1;
    }

    if (!const_range_int_fits(raw, target, negated, bare_literal)) {
        type_error(checker, expr->pos, "constant %lld overflows %s",
                   (long long)(int64_t)raw, type_to_string(target));
        return -1;
    }
    return 1;
}

int untyped_const_is_zero(TypeChecker* checker, ASTNode* node) {
    if (!node) {
        return 0;
    }
    uint64_t ival = 0;
    if (goo_fold_const_int_ctx(checker, node, &ival)) {
        return (ival == 0u);
    }
    if (node->type == AST_LITERAL) {
        const LiteralNode* lit = (const LiteralNode*)node;
        if (lit->literal_type == TOKEN_INT) {
            return (literal_strtoull(lit->value, NULL) == 0u);
        }
        if (lit->literal_type == TOKEN_FLOAT) {
            return (const_range_parse_float(lit->value, NULL) == 0.0);
        }
    }
    if (node->type == AST_UNARY_EXPR) {
        UnaryExprNode* u = (UnaryExprNode*)node;
        if (u->operator == TOKEN_PLUS || u->operator == TOKEN_MINUS) {
            return untyped_const_is_zero(checker, u->operand);
        }
    }
    return 0;
}
