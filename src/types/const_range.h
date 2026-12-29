// Does a constant fit the range of a type? It answers from the text of a literal, or from the
// folded value of a constant expression. It knows no scope. The fold of an expression is in
// expression_helpers.c.
//
// A function with a `checker` reports an error and returns 0 if the constant does not fit. The
// other functions emit no diagnostic. `negated` is true under an odd number of unary minus
// operators, because the text of a literal has no sign. No function keeps or returns memory
// that the caller must free.
#ifndef GOO_TYPES_CONST_RANGE_H
#define GOO_TYPES_CONST_RANGE_H

#include "types.h"

// strtod on the text of a literal. `*clamped` reports ERANGE and may be NULL.
double const_range_parse_float(const char* text, bool* clamped);
// Is `d` finite (not +-inf, not NaN)?
bool const_range_is_finite(double d);

// A literal against the numeric type `target`.
int const_range_check_literal(TypeChecker* checker, const LiteralNode* lit,
                              const Type* target, bool negated, Position pos);
// The operand of a conversion. Only a literal, alone or under unary - or +, is a constant here.
// A float literal that goes into an integer type must also be integral.
int const_range_check_conversion(TypeChecker* checker, ASTNode* n, Type* target, bool negated);

// Is the expression a unary minus? Is it an integer literal alone? const_range_int_fits needs
// both answers about the expression before the fold.
int const_range_is_negated(ASTNode* node);
int const_range_is_bare_int(ASTNode* node);
// Is the folded 64-bit value `raw` in the range of the integer type `expected`?
int const_range_int_fits(uint64_t raw, const Type* expected, int negated, int bare_literal);

#endif // GOO_TYPES_CONST_RANGE_H
