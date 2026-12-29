#include "types.h"
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Helper functions for expression type checking

// ---------------------------------------------------------------------------
// Integer constant folding with Go's SIGNED constant semantics.
//
// A folded value is a GooConstInt: a 64-bit pattern plus a sign (see
// include/types.h). That covers [-2^63, 2^64), which holds every int64 and
// every uint64 constant, and keeps the sign that a bare uint64 loses
// (-3 and 2^64-3 are the same bits). Division, remainder and >> need the
// sign, so they run on sign-magnitude form: truncation toward zero, the
// remainder takes the dividend's sign, and >> on a negative value is an
// arithmetic shift (floor).
//
// When an intermediate result leaves [-2^63, 2^64) the sign becomes UNKNOWN
// and `bits` keeps the 64-bit MODULAR result, which is what the old folder
// returned. The modular result stays correct for + - * << & | ^, so
// `1<<64 - 1` still folds to 2^64-1 and callers that only read bits see no
// change. A value with UNKNOWN sign is never given to / % >> (the fold
// fails, so codegen falls back to ordinary run-time code) and never to the
// float conversion (codegen reports an error).
//
// Not __int128: the CompCert ccomp build does not accept it.
// ---------------------------------------------------------------------------

#define CI_SIGN_BIT 0x8000000000000000ULL

GooConstInt const_int_make(uint64_t bits, int sign) {
    GooConstInt c = { bits, sign };
    return c;
}

// Two's complement negation of a 64-bit pattern.
static uint64_t ci_negate_bits(uint64_t v) {
    return ~v + 1ULL;
}

bool const_int_known(GooConstInt a) {
    return a.sign != GOO_CONST_SIGN_UNKNOWN;
}

static bool ci_is_neg(GooConstInt a) {
    return a.sign == GOO_CONST_NEG;
}

// Magnitude of a known value. A NEG pattern has bit 63 set, so its negation
// is the exact magnitude, 2^63 for INT64_MIN included.
static uint64_t ci_mag(GooConstInt a) {
    if (ci_is_neg(a)) {
        return ci_negate_bits(a.bits);
    }
    return a.bits;
}

// Build a result from sign-magnitude. `overflow`, or a negative magnitude
// past 2^63, gives UNKNOWN with the supplied modular bits.
static GooConstInt ci_pack(bool neg, uint64_t mag, bool overflow, uint64_t modular) {
    if (overflow) {
        return const_int_make(modular, GOO_CONST_SIGN_UNKNOWN);
    }
    if (!neg || mag == 0U) {
        return const_int_make(mag, GOO_CONST_NONNEG);
    }
    if (mag <= CI_SIGN_BIT) {
        return const_int_make(ci_negate_bits(mag), GOO_CONST_NEG);
    }
    return const_int_make(modular, GOO_CONST_SIGN_UNKNOWN);
}

// Finish a bitwise result. `ext` is the value of every bit above bit 63 in
// infinite two's complement: true for a negative value, false otherwise.
static GooConstInt ci_from_bits_ext(uint64_t bits, bool ext) {
    if (!ext) {
        return const_int_make(bits, GOO_CONST_NONNEG);
    }
    if ((bits & CI_SIGN_BIT) != 0U) {
        return const_int_make(bits, GOO_CONST_NEG);
    }
    return const_int_make(bits, GOO_CONST_SIGN_UNKNOWN);
}

static GooConstInt ci_addsub(GooConstInt a, GooConstInt b, bool is_sub) {
    uint64_t modular = is_sub ? a.bits - b.bits : a.bits + b.bits;
    if (!const_int_known(a) || !const_int_known(b)) {
        return const_int_make(modular, GOO_CONST_SIGN_UNKNOWN);
    }
    bool an = ci_is_neg(a);
    bool bn = ci_is_neg(b) != is_sub;
    uint64_t am = ci_mag(a);
    uint64_t bm = ci_mag(b);
    if (an == bn) {
        uint64_t mag = am + bm;
        return ci_pack(an, mag, mag < am, modular);
    }
    if (am >= bm) {
        return ci_pack(an, am - bm, false, modular);
    }
    return ci_pack(bn, bm - am, false, modular);
}

static GooConstInt ci_mul(GooConstInt a, GooConstInt b) {
    uint64_t modular = a.bits * b.bits;
    if (!const_int_known(a) || !const_int_known(b)) {
        return const_int_make(modular, GOO_CONST_SIGN_UNKNOWN);
    }
    uint64_t am = ci_mag(a);
    uint64_t bm = ci_mag(b);
    bool overflow = am != 0U && bm > UINT64_MAX / am;
    return ci_pack(ci_is_neg(a) != ci_is_neg(b), am * bm, overflow, modular);
}

// Division and remainder: a zero divisor, or an operand of unknown sign
// (whose true value is lost), fails the fold.
static bool ci_divmod(GooConstInt a, GooConstInt b, bool is_mod, GooConstInt* out) {
    if (!const_int_known(a) || !const_int_known(b)) {
        return false;
    }
    uint64_t am = ci_mag(a);
    uint64_t bm = ci_mag(b);
    if (bm == 0U) {
        return false;
    }
    if (is_mod) {
        *out = ci_pack(ci_is_neg(a), am % bm, false, 0U);
    } else {
        *out = ci_pack(ci_is_neg(a) != ci_is_neg(b), am / bm, false, 0U);
    }
    return true;
}

// A shift count must be a non-negative constant. A negative one never folds
// (Go rejects it at compile time and the checker reports it).
static bool ci_shift_count_ok(GooConstInt r) {
    if (ci_is_neg(r)) {
        return false;
    }
    return const_int_known(r) || (int64_t)r.bits >= 0;
}

static GooConstInt ci_lshift(GooConstInt l, GooConstInt r) {
    uint64_t modular = (r.bits >= 64U) ? 0U : (l.bits << r.bits);
    if (!const_int_known(l) || !const_int_known(r)) {
        return const_int_make(modular, GOO_CONST_SIGN_UNKNOWN);
    }
    uint64_t lm = ci_mag(l);
    if (lm == 0U) {
        return const_int_make(0U, GOO_CONST_NONNEG);
    }
    bool overflow = r.bits >= 64U || (r.bits > 0U && (lm >> (64U - r.bits)) != 0U);
    uint64_t mag = overflow ? 0U : (lm << r.bits);
    return ci_pack(ci_is_neg(l), mag, overflow, modular);
}

static bool ci_rshift(GooConstInt l, GooConstInt r, GooConstInt* out) {
    if (!const_int_known(l) || !const_int_known(r)) {
        return false;
    }
    uint64_t lm = ci_mag(l);
    if (!ci_is_neg(l)) {
        *out = const_int_make(r.bits >= 64U ? 0U : lm >> r.bits, GOO_CONST_NONNEG);
        return true;
    }
    // Arithmetic shift rounds toward minus infinity: -(((m-1) >> r) + 1).
    uint64_t mag = (r.bits >= 64U) ? 1U : ((lm - 1U) >> r.bits) + 1U;
    *out = ci_pack(true, mag, false, 0U);
    return true;
}

