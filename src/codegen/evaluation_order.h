// Which parts of an expression Go evaluates in the order of the source, together with the calls.
// Each other part is read after them. held_calls.c walks an expression and applies these rules.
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

// True when Go copies `key` in the order of the source, for a map of type `map`. A key has rules of
// its own: Go also copies some variables, for example a struct of 8 bytes that becomes a number.
bool evaluation_order_copies_key(CodeGenerator* codegen, const ASTNode* key, const Type* map);

#endif
