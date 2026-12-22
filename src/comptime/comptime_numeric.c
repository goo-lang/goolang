#include "comptime.h"
#include "types.h"
#include "token.h"
#include "goo_assert.h"
#include <stdckdint.h>

// The arithmetic of comptime integers and floats.
//
// THE RULE: a comptime value is the value that the same expression has at run
// time. So a typed value has its type (num_kind) and its arithmetic is the
// arithmetic of that type: a uint8 wraps at 256, a uint64 compares as unsigned,
// a float32 rounds to 24 bits. An untyped constant (num_kind TYPE_UNKNOWN) takes
// the type of the other operand or of its destination, as in Go.
//
// When this file cannot give the run-time value, it gives no value. The caller
// then refuses the constant, which is safe. A wrong constant is not.
//
// An integer of every type is an int64_t in int_value: sign-extended for a
// signed type, zero-extended for an unsigned one. A uint64 above INT64_MAX is
// thus negative there, and only this file has to know it.

bool comptime_value_is_numeric(const ComptimeValue* v) {
    return (v != NULL) && ((v->type == COMPTIME_VALUE_INT) || (v->type == COMPTIME_VALUE_FLOAT));
}

static bool kind_is_unsigned(TypeKind kind) {
    return (kind == TYPE_UINT8) || (kind == TYPE_UINT16) || (kind == TYPE_UINT32) || (kind == TYPE_UINT64);
}

static bool kind_is_float(TypeKind kind) {
    return (kind == TYPE_FLOAT32) || (kind == TYPE_FLOAT64);
}

// The low bits of `bits` as a value of integer type `kind`. C23 defines the
// conversion to a signed type as two's complement, and so does Go.
static int64_t int_wrap(TypeKind kind, uint64_t bits) {
    switch (kind) {
        case TYPE_INT8:   return (int8_t)bits;
        case TYPE_INT16:  return (int16_t)bits;
        case TYPE_INT32:  return (int32_t)bits;
        case TYPE_UINT8:  return (uint8_t)bits;
        case TYPE_UINT16: return (uint16_t)bits;
        case TYPE_UINT32: return (uint32_t)bits;
        default:          return (int64_t)bits;   // int64 and uint64 use all the bits
    }
}

static double float_round(TypeKind kind, double d) {
    if (kind != TYPE_FLOAT32) { return d; }
    const float rounded = (float)d;
    return rounded;
}

static ComptimeValue* int_value_of_kind(TypeKind kind, int64_t i) {
    ComptimeValue* v = comptime_value_from_int(i);
    v->num_kind = kind;
    return v;
}

static ComptimeValue* float_value_of_kind(TypeKind kind, double d) {
    ComptimeValue* v = comptime_value_from_float(float_round(kind, d));
    v->num_kind = kind;
    return v;
}

bool comptime_numeric_assign(ComptimeValue* v, TypeKind to) {
    if (!comptime_value_is_numeric(v)) { return false; }
    if (v->num_kind == to) { return true; }
    if (v->num_kind != TYPE_UNKNOWN) { return false; }   // typed: Go has no implicit conversion

    if (kind_is_float(to)) {
        const double d = (v->type == COMPTIME_VALUE_INT) ? (double)v->int_value : v->float_value;
        v->type = COMPTIME_VALUE_FLOAT;
        v->float_value = float_round(to, d);
        v->num_kind = to;
        return true;
    }
    if ((to < TYPE_INT8) || (to > TYPE_UINT64) || (v->type != COMPTIME_VALUE_INT)) { return false; }
    // An untyped integer is in the range of int64, so only a uint64 needs the
    // second test: int_wrap keeps the bits of a negative value there.
    const bool fits = (int_wrap(to, (uint64_t)v->int_value) == v->int_value)
                   && !(kind_is_unsigned(to) && (v->int_value < 0));
    if (fits) { v->num_kind = to; }
    return fits;
}

void comptime_numeric_default(ComptimeValue* v) {
    if (!comptime_value_is_numeric(v) || (v->num_kind != TYPE_UNKNOWN)) { return; }
    v->num_kind = (v->type == COMPTIME_VALUE_INT) ? TYPE_INT64 : TYPE_FLOAT64;
}

