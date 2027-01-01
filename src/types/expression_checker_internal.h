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

// generic_call_checker.c

// The declaration of parameter `idx` (from 0), or NULL past the end of the list.
VarDeclNode* func_decl_param_at(FuncDeclNode* fd, size_t idx);

// Evaluates a comptime argument and appends its value to the call. Returns 0 after
// a diagnostic, and then the call holds no comptime values.
int type_check_capture_comptime_arg(TypeChecker* checker,
                                     CallExprNode* call, ASTNode* arg,
                                     VarDeclNode* param_vd);

// `f(a, b)` of a generic `f`: infers each type argument. Returns the result type.
Type* type_check_generic_call(TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call, Variable* callee_var,
                               const char* callee_name);

// If the call is `f[T](...)` or indexes a function, checks it, sets *result and
// returns true. Otherwise it does nothing.
bool check_explicit_instance(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                             Type** result);

// builtin_call_checker.c

// `[]byte(s)` and `[]T(nil)`. Each other `[]T(x)` is refused.
Type* type_check_slice_conversion(TypeChecker* checker, ASTNode* expr);

// If the callee is a builtin or a conversion, checks the call, sets *result and
// returns true. Otherwise it does nothing.
bool check_builtin_call(TypeChecker* checker, CallExprNode* call, ASTNode* expr,
                        Type** result);

// `(*T)(nil)`. False when the call has another form, for example a call through a
// pointer to a function.
bool check_nil_pointer_conversion(const TypeChecker* checker, CallExprNode* call, ASTNode* expr);

// call_checker.c

// A call expression, which includes `g(f())` with several results. NULL after a diagnostic.
Type* type_check_call(TypeChecker* checker, ASTNode* expr);

#endif
