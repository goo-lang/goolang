// The call of an extern "C" function. src/codegen/extern_decl.h has its declaration.
#ifndef EXTERN_CODEGEN_H
#define EXTERN_CODEGEN_H

#include "codegen.h"

#include <stdbool.h>

// Is `call` a call of an extern "C" function? The checker gave the callee its type.
bool codegen_is_extern_call(const CallExprNode* call);

ValueInfo* codegen_generate_extern_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr);

#endif
