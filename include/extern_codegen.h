// The code of extern "C": the declaration of a C function and a call of it.
#ifndef EXTERN_CODEGEN_H
#define EXTERN_CODEGEN_H

#include "codegen.h"

#include <stdbool.h>

// Declare the C function in the module, with the C name and no package prefix.
int codegen_declare_extern(CodeGenerator* codegen, TypeChecker* checker, const ExternDeclNode* decl);

// Is `call` a call of an extern "C" function? The checker gave the callee its type.
bool codegen_is_extern_call(const CallExprNode* call);

ValueInfo* codegen_generate_extern_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr);

void codegen_free_externs(CodeGenerator* codegen);

// Did a source declare `name` with extern "C"?
bool codegen_is_extern_name(const CodeGenerator* codegen, const char* name);

// A Goo function cannot have the symbol of a C function: true, after a diagnostic, if
// `function` is the declaration of one.
bool codegen_takes_extern_symbol(CodeGenerator* codegen, LLVMValueRef function, Position pos);

#endif
