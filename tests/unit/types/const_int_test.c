// The arithmetic of integer constants, with the rules of Go for untyped constants.
//
// Each expected value is a result of exact arithmetic, worked out by hand, and not a copy of
// what the code returned. The rows are the places where 64 bits and exact integers differ:
// the two ends of the range, division and >> of a negative value, and a value out of range.

#include "goo_check.h"
#include "src/types/const_int.h"
#include "token.h"
#include <stdio.h>

#define P63 0x8000000000000000ULL   // 2^63, and the bits of -2^63
#define MAX64 0xffffffffffffffffULL // 2^64 - 1, and the bits of -1
#define POS(b) { (b), GOO_CONST_NONNEG }
#define NEG(b) { 0ULL - (b), GOO_CONST_NEG } // the value -b
#define LOST(b) { (b), GOO_CONST_SIGN_UNKNOWN }

typedef struct {
    const char* text;
    int op;
    GooConstInt l;
    GooConstInt r;
    bool ok;
    GooConstInt want; // not used if ok is false
} BinaryRow;

static const BinaryRow binary_rows[] = {
    { "3 - 5 is -2", TOKEN_MINUS, POS(3), POS(5), true, NEG(2) },
    { "-7 / 2 is -3, toward zero", TOKEN_DIVIDE, NEG(7), POS(2), true, NEG(3) },
    { "-7 % 2 is -1, the sign of the dividend", TOKEN_MODULO, NEG(7), POS(2), true, NEG(1) },
    { "7 % -2 is 1", TOKEN_MODULO, POS(7), NEG(2), true, POS(1) },
    { "-2^63 / -1 is 2^63", TOKEN_DIVIDE, NEG(P63), NEG(1), true, POS(P63) },
    { "-7 >> 1 is -4, toward minus infinity", TOKEN_RSHIFT, NEG(7), POS(1), true, NEG(4) },
    { "-8 >> 70 is -1", TOKEN_RSHIFT, NEG(8), POS(70), true, NEG(1) },
    { "8 >> 70 is 0", TOKEN_RSHIFT, POS(8), POS(70), true, POS(0) },
    { "0 << 100 is 0", TOKEN_LSHIFT, POS(0), POS(100), true, POS(0) },
    { "-1 << 63 is -2^63", TOKEN_LSHIFT, NEG(1), POS(63), true, NEG(P63) },
    { "1 << 64 is out of range", TOKEN_LSHIFT, POS(1), POS(64), true, LOST(0) },
    { "2 << 63 is out of range", TOKEN_LSHIFT, POS(2), POS(63), true, LOST(0) },
    { "(1 << 64) - 1 keeps its bits", TOKEN_MINUS, LOST(0), POS(1), true, LOST(MAX64) },
    { "2^63 + 2^63 is out of range", TOKEN_PLUS, POS(P63), POS(P63), true, LOST(0) },
    { "-2^63 - 1 is out of range", TOKEN_MINUS, NEG(P63), POS(1), true, LOST(P63 - 1ULL) },
    { "(2^64 - 1) + -1 is 2^64 - 2", TOKEN_PLUS, POS(MAX64), NEG(1), true, POS(MAX64 - 1ULL) },
    { "-2^63 * -1 is 2^63", TOKEN_MULTIPLY, NEG(P63), NEG(1), true, POS(P63) },
    { "2^32 * 2^32 is out of range", TOKEN_MULTIPLY, POS(1ULL << 32), POS(1ULL << 32), true, LOST(0) },
    { "-1 & (2^64 - 1) is 2^64 - 1", TOKEN_BIT_AND, NEG(1), POS(MAX64), true, POS(MAX64) },
    { "-1 | (2^64 - 1) is -1", TOKEN_BIT_OR, NEG(1), POS(MAX64), true, NEG(1) },
    { "-1 ^ (2^64 - 1) is out of range", TOKEN_BIT_XOR, NEG(1), POS(MAX64), true, LOST(0) },
    { "12 &^ 10 is 4", TOKEN_AND_NOT, POS(12), POS(10), true, POS(4) },
    { "5 / 0 has no result", TOKEN_DIVIDE, POS(5), POS(0), false, POS(0) },
    { "5 % 0 has no result", TOKEN_MODULO, POS(5), POS(0), false, POS(0) },
    { "a lost value / 2 has no result", TOKEN_DIVIDE, LOST(6), POS(2), false, POS(0) },
    { "a lost value >> 1 has no result", TOKEN_RSHIFT, LOST(6), POS(1), false, POS(0) },
    { "1 << -1 has no result", TOKEN_LSHIFT, POS(1), NEG(1), false, POS(0) },
    { "== is not an operator of this module", TOKEN_EQ, POS(1), POS(1), false, POS(0) },
};

