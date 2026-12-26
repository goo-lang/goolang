#ifndef GOO_INIT_FUNCTIONS_H
#define GOO_INIT_FUNCTIONS_H

#include "types.h"
#include <stdbool.h>

// `func init()` of Go. A package can have many, and no name reaches them. So each one
// gets a name of its own that a program cannot write, init.0, init.1 and so on, as in
// the Go compiler. Each later pass then sees an ordinary function.

// Names the init functions of a unit, files in order. Must run before a pass that reads
// the name of a function. Returns false after a diagnostic: for an init with a
// parameter, a result or a type parameter, and for a variable, constant or type of the
// package with the name init.
bool init_functions_name(TypeChecker* checker, ASTNode** programs, size_t program_count);

// True for a function that init_functions_name has named.
bool func_decl_is_init(const FuncDeclNode* func);

#endif
