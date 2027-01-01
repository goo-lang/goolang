// The functions that the files of the expression checker share. It is private to them.
#ifndef GOO_EXPRESSION_CHECKER_INTERNAL_H
#define GOO_EXPRESSION_CHECKER_INTERNAL_H

#include "types.h"

// literal_checker.c

// A func literal. Its body scope is a function boundary, so the check records captures.
Type* type_check_func_lit(TypeChecker* checker, ASTNode* expr);

// A `map[K]V{...}` literal. NULL after a diagnostic.
Type* type_check_map_lit(TypeChecker* checker, ASTNode* expr);

// A `[]T{...}` literal, also of a named slice type. NULL after a diagnostic.
Type* type_check_slice_lit(TypeChecker* checker, ASTNode* expr);

// An `[N]T{...}` or `[...]T{...}` literal. NULL after a diagnostic.
Type* type_check_array_lit(TypeChecker* checker, ASTNode* expr);

// operator_checker.c

// `j++` and `j--`. The type is the type of the operand, which must be numeric.
Type* type_check_postfix_expr(TypeChecker* checker, ASTNode* expr);

#endif