// Compare two values; falls back to the old signed-int64 reading of the raw
// bits when a sign is unknown.
bool const_int_less(GooConstInt a, GooConstInt b) {
    if (!const_int_known(a) || !const_int_known(b)) {
        return (int64_t)a.bits < (int64_t)b.bits;
    }
    bool an = ci_is_neg(a);
    bool bn = ci_is_neg(b);
    if (an != bn) {
        return an;
    }
    uint64_t am = ci_mag(a);
    uint64_t bm = ci_mag(b);
    return an ? (am > bm) : (am < bm);
}

bool const_int_unary(int op, GooConstInt v, GooConstInt* out) {
    switch (op) {
        case TOKEN_MINUS:
            if (const_int_known(v)) {
                *out = ci_pack(!ci_is_neg(v), ci_mag(v), false, ci_negate_bits(v.bits));
            } else {
                *out = const_int_make(ci_negate_bits(v.bits), GOO_CONST_SIGN_UNKNOWN);
            }
            return true;
        case TOKEN_PLUS:
            *out = v;
            return true;
        case TOKEN_BIT_XOR: // ^x complement
        case TOKEN_BIT_NOT: // ~x
            if (const_int_known(v)) {
                *out = ci_from_bits_ext(~v.bits, !ci_is_neg(v));
            } else {
                *out = const_int_make(~v.bits, GOO_CONST_SIGN_UNKNOWN);
            }
            return true;
        default:
            return false;
    }
}

// & &^ | ^ on two's complement. The result bits are the plain 64-bit
// operation. The bits above 63 follow from the operands' signs.
static bool ci_fold_bitwise(int op, GooConstInt l, GooConstInt r, GooConstInt* out) {
    uint64_t bits;
    bool ext;
    switch (op) {
        case TOKEN_BIT_AND:
            bits = l.bits & r.bits;
            ext = ci_is_neg(l) && ci_is_neg(r);
            break;
        case TOKEN_AND_NOT: // &^ bit-clear
            bits = l.bits & ~r.bits;
            ext = ci_is_neg(l) && !ci_is_neg(r);
            break;
        case TOKEN_BIT_OR:
            bits = l.bits | r.bits;
            ext = ci_is_neg(l) || ci_is_neg(r);
            break;
        case TOKEN_BIT_XOR:
            bits = l.bits ^ r.bits;
            ext = ci_is_neg(l) != ci_is_neg(r);
            break;
        default:
            return false;
    }
    if (const_int_known(l) && const_int_known(r)) {
        *out = ci_from_bits_ext(bits, ext);
    } else {
        *out = const_int_make(bits, GOO_CONST_SIGN_UNKNOWN);
    }
    return true;
}

bool const_int_binary(int op, GooConstInt l, GooConstInt r, GooConstInt* out) {
    switch (op) {
        case TOKEN_PLUS:
            *out = ci_addsub(l, r, false);
            return true;
        case TOKEN_MINUS:
            *out = ci_addsub(l, r, true);
            return true;
        case TOKEN_MULTIPLY:
            *out = ci_mul(l, r);
            return true;
        case TOKEN_DIVIDE:
            return ci_divmod(l, r, false, out);
        case TOKEN_MODULO:
            return ci_divmod(l, r, true, out);
        case TOKEN_LSHIFT:
            if (!ci_shift_count_ok(r)) {
                return false;
            }
            *out = ci_lshift(l, r);
            return true;
        case TOKEN_RSHIFT:
            return ci_shift_count_ok(r) && ci_rshift(l, r, out);
        default:
            return ci_fold_bitwise(op, l, r, out);
    }
}

static bool ci_fold(TypeChecker* checker, ASTNode* expr, GooConstInt* out);

static bool ci_fold_binary(TypeChecker* checker, BinaryExprNode* b, GooConstInt* out) {
    GooConstInt l;
    GooConstInt r;
    return ci_fold(checker, b->left, &l) && ci_fold(checker, b->right, &r) && const_int_binary(b->operator, l, r, out);
}

// min(a, b, ...) / max(a, b, ...) (Go 1.21): a call to the builtin, never a
// user function of the same name. With no checker there is nothing to
// consult for shadowing, so the context-free fold takes the call at face
// value. A checker-aware caller resolves identifier and selector arguments
// too. The comparison is exact when every sign is known and reads the raw
// bits as signed int64 otherwise (the old behaviour).
static bool ci_fold_minmax(TypeChecker* checker, CallExprNode* call, GooConstInt* out) {
    if (!call->function || call->function->type != AST_IDENTIFIER) {
        return false;
    }
    const char* fname = ((IdentifierNode*)call->function)->name;
    bool is_min = strcmp(fname, "min") == 0;
    if (!is_min && strcmp(fname, "max") != 0) {
        return false;
    }
    if (!call->args || name_is_user_shadowed(checker, fname)) {
        return false;
    }
    GooConstInt acc;
    if (!ci_fold(checker, call->args, &acc)) {
        return false;
    }
    for (ASTNode* a = call->args->next; a; a = a->next) {
        GooConstInt v;
        if (!ci_fold(checker, a, &v)) {
            return false;
        }
        bool take = is_min ? const_int_less(v, acc) : const_int_less(acc, v);
        bool known = const_int_known(acc) && const_int_known(v);
        if (take) {
            acc = v;
        }
        if (!known) {
            acc.sign = GOO_CONST_SIGN_UNKNOWN;
        }
    }
    *out = acc;
    return true;
}

// The binding of a name. The signature pass checks the types before the constants, so
// the length of an array type can name a constant that is not checked yet. It is
// checked at once then, as in type_check_identifier.
static const Variable* declared_value(TypeChecker* checker, const IdentifierNode* ident) {
    const Variable* var = type_checker_lookup_variable(checker, ident->name);
    if (!var && (type_checker_resolve_pending_decl(checker, ident->name, ident->base.pos) > 0)) {
        var = type_checker_lookup_variable(checker, ident->name);
    }
    return var;
}

// Fold with an optional checker. A NULL checker resolves no identifiers or
// selectors, which is the context-free folder.
static bool ci_fold(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    if (!expr || !out) {
        return false;
    }
    switch (expr->type) {
        case AST_LITERAL: {
            LiteralNode* lit = (LiteralNode*)expr;
            if (lit->literal_type != TOKEN_INT) {
                return false;
            }
            // A literal past 2^64 saturates to MaxUint64, as before.
            *out = const_int_make(strtoull(lit->value, NULL, 0), GOO_CONST_NONNEG);
            return true;
        }
        case AST_IDENTIFIER: {
            const Variable* var = checker
                ? declared_value(checker, (const IdentifierNode*)expr)
                : NULL;
            if (!var || !var->has_const_int_value) {
                return false;
            }
            // A float-typed const caches its integer-valued initializer
            // (`const x float64 = 5`), but `x / 2` is float division
            // (2.5), never the integer division this folder performs.
            if (var->type && type_is_float(var->type)) {
                return false;
            }
            *out = const_int_make(var->const_int_value, var->const_int_sign);
            return true;
        }
        case AST_SELECTOR_EXPR: {
            const Variable* exp = checker ? goo_lookup_pkg_const(checker, expr) : NULL;
            if (!exp || !exp->has_const_int_value) {
                return false;
            }
            *out = const_int_make(exp->const_int_value, exp->const_int_sign);
            return true;
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)expr;
            GooConstInt v;
            return ci_fold(checker, u->operand, &v) && const_int_unary(u->operator, v, out);
        }
        case AST_BINARY_EXPR:
            return ci_fold_binary(checker, (BinaryExprNode*)expr, out);
        case AST_CALL_EXPR:
            return ci_fold_minmax(checker, (CallExprNode*)expr, out);
        default:
            return false;
    }
}

