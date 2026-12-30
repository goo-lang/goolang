// Which parts of an expression Go evaluates in the order of the source, together with the calls.
// Each other part is read after them. held_calls.c walks an expression and asks these questions.
//
// The Go specification leaves this order open, so the rules come from the Go compiler (#686).
#ifndef EVALUATION_ORDER_H
#define EVALUATION_ORDER_H

#include "codegen.h"
#include "types.h"
#include <stdbool.h>

// True when Go runs `expr` in the order of the source, together with the calls.
bool codegen_runs_in_order(TypeChecker* checker, const ASTNode* expr);

// True when Go copies the value of `expr` in the order of the source to put it in an interface.
// It copies a value that has no address and whose type goes into an interface by address.
bool evaluation_order_copies_to_interface(CodeGenerator* codegen, const ASTNode* expr);

// The same for `key`, the key of a map of type `map`.
bool evaluation_order_copies_key(CodeGenerator* codegen, const ASTNode* key, const Type* map);

#endif