// Gives both operands one type. False when Go has no such operation.
static bool unify(ComptimeValue* a, ComptimeValue* b) {
    if ((a->num_kind == TYPE_UNKNOWN) && (b->num_kind == TYPE_UNKNOWN)) {
        if (a->type != b->type) {   // an untyped int with an untyped float
            ComptimeValue* whole = (a->type == COMPTIME_VALUE_INT) ? a : b;
            whole->float_value = (double)whole->int_value;
            whole->type = COMPTIME_VALUE_FLOAT;
        }
        return true;
    }
    if (a->num_kind == TYPE_UNKNOWN) { return comptime_numeric_assign(a, b->num_kind); }
    return comptime_numeric_assign(b, a->num_kind);
}

static ComptimeValue* int_arithmetic(TokenType op, TypeKind kind, int64_t a, int64_t b, const char** error) {
    const bool untyped = (kind == TYPE_UNKNOWN);
    int64_t exact = 0;
    bool overflow = false;
    uint64_t bits = 0;
    switch (op) {
        case TOKEN_PLUS:
            overflow = ckd_add(&exact, a, b);
            bits = (uint64_t)a + (uint64_t)b;
            break;
        case TOKEN_MINUS:
            overflow = ckd_sub(&exact, a, b);
            bits = (uint64_t)a - (uint64_t)b;
            break;
        case TOKEN_MULTIPLY:
            overflow = ckd_mul(&exact, a, b);
            bits = (uint64_t)a * (uint64_t)b;
            break;
        case TOKEN_DIVIDE:
            if (b == 0) {
                *error = "Division by zero in comptime evaluation";
                return NULL;
            }
            if (kind == TYPE_UINT64) {
                bits = (uint64_t)a / (uint64_t)b;
            } else if (b == -1) {   // the C division traps for INT64_MIN
                overflow = ckd_sub(&exact, (int64_t)0, a);
                bits = (uint64_t)0 - (uint64_t)a;
            } else {
                exact = a / b;
                bits = (uint64_t)exact;
            }
            break;
        case TOKEN_MODULO:
            if (b == 0) {
                *error = "Division by zero in comptime evaluation";
                return NULL;
            }
            if (kind == TYPE_UINT64) {
                bits = (uint64_t)a % (uint64_t)b;
            } else if (b != -1) {   // the C remainder traps for INT64_MIN and -1: it is 0
                exact = a % b;
                bits = (uint64_t)exact;
            } else {
                bits = 0;
            }
            break;
        case TOKEN_BIT_AND: bits = (uint64_t)a & (uint64_t)b;  break;
        case TOKEN_BIT_OR:  bits = (uint64_t)a | (uint64_t)b;  break;
        case TOKEN_BIT_XOR: bits = (uint64_t)a ^ (uint64_t)b;  break;
        case TOKEN_AND_NOT: bits = (uint64_t)a & ~(uint64_t)b; break;
        default:
            return NULL;
    }
    if (untyped && overflow) {
        // Go computes an untyped constant exactly. This engine has 64 bits.
        *error = "Untyped constant overflows 64 bits in comptime evaluation";
        return NULL;
    }
    return int_value_of_kind(kind, untyped ? (int64_t)bits : int_wrap(kind, bits));
}

static ComptimeValue* float_arithmetic(TokenType op, TypeKind kind, double a, double b, const char** error) {
    switch (op) {
        case TOKEN_PLUS:     return float_value_of_kind(kind, a + b);
        case TOKEN_MINUS:    return float_value_of_kind(kind, a - b);
        case TOKEN_MULTIPLY: return float_value_of_kind(kind, a * b);
        case TOKEN_DIVIDE:
            if (b == 0.0) {
                *error = "Division by zero in comptime evaluation";
                return NULL;
            }
            return float_value_of_kind(kind, a / b);
        default:
            return NULL;
    }
}

// The result of a comparison, from "a < b", "a == b" and "a > b". All three are
// false for a NaN, which Inf - Inf makes, so none follows from the other two.
static ComptimeValue* ordered(TokenType op, bool less, bool equal, bool greater) {
    switch (op) {
        case TOKEN_EQ: return comptime_value_from_bool(equal);
        case TOKEN_NE: return comptime_value_from_bool(!equal);
        case TOKEN_LT: return comptime_value_from_bool(less);
        case TOKEN_LE: return comptime_value_from_bool(less || equal);
        case TOKEN_GT: return comptime_value_from_bool(greater);
        case TOKEN_GE: return comptime_value_from_bool(greater || equal);
        default:       return NULL;
    }
}