int goo_fold_const_int_signed(TypeChecker* checker, ASTNode* expr, GooConstInt* out) {
    return ci_fold(checker, expr, out) ? 1 : 0;
}

// Fold an integer constant expression to its 64-bit pattern and report
// success (the signed core above, minus the sign). Returns 0 for anything
// that is not a compile-time integer constant (identifiers, calls, floats)
// so callers fall back to ordinary codegen. Pure-literal only: const
// identifiers are not resolved here (see goo_fold_const_int_ctx).
int goo_fold_const_int(ASTNode* expr, uint64_t* out) {
    GooConstInt c;
    if (!out || !ci_fold(NULL, expr, &c)) {
        return 0;
    }
    *out = c.bits;
    return 1;
}

int goo_const_int_needs_uint64(const GooConstInt* c, ASTNode* expr) {
    if (c->sign == GOO_CONST_NEG || c->bits <= (uint64_t)INT64_MAX) {
        return 0;
    }
    // An unknown sign is the old ambiguity: only a negative-rooted shape
    // keeps the signed default.
    if (c->sign == GOO_CONST_SIGN_UNKNOWN && is_negated_int_const_expr(expr)) {
        return 0;
    }
    return 1;
}

// Comptime value params Task 3 (fix round 2): see the header doc comment.
// Recurses through the wrapper kinds whose inner type a local declaration
// can nest an array under; every other kind is a no-array leaf. (Function
// types are deliberately not recursed: a comptime param cannot appear in a
// function TYPE's array lengths — declare_function_signature resolves
// signatures before any param binding exists, so such a length was already
// rejected at declaration.)
int goo_type_contains_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                return 1;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Comptime value params (fix round 6, C-r5): see the header doc comment.
// Unlike goo_type_contains_array above, this walk must descend into array
// ELEMENTS — `[2][n]int` carries the flag only on the INNER array type.
int goo_type_contains_comptime_array(const Type* t) {
    while (t) {
        switch (t->kind) {
            case TYPE_ARRAY:
                if (t->data.array.comptime_length) return 1;
                t = t->data.array.element_type;
                break;
            case TYPE_SLICE:
                t = t->data.slice.element_type;
                break;
            case TYPE_POINTER:
                t = t->data.pointer.pointee_type;
                break;
            case TYPE_NULLABLE:
                t = t->data.nullable.base_type;
                break;
            default:
                return 0;
        }
    }
    return 0;
}

// Comptime value params (fix round 4): see the header doc comment. Promoted
// from expression_checker.c's file-local helper (fix round 2's I2 guard)
// when type_from_ast (type_checker.c) became its third consumer — the
// comptime_length stamping on array types.
int goo_expr_references_comptime_param(TypeChecker* checker, ASTNode* expr) {
    if (!expr) return 0;
    switch (expr->type) {
        case AST_IDENTIFIER: {
            Variable* v = type_checker_lookup_variable(checker,
                ((IdentifierNode*)expr)->name);
            return v && v->decl_node && v->decl_node->type == AST_VAR_DECL &&
                   ((VarDeclNode*)v->decl_node)->is_comptime_param;
        }
        case AST_UNARY_EXPR:
            return goo_expr_references_comptime_param(checker,
                ((UnaryExprNode*)expr)->operand);
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            return goo_expr_references_comptime_param(checker, b->left) ||
                   goo_expr_references_comptime_param(checker, b->right);
        }
        default:
            return 0;
    }
}

// Arc 12 (p): the single `pkg.K` resolution point (see header). Shape:
// AST_SELECTOR_EXPR whose base is a bare identifier naming an imported
// package's marker Variable (Variable->package != NULL, stamped by the
// import seeding in type_checker.c); the selector then resolves against
// that package's exports scope. Anything else — including a struct-field
// selector whose base variable coincidentally exists — returns NULL
// because a struct-typed base Variable never carries ->package.
Variable* goo_lookup_pkg_const(TypeChecker* checker, const ASTNode* expr) {
    if (!checker || !expr || expr->type != AST_SELECTOR_EXPR) return NULL;
    const SelectorExprNode* sel = (const SelectorExprNode*)expr;
    if (!sel->expr || sel->expr->type != AST_IDENTIFIER || !sel->selector) return NULL;
    Variable* marker = type_checker_lookup_variable(
        checker, ((const IdentifierNode*)sel->expr)->name);
    if (!marker || !marker->package) return NULL;
    return scope_lookup_variable(marker->package->exports, sel->selector);
}

// Checker-aware sibling of goo_fold_const_int (see header): additionally
// resolves AST_IDENTIFIER against checker's scope chain, using the constant's
// cached integer value and sign (Variable->const_int_value and
// const_int_sign, set by type_check_const_decl when its RHS folds), and
// recurses through unary/binary operators WITH the same checker context so a
// const-expression built on a const-identifier (`[N+1]int`) folds too.
// Arc 12 (p): a `pkg.K` selector resolves through goo_lookup_pkg_const the
// same way (the export copy carries the const cache, see
// package_export_filter).
int goo_fold_const_int_ctx(TypeChecker* checker, ASTNode* expr, uint64_t* out) {
    GooConstInt c;
    if (!out || !ci_fold(checker, expr, &c)) {
        return 0;
    }
    *out = c.bits;
    return 1;
}

// Float sibling of goo_fold_const_int_ctx (see types.h). An integer-valued
// const resolves through its cached integer, read as signed, so `const n = 2`
// works as an angle. Every arm returns 0 rather than a guess: --emit-qasm3
// refuses an angle that does not fold, and a wrong constant is worse than a
// refusal.
static int fold_float_literal(LiteralNode* lit, double* out) {
    GOO_ASSERT(lit != NULL);
    GOO_ASSERT(out != NULL);
    if (lit->value == NULL) {
        return 0;
    }
    if (lit->literal_type == TOKEN_INT) {
        uint64_t u = 0;
        if (!goo_fold_const_int(&lit->base, &u)) {
            return 0;
        }
        *out = (double)(int64_t)u;
        return 1;
    }
    if (lit->literal_type != TOKEN_FLOAT) {
        return 0;
    }
    // Go allows `1_000.5`: strtod stops at the underscore, so copy without it.
    // A literal too long for the buffer is refused, never cut short.
    char clean[64];
    size_t k = 0;
    for (size_t i = 0; lit->value[i] != '\0'; i++) {
        if (lit->value[i] == '_') {
            continue;
        }
        if (k + 1U >= sizeof(clean)) {
            return 0;
        }
        clean[k++] = lit->value[i];
    }
    clean[k] = '\0';
    if (k == 0U) {
        return 0;
    }
    char* end = NULL;
    errno = 0;
    double v = strtod(clean, &end);
    if (errno != 0 || end == NULL || *end != '\0') {
        return 0;
    }
    *out = v;
    return 1;
}

