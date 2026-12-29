// The runtime library as the compiler sees it: the name and the type of each function that
// codegen can call. The rows are in runtime_functions.def.
#ifndef RUNTIME_FUNCTIONS_H
#define RUNTIME_FUNCTIONS_H

#include "codegen.h"

// Declares each function of the table in the module of `codegen`. Codegen then finds one
// with LLVMGetNamedFunction.
void runtime_functions_declare(CodeGenerator* codegen);

#endif // RUNTIME_FUNCTIONS_H
