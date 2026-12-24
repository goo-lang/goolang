// The checks of extern "C": a declaration of a C function, and a call of it.
#ifndef EXTERN_CHECK_H
#define EXTERN_CHECK_H

#include "ast.h"
#include "types.h"

// Check `extern "C" func ...` and add the function to the current scope. 1 on success.
int type_check_extern_decl(TypeChecker* checker, ExternDeclNode* decl);

// The extern "C" function that a callee expression names (`f` or `pkg.F`), or NULL.
Variable* type_check_extern_callee(TypeChecker* checker, const ASTNode* callee);

// Check a call of `function`, which type_check_extern_callee gave. The result type, or
// NULL after a diagnostic.
Type* type_check_extern_call(TypeChecker* checker, ASTNode* expr, const Variable* function);

#endif