// The float constants of Go's math package, as float64. One table serves the
// type checker, codegen and the fold, so the three cannot disagree on a name.
int goo_math_const(const char* name, double* out) {
    static const struct { const char* name; double value; } k[] = {
        { "Pi",    3.14159265358979323846264338327950288419716939937510582097494459 },
        { "E",     2.71828182845904523536028747135266249775724709369995957496696763 },
        { "Sqrt2", 1.41421356237309504880168872420969807856967187537694807317667974 },
        { "Phi",   1.61803398874989484820458683436563811772030917980576286213544862 },
        { "Ln2",   0.693147180559945309417232121458176568075500134360255254120680009 },
    };
    GOO_ASSERT(out != NULL);
    if (name == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        if (strcmp(k[i].name, name) == 0) {
            *out = k[i].value;
            return 1;
        }
    }
    return 0;
}

static int fold_float_var(const Variable* var, double* out) {
    GOO_ASSERT(out != NULL);
    if (var == NULL) {
        return 0;
    }
    if (var->has_const_float_value) {
        *out = var->const_float_value;
        return 1;
    }
    if (var->has_const_int_value) {
        *out = (double)(int64_t)var->const_int_value;
        return 1;
    }
    return 0;
}

// `math.Pi`. The math shim exports no Variable, so its constants come from the table.
static int fold_math_selector(TypeChecker* checker, const SelectorExprNode* sel, double* out) {
    if (checker == NULL || sel->expr == NULL || sel->expr->type != AST_IDENTIFIER) {
        return 0;
    }
    const Variable* marker = type_checker_lookup_variable(checker, ((const IdentifierNode*)sel->expr)->name);
    return marker != NULL && marker->package != NULL && marker->package->import_path != NULL &&
           strcmp(marker->package->import_path, "math") == 0 && goo_math_const(sel->selector, out);
}

// The fold uses float64 arithmetic, not Go's exact (arbitrary precision)
// constant arithmetic. `0.1+0.2` folds to 0.30000000000000004 here where Go
// gives exactly 0.3. A caller that prints the result (--emit-qasm3) prints the
// float64 value, which can differ from Go's in the last digits.
int goo_fold_const_float_ctx(TypeChecker* checker, ASTNode* expr, double* out) {
    if (expr == NULL || out == NULL) {
        return 0;
    }
    switch (expr->type) {
        case AST_LITERAL:
            return fold_float_literal((LiteralNode*)expr, out);
        case AST_IDENTIFIER: {
            const IdentifierNode* id = (const IdentifierNode*)expr;
            const Variable* var = (checker != NULL) ? type_checker_lookup_variable(checker, id->name) : NULL;
            return fold_float_var(var, out);
        }
        case AST_SELECTOR_EXPR: {
            return fold_math_selector(checker, (const SelectorExprNode*)expr, out)
                   || fold_float_var(goo_lookup_pkg_const(checker, expr), out);
        }
        case AST_UNARY_EXPR: {
            UnaryExprNode* u = (UnaryExprNode*)expr;
            double v = 0.0;
            if (!goo_fold_const_float_ctx(checker, u->operand, &v)) {
                return 0;
            }
            if (u->operator == TOKEN_MINUS) {
                *out = -v;
                return 1;
            }
            if (u->operator == TOKEN_PLUS) {
                *out = v;
                return 1;
            }
            return 0;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            double l = 0.0;
            double r = 0.0;
            double v = 0.0;
            if (!goo_fold_const_float_ctx(checker, b->left, &l) ||
                !goo_fold_const_float_ctx(checker, b->right, &r)) {
                return 0;
            }
            switch (b->operator) {
                case TOKEN_PLUS:     v = l + r; break;
                case TOKEN_MINUS:    v = l - r; break;
                case TOKEN_MULTIPLY: v = l * r; break;
                case TOKEN_DIVIDE:
                    if (r == 0.0) {
                        return 0;
                    }
                    v = l / r;
                    break;
                default:
                    return 0;
            }
            // NaN and infinity both fail the finite test: v - v is not 0.
            if (v - v != 0.0) {
                return 0;
            }
            GOO_ASSERT(v - v == 0.0);
            *out = v;
            return 1;
        }
        default:
            return 0;
    }
}

// The value of an untyped constant: `integer` for GOO_UNTYPED_INT, `real` for GOO_UNTYPED_FLOAT.
typedef struct {
    GooUntypedKind kind;
    GooConstInt integer;
    double real;
} UntypedConst;

static const UntypedConst UNTYPED_NOTHING = { GOO_UNTYPED_NONE, { 0, GOO_CONST_SIGN_UNKNOWN }, 0.0 };

static UntypedConst untyped_of_int(bool folded, GooConstInt value) {
    UntypedConst c = UNTYPED_NOTHING;
    if (folded && value.sign != GOO_CONST_SIGN_UNKNOWN) {
        c.kind = GOO_UNTYPED_INT;
        c.integer = value;
    }
    return c;
}

static UntypedConst untyped_of_float(double value) {
    UntypedConst c = UNTYPED_NOTHING;
    // NaN and infinity both fail the finite test: v - v is not 0.
    if (value - value == 0.0) {
        c.kind = GOO_UNTYPED_FLOAT;
        // A constant has no negative zero: `-(0 / 2.5)` is 0.
        c.real = (value == 0.0) ? 0.0 : value;
    }
    return c;
}

static double untyped_as_float(UntypedConst c) {
    if (c.kind == GOO_UNTYPED_FLOAT) { return c.real; }
    return (c.integer.sign == GOO_CONST_NEG) ? (double)(int64_t)c.integer.bits : (double)c.integer.bits;
}

static UntypedConst untyped_literal(LiteralNode* lit) {
    double real = 0.0;
    if (lit->literal_type == TOKEN_FLOAT) {
        return fold_float_literal(lit, &real) ? untyped_of_float(real) : UNTYPED_NOTHING;
    }
    GooConstInt value = UNTYPED_NOTHING.integer;
    const bool folded = goo_fold_const_int_signed(NULL, (ASTNode*)lit, &value) != 0;
    return untyped_of_int(folded, value);
}

static UntypedConst untyped_variable(const Variable* var) {
    if (var == NULL || !var->is_untyped_const) { return UNTYPED_NOTHING; }
    if (var->has_const_int_value) {
        const GooConstInt value = { var->const_int_value, var->const_int_sign };
        return untyped_of_int(true, value);
    }
    return var->has_const_float_value ? untyped_of_float(var->const_float_value) : UNTYPED_NOTHING;
}

static UntypedConst untyped_unary(int op, UntypedConst v) {
    if (v.kind == GOO_UNTYPED_FLOAT) {
        switch (op) {
            case TOKEN_MINUS: return untyped_of_float(-v.real);
            case TOKEN_PLUS:  return v;
            default:          return UNTYPED_NOTHING;
        }
    }
    GooConstInt value = UNTYPED_NOTHING.integer;
    const bool folded = v.kind == GOO_UNTYPED_INT && const_int_unary(op, v.integer, &value);
    return untyped_of_int(folded, value);
}

