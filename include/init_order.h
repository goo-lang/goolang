#ifndef GOO_INIT_ORDER_H
#define GOO_INIT_ORDER_H

#include "types.h"

typedef struct InitOrder InitOrder;

// The order in which Go initialises the package variables of one unit (main,
// or one imported package). The type checker tells this module which names each
// variable and each function uses, because only the checker knows which names
// are shadowed. A call through an interface or a function value uses no name,
// so it gives no dependency.
//
// Each call except init_order_begin does nothing when no unit is open, so the
// checks that code generation runs again record nothing.

// Opens the unit: its top-level variables and functions, files in order.
int init_order_begin(TypeChecker* checker, ASTNode** programs, size_t program_count);

// Each use that follows belongs to `decl`. Returns the declaration that was
// current, so that a nested check can put it back.
const ASTNode* init_order_enter(TypeChecker* checker, const ASTNode* decl);

// The current declaration uses `used`. A name that no variable or function of
// the unit declared is ignored.
void init_order_use(TypeChecker* checker, const Variable* used);

// Puts the variables of checker->value_decl_order in Go's order, after the
// constants, and closes the unit. Returns 0 after a diagnostic for a variable
// that depends on itself.
int init_order_finish(TypeChecker* checker);

// Closes a unit that did not finish.
void init_order_discard(TypeChecker* checker);

#endif