typedef struct {
    const char* text;
    int op;
    GooConstInt v;
    bool ok;
    GooConstInt want;
} UnaryRow;

static const UnaryRow unary_rows[] = {
    { "-(2^63) is in range", TOKEN_MINUS, POS(P63), true, NEG(P63) },
    { "-(2^63 + 1) is out of range", TOKEN_MINUS, POS(P63 + 1ULL), true, LOST(P63 - 1ULL) },
    { "-(-2^63) is 2^63", TOKEN_MINUS, NEG(P63), true, POS(P63) },
    { "-0 is 0", TOKEN_MINUS, POS(0), true, POS(0) },
    { "^0 is -1", TOKEN_BIT_XOR, POS(0), true, NEG(1) },
    { "^-1 is 0", TOKEN_BIT_XOR, NEG(1), true, POS(0) },
    { "^(2^64 - 1) is out of range", TOKEN_BIT_XOR, POS(MAX64), true, LOST(0) },
    { "! has no result", TOKEN_NOT, POS(1), false, POS(0) },
};

typedef struct {
    const char* text;
    GooConstInt a;
    GooConstInt b;
    bool less;
} LessRow;

static const LessRow less_rows[] = {
    { "-1 < 0", NEG(1), POS(0), true },
    { "2^64 - 1 is not < -1, with equal bits", POS(MAX64), NEG(1), false },
    { "2^63 - 1 < 2^63", POS(P63 - 1ULL), POS(P63), true },
    { "-2^63 < -1", NEG(P63), NEG(1), true },
    { "5 is not < 5", POS(5), POS(5), false },
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

// A result that no row expects. A failed operation must leave it in place.
static const GooConstInt SENTINEL = { 0x5a5a5a5a5a5a5a5aULL, 77 };

static void check_result(const char* text, bool ok, GooConstInt out, bool want_ok, GooConstInt want) {
    const GooConstInt expected = want_ok ? want : SENTINEL;
    char label[200];
    (void)snprintf(label, sizeof label, "%s: got ok=%d bits=%#llx sign=%d", text, ok,
                   (unsigned long long)out.bits, out.sign);
    goo_check(ok == want_ok && out.bits == expected.bits && out.sign == expected.sign, label);
}

int main(void) {
    goo_check_expect((int)(COUNT(binary_rows) + COUNT(unary_rows) + COUNT(less_rows)));
    int row = 0;
    for (size_t i = 0; i < COUNT(binary_rows); i++) {
        const BinaryRow* t = &binary_rows[i];
        GooConstInt out = SENTINEL;
        goo_check_row(++row, t->text);
        const bool ok = const_int_binary(t->op, t->l, t->r, &out);
        check_result(t->text, ok, out, t->ok, t->want);
    }
    for (size_t i = 0; i < COUNT(unary_rows); i++) {
        const UnaryRow* t = &unary_rows[i];
        GooConstInt out = SENTINEL;
        goo_check_row(++row, t->text);
        const bool ok = const_int_unary(t->op, t->v, &out);
        check_result(t->text, ok, out, t->ok, t->want);
    }
    for (size_t i = 0; i < COUNT(less_rows); i++) {
        const LessRow* t = &less_rows[i];
        goo_check_row(++row, t->text);
        goo_check(const_int_less(t->a, t->b) == t->less, t->text);
    }
    return goo_check_done("const_int");
}