static UntypedConst untyped_binary(int op, UntypedConst l, UntypedConst r) {
    if (l.kind == GOO_UNTYPED_INT && r.kind == GOO_UNTYPED_INT) {
        GooConstInt value = UNTYPED_NOTHING.integer;
        const bool folded = const_int_binary(op, l.integer, r.integer, &value);
        return untyped_of_int(folded, value);
    }
    const double a = untyped_as_float(l);
    const double b = untyped_as_float(r);
    switch (op) {
        case TOKEN_PLUS:     return untyped_of_float(a + b);
        case TOKEN_MINUS:    return untyped_of_float(a - b);
        case TOKEN_MULTIPLY: return untyped_of_float(a * b);
        case TOKEN_DIVIDE:   return (b != 0.0) ? untyped_of_float(a / b) : UNTYPED_NOTHING;
        default:             return UNTYPED_NOTHING;
    }
}

static UntypedConst untyped_fold(TypeChecker* checker, ASTNode* expr);

// The right side first: a long chain is deep on the left, and a variable on the
// right ends the fold there.
static UntypedConst untyped_fold_binary(TypeChecker* checker, BinaryExprNode* b) {
    const UntypedConst r = untyped_fold(checker, b->right);
    if (r.kind == GOO_UNTYPED_NONE) { return UNTYPED_NOTHING; }
    const UntypedConst l = untyped_fold(checker, b->left);
    return (l.kind == GOO_UNTYPED_NONE) ? UNTYPED_NOTHING : untyped_binary(b->operator, l, r);
}

static UntypedConst untyped_fold(TypeChecker* checker, ASTNode* expr) {
    if (expr == NULL) { return UNTYPED_NOTHING; }
    double real = 0.0;
    switch (expr->type) {
        case AST_LITERAL:
            return untyped_literal((LiteralNode*)expr);
        case AST_IDENTIFIER:
            return untyped_variable(checker ? type_checker_lookup_variable(checker, ((IdentifierNode*)expr)->name) : NULL);
        case AST_SELECTOR_EXPR:
            return fold_math_selector(checker, (const SelectorExprNode*)expr, &real)
                       ? untyped_of_float(real) : untyped_variable(goo_lookup_pkg_const(checker, expr));
        case AST_UNARY_EXPR:
            return untyped_unary(((UnaryExprNode*)expr)->operator, untyped_fold(checker, ((UnaryExprNode*)expr)->operand));
        case AST_BINARY_EXPR:
            return untyped_fold_binary(checker, (BinaryExprNode*)expr);
        default:
            return UNTYPED_NOTHING;
    }
}

GooUntypedKind goo_fold_untyped_const(TypeChecker* checker, ASTNode* expr, double* out) {
    const UntypedConst c = untyped_fold(checker, expr);
    if (out != NULL && c.kind != GOO_UNTYPED_NONE) { *out = untyped_as_float(c); }
    return c.kind;
}

ASTNode* goo_float_literal_of(double value, Position pos) {
    char text[32];
    (void)snprintf(text, sizeof(text), "%.15g", value);
    LiteralNode* literal = ast_literal_new(TOKEN_FLOAT, text, pos);
    double parsed = 0.0;
    if (literal != NULL && fold_float_literal(literal, &parsed) && parsed == value) {
        return (ASTNode*)literal;
    }
    ast_node_free((ASTNode*)literal);
    (void)snprintf(text, sizeof(text), "%.17g", value);
    return (ASTNode*)ast_literal_new(TOKEN_FLOAT, text, pos);
}

ASTNode* goo_int_literal_of(const GooConstInt* value, Type* type, Position pos) {
    const bool is_negative = value->sign == GOO_CONST_NEG;
    const uint64_t magnitude = is_negative ? (UINT64_C(0) - value->bits) : value->bits;
    char text[32];
    (void)snprintf(text, sizeof(text), "%llu", (unsigned long long)magnitude);
    ASTNode* literal = (ASTNode*)ast_literal_new(TOKEN_INT, text, pos);
    literal->node_type = type;
    if (!is_negative) {
        return literal;
    }
    ASTNode* negation = (ASTNode*)ast_unary_expr_new(TOKEN_MINUS, literal, pos);
    negation->node_type = type;
    return negation;
}

// Fold a compile-time string constant — string literals joined by `+` — into a
// freshly malloc'd byte buffer (see header). Recurses over `+` binary nodes and
// concatenates the decoded bytes, preserving embedded NULs via each literal's
// stored length. Returns 0 (and allocates nothing kept) for any non-string-
// literal-concatenation node, so callers fall back to ordinary codegen.
int goo_fold_const_string(ASTNode* expr, char** out, size_t* out_len) {
    return goo_fold_const_string_ctx(NULL, expr, out, out_len);
}

// A malloc'd copy of `len` bytes with a NUL after them, or NULL.
static char* const_string_dup(const char* bytes, size_t len) {
    char* buf = (char*)malloc(len + (size_t)1);
    if (!buf) {
        return NULL;
    }
    if (len > (size_t)0) {
        memcpy(buf, bytes, len);
    }
    buf[len] = '\0';
    return buf;
}

int goo_fold_const_string_ctx(TypeChecker* checker, ASTNode* expr, char** out, size_t* out_len) {
    if (!expr || !out || !out_len) return 0;
    switch (expr->type) {
        case AST_IDENTIFIER:
        case AST_SELECTOR_EXPR: {
            if (!checker) {
                return 0;
            }
            const Variable* var = expr->type == AST_IDENTIFIER
                ? type_checker_lookup_variable(checker, ((IdentifierNode*)expr)->name)
                : goo_lookup_pkg_const(checker, expr);
            if (!var || !var->has_const_string_value) {
                return 0;
            }
            // The flag and the buffer are set together
            // (variable_set_const_string), and the copy below reads the buffer.
            GOO_ASSERT(var->const_string_value != NULL);
            char* buf = const_string_dup(var->const_string_value, var->const_string_len);
            if (!buf) {
                return 0;
            }
            *out = buf;
            *out_len = var->const_string_len;
            return 1;
        }
        case AST_LITERAL: {
            LiteralNode* lit = (LiteralNode*)expr;
            if (lit->literal_type != TOKEN_STRING) return 0;
            char* buf = (char*)malloc(lit->length + 1);
            if (!buf) return 0;
            if (lit->length > 0) memcpy(buf, lit->value, lit->length);
            buf[lit->length] = '\0';
            *out = buf;
            *out_len = lit->length;
            return 1;
        }
        case AST_BINARY_EXPR: {
            BinaryExprNode* b = (BinaryExprNode*)expr;
            if (b->operator != TOKEN_PLUS) return 0; // only concatenation folds
            char *lbuf = NULL, *rbuf = NULL;
            size_t llen = 0, rlen = 0;
            if (!goo_fold_const_string_ctx(checker, b->left, &lbuf, &llen)) return 0;
            if (!goo_fold_const_string_ctx(checker, b->right, &rbuf, &rlen)) { free(lbuf); return 0; }
            char* buf = (char*)malloc(llen + rlen + 1);
            if (!buf) { free(lbuf); free(rbuf); return 0; }
            if (llen > 0) memcpy(buf, lbuf, llen);
            if (rlen > 0) memcpy(buf + llen, rbuf, rlen);
            buf[llen + rlen] = '\0';
            free(lbuf);
            free(rbuf);
            *out = buf;
            *out_len = llen + rlen;
            return 1;
        }
        default:
            return 0;
    }
}

