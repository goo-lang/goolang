#include "src/types/const_int.h"

#include "token.h"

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
