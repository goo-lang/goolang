// The arithmetic of an integer constant with the rules of Go: a GooConstInt is a 64-bit
// pattern and a sign (types.h). It knows no expression and no scope. The fold of an
// expression is in expression_helpers.c.
#ifndef GOO_TYPES_CONST_INT_H
#define GOO_TYPES_CONST_INT_H

#include "types.h"

// A value from its 64-bit pattern and its sign, GOO_CONST_NONNEG, _NEG or _SIGN_UNKNOWN.
GooConstInt const_int_make(uint64_t bits, int sign);

// False after an intermediate result that was not in [-2^63, 2^64). Then only the bits are
// valid, modulo 2^64.
bool const_int_known(GooConstInt a);

// a < b. If a sign is unknown, it compares the bits as int64.
bool const_int_less(GooConstInt a, GooConstInt b);

// `op v` and `l op r`, where `op` is a token such as TOKEN_MINUS. They return false, and *out
// does not change, if the operation has no constant result: a division by 0, a negative shift
// count, a / % or >> of a value with an unknown sign, or a token that is no operator here.
// A result out of range is still a result: they return true, and const_int_known(*out) is false.
bool const_int_unary(int op, GooConstInt v, GooConstInt* out);
bool const_int_binary(int op, GooConstInt l, GooConstInt r, GooConstInt* out);

#endif // GOO_TYPES_CONST_INT_H