// Result type of an integer binary operation. Go requires both operands to
// share a type (untyped constants adapt to the other operand); Goo approximates
// that adaptation and — crucially — preserves the operand's WIDTH and SIGNEDNESS
// rather than collapsing everything that isn't int64 to int32, which silently
// turned uint64/uint arithmetic into int32 and broke every unsigned stdlib
// function. For a shift, Go fixes the result type to the LEFT operand's type
// regardless of the (count) right operand.
static Type* integer_binop_result_type(Type* left, Type* right, int is_shift) {
    if (is_shift) return left;                    // Go: shift result = left type
    if (left->kind == right->kind) return left;
    // One side is int64 — the default type of an untyped integer constant (Go's
    // `int`). Adopt the other, sized operand, the common `uint64 op 1` /
    // `1 op uint64` case. (The shape-based literal adaptation in
    // type_check_binary_expr handles most of these earlier; this is the
    // fallback for a constant that reached here still int64-typed.)
    if (left->kind == TYPE_INT64) return right;
    if (right->kind == TYPE_INT64) return left;
    // Two distinct sized integer types (rare without an explicit conversion in
    // well-typed Go): widen to the larger; on a tie keep the left operand.
    return (type_size(right) > type_size(left)) ? right : left;
}

Type* type_check_arithmetic_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos) {
    if (!checker || !left_type || !right_type) return NULL;

    // String concatenation: in Go, `+` is overloaded for strings. When both
    // operands are strings, the result is a string (lowered to a
    // goo_string_concat call in codegen). No other arithmetic op applies to
    // strings.
    if (op == TOKEN_PLUS &&
        left_type->kind == TYPE_STRING && right_type->kind == TYPE_STRING) {
        return type_checker_get_builtin(checker, TYPE_STRING);
    }

    // Both operands must be numeric
    if (!type_is_numeric(left_type) || !type_is_numeric(right_type)) {
        // try-precedence hint (P2.8 T4.4, diagnostic only — precedence is
        // unchanged, see the design doc's out-of-scope list): TRY is %right
        // and binds looser than arithmetic (parser.y), so `try f() + 1`
        // parses as `try (f() + 1)` and the arithmetic check sees the raw
        // !T operand and dies here with no clue why. When either operand is
        // an error union, append a hint toward the fix instead of leaving
        // the user to rediscover TRY's precedence from first principles.
        if (type_is_error_union(left_type) || type_is_error_union(right_type)) {
            type_error(checker, pos,
                       "Arithmetic operation requires numeric operands — "
                       "error unions must be unwrapped before arithmetic — "
                       "did you mean (try f()) + 1?");
        } else {
            type_error(checker, pos, "Arithmetic operation requires numeric operands");
        }
        return NULL;
    }

    // `%` is not defined on floats — Go rejects it ("invalid operation:
    // operator % not defined on g (variable of type float64)") and so must
    // Goo. The float-promotion branch below only decides which float WIDTH
    // wins; it never asks whether the operator applies to floats at all, so
    // a same-kind float `%` (e.g. `g % g`, `g % 2.0`, both operands already
    // float64) sailed through here as a well-typed float64 expression.
    // Codegen's TOKEN_MODULO arm is integer-only (no frem is ever emitted),
    // so the mistyped node reached codegen and crashed there with two
    // opaque, unactionable errors ("Failed to generate binary operation"
    // then "Failed to generate initializer") instead of a checker
    // diagnostic. A cross-KIND float/int `%` (e.g. `g % 2`) is already
    // caught earlier by type_check_binary_expr's cross-kind rejection block
    // (TOKEN_MODULO is excluded from that block's adaptation, so the
    // mismatch falls through to its own clean rejection) — this check is
    // what closes the remaining same-kind-float gap.
    if (op == TOKEN_MODULO && (type_is_float(left_type) || type_is_float(right_type))) {
        Type* float_operand = type_is_float(left_type) ? left_type : right_type;
        type_error(checker, pos, "operator %% not defined on %s", type_to_string(float_operand));
        return NULL;
    }

    // For now, return the "larger" type (simple promotion rules)
    if (type_is_float(left_type) || type_is_float(right_type)) {
        if (left_type->kind == TYPE_FLOAT64 || right_type->kind == TYPE_FLOAT64) {
            return type_checker_get_builtin(checker, TYPE_FLOAT64);
        } else {
            return type_checker_get_builtin(checker, TYPE_FLOAT32);
        }
    } else {
        // Integer arithmetic — preserve operand width AND signedness (uint64
        // arithmetic stays uint64, not collapsed to int32).
        return integer_binop_result_type(left_type, right_type, 0);
    }
}

// T3 (P2.5): payload kinds with an existing equality lowering — int/float/
// bool/string/pointer — the exact restriction the design settles on
// ("restrict v1 to payload types that already have == "). Anything else
// (struct being the concrete acceptance case) is rejected by the NULLABLE
// comparison arms below with a positioned diagnostic instead of being
// silently accepted by type_equals' kind-only struct fallback (a known,
// out-of-scope gap) and left to crash codegen with "Failed to generate
// binary operation".
static int type_nullable_payload_supports_equality(const Type* t) {
    if (!t) return 0;
    return type_is_integer(t) || type_is_float(t) ||
           t->kind == TYPE_BOOL || t->kind == TYPE_STRING || t->kind == TYPE_POINTER;
}

// T3: are two nullable payload types the kind of "compatible" that permits
// comparing them? Deliberately NOT type_compatible — that predicate was
// written for ASSIGNMENT direction (its TYPE_NULLABLE arm only recurses
// into the base type when NULLABLE is the `to` argument), which is exactly
// what produced the direction-sensitive bug this task fixes (`T == ?T`
// accepted, `?T == T` rejected). A same-CATEGORY pair (both integer, or
// both float) is comparable at any width — codegen widens the narrower
// payload to match, mirroring codegen_create_nullable_with_value's
// sign/zero-extend precedent for wrapping a narrow literal into a wide
// nullable slot. Anything else (bool/string/pointer, or a genuine kind
// mismatch) falls back to exact type_equals — no int<->float promotion,
// which codegen has no mixed-kind lowering for.
static int type_nullable_bases_comparable(const Type* a, const Type* b) {
    if (type_is_integer(a) && type_is_integer(b)) return 1;
    if (type_is_float(a) && type_is_float(b)) return 1;
    return type_equals(a, b);
}

