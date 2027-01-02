// The type rules of the binary operators: which operands an operator accepts, and the type of
// the result.
//
// Each function reports an error at `pos` and returns NULL if the operator does not accept the
// two types. It sees types only. expression_checker.c adapts an untyped constant to the type
// of the other operand first.
//
// The result is one of the two operand types or a built-in type of the checker, so the caller
// does not free it.
#ifndef GOO_TYPES_OPERATOR_TYPES_H
#define GOO_TYPES_OPERATOR_TYPES_H

#include "types.h"

// + - * / %, and + of two strings.
Type* type_check_arithmetic_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
// == != < <= > >=. The result is bool.
Type* type_check_comparison_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
// && and ||.
Type* type_check_logical_op(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op, Position pos);
// & | ^ &^ << >>. A shift has the type of its left operand.
Type* type_check_bitwise_op(TypeChecker* checker, Type* left_type, const Type* right_type, Position pos);

// Does a generic function have the operator on a value of its type parameter? Each type argument
// must have it, so the constraint decides. True also when no operand is a type parameter. The
// rule is for the operators only: Goo permits a switch on a `[T any]` value, and each instance
// checks its own type (examples/switch_equality_goo.goo).
bool type_check_parameter_comparison(TypeChecker* checker, const Type* left_type,
                                     const Type* right_type, TokenType op, Position pos);

#endif // GOO_TYPES_OPERATOR_TYPES_H