// `value << count` and `value >> count`. The result has the type of `value`, and a
// count above the width shifts every bit out.
static ComptimeValue* shift(TokenType op, const ComptimeValue* value, const ComptimeValue* count, const char** error) {
    if ((value->type != COMPTIME_VALUE_INT) || (count->type != COMPTIME_VALUE_INT)) { return NULL; }
    if ((count->int_value < 0) && (count->num_kind != TYPE_UINT64)) {
        *error = "Negative shift count in comptime evaluation";
        return NULL;
    }
    TypeKind kind = value->num_kind;
    if ((kind == TYPE_UNKNOWN) && (count->num_kind != TYPE_UNKNOWN)) {
        // `1 << n`. For an int count, the 1 is an int in Go and in this compiler.
        // For another count they do not agree, so there is no safe answer.
        if (count->num_kind != TYPE_INT64) {
            *error = "Shift of an untyped constant by a count that is not an int in comptime evaluation";
            return NULL;
        }
        kind = TYPE_INT64;
    }
    const uint64_t n = (uint64_t)count->int_value;
    const uint64_t v = (uint64_t)value->int_value;
    const bool negative = (value->int_value < 0) && (kind != TYPE_UINT64);
    if (op == TOKEN_RSHIFT) {
        // A negative number shifts as its complement, which brings in ones.
        const uint64_t magnitude = negative ? ~v : v;
        const uint64_t shifted = (n < 64u) ? (magnitude >> n) : 0u;
        return int_value_of_kind(kind, int_wrap(kind, negative ? ~shifted : shifted));
    }
    if ((kind == TYPE_UNKNOWN) && (v != 0u)) {
        // An untyped shift is exact, as the multiplication is.
        if (n < 63u) {
            const uint64_t factor = 1uLL << n;
            return int_arithmetic(TOKEN_MULTIPLY, kind, value->int_value, (int64_t)factor, error);
        }
        *error = "Untyped constant overflows 64 bits in comptime evaluation";
        return NULL;
    }
    return int_value_of_kind(kind, int_wrap(kind, (n < 64u) ? (v << n) : 0u));
}

static bool is_comparison(TokenType op) {
    return (op == TOKEN_EQ) || (op == TOKEN_NE) || (op == TOKEN_LT) || (op == TOKEN_LE) || (op == TOKEN_GT) || (op == TOKEN_GE);
}

ComptimeValue* comptime_numeric_binary(TokenType op, const ComptimeValue* left, const ComptimeValue* right,
                                       const char** error) {
    GOO_ASSERT(error != NULL);
    GOO_ASSERT(comptime_value_is_numeric(left) && comptime_value_is_numeric(right));
    if ((op == TOKEN_LSHIFT) || (op == TOKEN_RSHIFT)) { return shift(op, left, right, error); }
    ComptimeValue a = *left;    // unify can change the type of an operand
    ComptimeValue b = *right;
    if (!unify(&a, &b)) {
        *error = "Operands of different types in comptime evaluation";
        return NULL;
    }
    GOO_ASSERT((a.num_kind == b.num_kind) && (a.type == b.type));
    if (a.type == COMPTIME_VALUE_FLOAT) {
        return is_comparison(op) ? ordered(op, a.float_value < b.float_value, a.float_value == b.float_value,
                                             a.float_value > b.float_value)
                                 : float_arithmetic(op, a.num_kind, a.float_value, b.float_value, error);
    }
    if (!is_comparison(op)) { return int_arithmetic(op, a.num_kind, a.int_value, b.int_value, error); }
    bool less = a.int_value < b.int_value;
    if (a.num_kind == TYPE_UINT64) { less = (uint64_t)a.int_value < (uint64_t)b.int_value; }
    const bool equal = (a.int_value == b.int_value);
    return ordered(op, less, equal, !less && !equal);
}

ComptimeValue* comptime_numeric_negate(const ComptimeValue* v, const char** error) {
    GOO_ASSERT(comptime_value_is_numeric(v));
    if (v->type == COMPTIME_VALUE_FLOAT) { return float_value_of_kind(v->num_kind, -v->float_value); }
    return int_arithmetic(TOKEN_MINUS, v->num_kind, 0, v->int_value, error);
}

ComptimeValue* comptime_numeric_complement(const ComptimeValue* v, const char** error) {
    GOO_ASSERT(comptime_value_is_numeric(v));
    if (v->type == COMPTIME_VALUE_FLOAT) { return NULL; }
    return int_arithmetic(TOKEN_BIT_XOR, v->num_kind, v->int_value, -1, error);
}

ComptimeValue* comptime_numeric_zero(TypeKind kind) {
    if (kind_is_float(kind)) { return float_value_of_kind(kind, 0.0); }
    return ((kind >= TYPE_INT8) && (kind <= TYPE_UINT64)) ? int_value_of_kind(kind, 0) : NULL;
}