Type* type_check_comparison_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos) {
    if (!checker || !left_type || !right_type) return NULL;

    // Comparison operations return boolean
    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);

    // An int and a float never compare: Go has no implicit conversion, and
    // codegen has one instruction for two ints or two floats.
    if ((type_is_integer(left_type) && type_is_float(right_type)) ||
        (type_is_float(left_type) && type_is_integer(right_type))) {
        type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                   type_to_string(left_type), type_to_string(right_type));
        return NULL;
    }

    // ?T == nil / nil == ?T: nil (TYPE_UNKNOWN) is always comparable to
    // any nullable type. Codegen reads the is_null flag directly — no
    // struct-to-nil LLVM comparison is emitted.
    if ((type_is_nullable(left_type) && right_type->kind == TYPE_UNKNOWN) ||
        (left_type->kind == TYPE_UNKNOWN && type_is_nullable(right_type))) {
        return bool_type;
    }

    // funcval == nil / nil == funcval (queue #3): a function value is only
    // comparable to nil, and only with == / != (Go forbids ordering and
    // funcval-to-funcval comparison). Codegen reads the fn-ptr word and
    // compares it to null — no struct-to-nil LLVM comparison is emitted.
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        ((left_type->kind == TYPE_FUNCTION && right_type->kind == TYPE_UNKNOWN) ||
         (left_type->kind == TYPE_UNKNOWN && right_type->kind == TYPE_FUNCTION))) {
        return bool_type;
    }

    // iface == nil / nil == iface (RTTI follow-up): an interface value is
    // comparable to nil, with == / != only (Go forbids ordering; v1 also
    // defers interface-to-interface comparison). nil is TYPE_UNKNOWN. Codegen
    // reads the {vtable, data} words and tests both null, mirroring the
    // type-switch `case nil:` path so the two agree.
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        ((left_type->kind == TYPE_INTERFACE && right_type->kind == TYPE_UNKNOWN) ||
         (left_type->kind == TYPE_UNKNOWN && right_type->kind == TYPE_INTERFACE))) {
        return bool_type;
    }

    // pointer/slice/map/chan == nil / nil == ... (P2.2 option A): the
    // remaining four Go-compatible bare-nil kinds (func handled above).
    // == / != only — Go forbids ordering pointer/slice/map/chan against
    // anything, nil included. Codegen reads the pointer word directly (a
    // slice extracts its backing-ptr field first) — no struct-to-nil LLVM
    // comparison beyond that single icmp is emitted.
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        (((left_type->kind == TYPE_POINTER || left_type->kind == TYPE_SLICE ||
           left_type->kind == TYPE_MAP || left_type->kind == TYPE_CHANNEL) &&
          right_type->kind == TYPE_UNKNOWN) ||
         (left_type->kind == TYPE_UNKNOWN &&
          (right_type->kind == TYPE_POINTER || right_type->kind == TYPE_SLICE ||
           right_type->kind == TYPE_MAP || right_type->kind == TYPE_CHANNEL)))) {
        return bool_type;
    }

    // slice == slice / map == map / func == func, NEITHER operand nil (F2
    // follow-up to P2.2): Go allows these three kinds to compare ONLY to
    // nil, never to another value of their own kind (unlike pointer/chan,
    // which support full identity comparison — see the arm just below).
    // The nil-literal arms above already handle <kind> vs nil, so by the
    // time we reach here neither operand is TYPE_UNKNOWN; any same-kind
    // pair is genuinely two non-nil values. Without this explicit reject,
    // the generic type_compatible fallback further down would silently
    // ACCEPT identically-typed slice/map/func operands (type_equals treats
    // matching element/signature types as compatible) and hand codegen an
    // expression it cannot lower — a checker-accepts/codegen-dies split
    // (the accidental "Failed to generate binary operation" every one of
    // these produced before this arm existed). Message shape mirrors Go's
    // own: "invalid operation: ... (slice can only be compared to nil)".
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        left_type->kind == right_type->kind &&
        (left_type->kind == TYPE_SLICE || left_type->kind == TYPE_MAP ||
         left_type->kind == TYPE_FUNCTION)) {
        const char* kind_name = left_type->kind == TYPE_SLICE ? "slice"
                               : left_type->kind == TYPE_MAP ? "map" : "func";
        type_error(checker, pos,
                  "invalid operation: %s %s %s (%s can only be compared to nil)",
                  type_to_string(left_type), op == TOKEN_EQ ? "==" : "!=",
                  type_to_string(right_type), kind_name);
        return NULL;
    }

    // struct == struct where the struct is NON-comparable (has a slice/map/
    // func field): Go rejects this statically ("invalid operation: a == b
    // (struct containing []int cannot be compared)"). Without this arm the
    // generic type_compatible fallback below would ACCEPT it (matching struct
    // types are compatible) and hand codegen a comparison that has no lowering.
    // An INTERFACE field is Go-legal but the v1 comparator cannot lower it, so
    // it gets its own loud wall instead of a silent wrong result. A comparable
    // struct falls through to the generic arm and codegen's struct comparator.
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        left_type->kind == TYPE_STRUCT && right_type->kind == TYPE_STRUCT &&
        type_compatible(left_type, right_type)) {
        int unsupported = 0;
        const Type* bad = type_struct_uncomparable_field(left_type, &unsupported);
        if (bad && unsupported) {
            type_error(checker, pos,
                      "invalid operation: %s %s %s (struct containing an interface field is not "
                      "supported yet: comparing it needs a run-time dynamic compare)",
                      type_to_string(left_type), op == TOKEN_EQ ? "==" : "!=",
                      type_to_string(right_type));
            return NULL;
        }
        if (bad) {
            type_error(checker, pos,
                      "invalid operation: %s %s %s (struct containing %s cannot be compared)",
                      type_to_string(left_type), op == TOKEN_EQ ? "==" : "!=",
                      type_to_string(right_type), type_to_string(bad));
            return NULL;
        }
    }

    // pointer == pointer / chan == chan, NEITHER operand nil (F2 follow-up
    // to P2.2): Go allows two pointers to compare by address (identity) and
    // two channels to compare by identity — DISTINCT from the slice/map/
    // func reject just above, which Go restricts to nil-only. The generic
    // type_compatible fallback further down would already accept this
    // (same pointee/element type via type_equals), so this arm exists to
    // DOCUMENT that ptr/chan identity comparison is intentional, not an
    // accidental byproduct — codegen has an explicit lowering for exactly
    // this case (icmp eq on the pointer word; see
    // codegen_generate_binary_expr's TOKEN_EQ/TOKEN_NE cases). A
    // mismatched pointee/element type (e.g. *int vs *string) does not
    // match this arm (left_type->kind == right_type->kind still holds, but
    // type_compatible fails) and falls through to the generic
    // "incompatible types" rejection below, same as before.
    if ((op == TOKEN_EQ || op == TOKEN_NE) &&
        left_type->kind == right_type->kind &&
        (left_type->kind == TYPE_POINTER || left_type->kind == TYPE_CHANNEL) &&
        (type_compatible(left_type, right_type) || type_compatible(right_type, left_type))) {
        return bool_type;
    }

    // Ordered comparison (< <= > >=) against nil is never valid for any of
    // the five reference-like kinds — Go: "operator < not defined on
    // pointer". Without this explicit gate, `nil < p` would slip through
    // the generic type_compatible fallback below: type_compatible is an
    // ASSIGNMENT-compatibility predicate (now accepts nil for these five
    // kinds per P2.2 option A) that doesn't know which operator is being
    // checked, so TYPE_UNKNOWN reads as compatible regardless of op. ==/!=
    // are the dedicated arms above (func's and this one's) and are
    // unaffected by this guard.
    if (op != TOKEN_EQ && op != TOKEN_NE) {
        if ((type_is_nilable_ref_kind(left_type) && right_type->kind == TYPE_UNKNOWN) ||
            (left_type->kind == TYPE_UNKNOWN && type_is_nilable_ref_kind(right_type))) {
            type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                      type_to_string(left_type), type_to_string(right_type));
            return NULL;
        }
    }

    // ?a == ?b / T == ?b / ?a == T (T3, P2.5): tag-aware nullable equality,
    // symmetric in both mixed-operand orders. REPLACES the accidental
    // asymmetric acceptance the generic type_compatible fallback below
    // produced for `T == ?T` while rejecting the flipped `?T == T` (see
    // type_nullable_bases_comparable's comment) — this arm must run before
    // that fallback so neither shape ever reaches it. Reached only when
    // neither operand is the bare nil literal (that shape returned via the
    // ?T==nil arm at the top of this function).
    if (type_is_nullable(left_type) || type_is_nullable(right_type)) {
        // Ordered comparisons on any nullable operand are never valid —
        // without this guard `?int < ?int` would fall through to the
        // direction/operator-blind type_compatible fallback below, get
        // ACCEPTED (matching bases), and crash codegen with "Failed to
        // generate binary operation" (no ordering lowering exists for a
        // {i1,T} struct).
        if (op != TOKEN_EQ && op != TOKEN_NE) {
            const char* op_str = op == TOKEN_LT ? "<" : op == TOKEN_LE ? "<="
                                : op == TOKEN_GT ? ">" : ">=";
            Type* nullable_operand = type_is_nullable(left_type) ? left_type : right_type;
            type_error(checker, pos, "operator %s not defined on nullable type %s",
                      op_str, type_to_string(nullable_operand));
            return NULL;
        }

        Type* payload_type;
        if (type_is_nullable(left_type) && type_is_nullable(right_type)) {
            // ?a == ?b: both nullable.
            Type* lb = left_type->data.nullable.base_type;
            Type* rb = right_type->data.nullable.base_type;
            if (!type_nullable_bases_comparable(lb, rb)) {
                type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                          type_to_string(left_type), type_to_string(right_type));
                return NULL;
            }
            payload_type = lb;
        } else {
            // T == ?b / ?a == T: exactly one operand nullable.
            Type* nullable_side = type_is_nullable(left_type) ? left_type : right_type;
            Type* plain_side = type_is_nullable(left_type) ? right_type : left_type;
            payload_type = nullable_side->data.nullable.base_type;
            if (!type_nullable_bases_comparable(plain_side, payload_type)) {
                type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                          type_to_string(left_type), type_to_string(right_type));
                return NULL;
            }
        }

        // ?Struct == ?Struct (and any other unsupported payload kind) is
        // rejected here — a positioned diagnostic instead of an opaque
        // codegen crash. Struct equality is its own future feature.
        if (!type_nullable_payload_supports_equality(payload_type)) {
            type_error(checker, pos,
                      "invalid operation: %s %s %s (nullable payload type %s does not support equality)",
                      type_to_string(left_type), op == TOKEN_EQ ? "==" : "!=",
                      type_to_string(right_type), type_to_string(payload_type));
            return NULL;
        }

        return bool_type;
    }

    // Check if types are compatible for comparison
    if (!type_compatible(left_type, right_type)) {
        type_error(checker, pos, "Cannot compare incompatible types %s and %s",
                  type_to_string(left_type), type_to_string(right_type));
        return NULL;
    }

    return bool_type;
}

Type* type_check_logical_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op __attribute__((unused)), Position pos) {
    if (!checker || !left_type || !right_type) return NULL;
    
    // Logical operations require boolean operands
    if (left_type->kind != TYPE_BOOL || right_type->kind != TYPE_BOOL) {
        type_error(checker, pos, "Logical operation requires boolean operands");
        return NULL;
    }
    
    return type_checker_get_builtin(checker, TYPE_BOOL);
}

Type* type_check_bitwise_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos) {
    if (!checker || !left_type || !right_type) return NULL;

    // Bitwise operations require integer operands
    if (!type_is_integer(left_type) || !type_is_integer(right_type)) {
        type_error(checker, pos, "Bitwise operation requires integer operands");
        return NULL;
    }

    // A shift keeps the LEFT operand's type (Go: the count operand does not
    // affect the result type); other bitwise ops take the common integer type.
    // Both preserve unsigned width — `uint64 & uint64` is uint64, and
    // `x << s` for a uint64 x stays uint64 rather than collapsing to int32.
    int is_shift = (op == TOKEN_LSHIFT || op == TOKEN_RSHIFT);
    return integer_binop_result_type(left_type, right_type, is_shift);
}

Type* type_check_assignment_op(TypeChecker* checker, ASTNode* target, Type* target_type, Type* value_type, ASTNode* value_expr, Position pos) {
    if (!checker || !target || !target_type || !value_type) return NULL;

    if (value_type->kind == TYPE_VOID) {
        type_error(checker, value_expr ? value_expr->pos : pos, "used as value");
        return NULL;
    }

    // Fix 2 (comptime-param functions are not first-class values): `f = fill`
    // (f a func-typed variable) would rebind f to a Variable with no
    // func_decl_node — the SAME silent bypass adapt_var_decl_initializer's
    // sibling check guards against for `var f ... = fill`. Checked before the
    // ordinary compatibility logic below since a function type is never
    // numeric/interface and would otherwise just fall through the
    // type_compatible check unremarked.
    if (!reject_comptime_function_value(checker, value_expr, value_type, pos,
                                        "used as a value")) {
        return NULL;
    }

    // The grammar accepts any expression as an assignment LHS; enforce
    // addressability here. Lvalues are identifiers, index, selector, and deref
    // (`*p`, parsed as AST_UNARY_EXPR with TOKEN_MULTIPLY).
    if (target->type != AST_IDENTIFIER && target->type != AST_INDEX_EXPR &&
        target->type != AST_SELECTOR_EXPR &&
        !(target->type == AST_UNARY_EXPR &&
          ((UnaryExprNode*)target)->operator == TOKEN_MULTIPLY)) {
        type_error(checker, pos, "cannot assign to a non-addressable expression");
        return NULL;
    }

    // An interface-typed target accepts a concrete implementer and an interface
    // that has its methods (check_interface_assign emits its own diagnostic).
    // Mirrors the var-decl init path so `s = Sq{}` / `t = s` behave like
    // `var s Shape = …`.
    if (target_type->kind == TYPE_INTERFACE) {
        if (!check_interface_assign(checker, value_type, target_type, pos)) {
            return NULL;
        }
        return target_type;
    }

    // Check that value is compatible with target
    if (!type_compatible(value_type, target_type)) {
        // Fix round 5 (M-r4): whole-array assignment where EITHER side is a
        // comptime-length array (`b = a` with a: [n]int, or a2 = b) — the
        // template-time length here is the placeholder, so the length
        // comparison is meaningless until instance time; `[1]int64 vs
        // [4]int64` falsely rejected a valid program. Defer exactly the
        // LENGTH: element types must still match now (type_equals — Go's
        // array-assignment rule), and codegen's assignment path enforces
        // the real per-instance lengths (instance-named rejection on a
        // genuine mismatch — see codegen_generate_assignment's array arm).
        // Ordinary array assignments (no comptime_length on either side)
        // reject here exactly as before.
        int comptime_len_deferred =
            value_type && target_type &&
            value_type->kind == TYPE_ARRAY && target_type->kind == TYPE_ARRAY &&
            (value_type->data.array.comptime_length ||
             target_type->data.array.comptime_length) &&
            type_equals(value_type->data.array.element_type,
                        target_type->data.array.element_type);
        if (!comptime_len_deferred) {
            type_error(checker, pos, "Cannot assign %s to %s",
                      type_to_string(value_type), type_to_string(target_type));
            return NULL;
        }
    }
    
    // TODO: Check that target is assignable (lvalue)
    
    return target_type;
}
