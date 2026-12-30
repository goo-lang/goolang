// The declaration of an extern "C" function in the LLVM module: its symbol and its LLVM type.
// src/types/extern_check.c decides which Goo types a declaration can have, and extern_codegen.c
// makes the call.
#ifndef EXTERN_DECL_H
#define EXTERN_DECL_H

#include "codegen.h"
#include "types.h"
#include <stdbool.h>
#include <stddef.h>

// Declare the C function in the module, with the C name and no package prefix. Gives 0 after a
// diagnostic.
int codegen_declare_extern(CodeGenerator* codegen, TypeChecker* checker, const ExternDeclNode* decl);

// A Goo function cannot have the symbol of a C function: true, after a diagnostic, if
// `function` is the declaration of one.
bool codegen_takes_extern_symbol(CodeGenerator* codegen, LLVMValueRef function, Position pos);

// size_t of the target. Goo has an int or a uint in its place, which always has 64 bits.
LLVMTypeRef extern_decl_size_type(CodeGenerator* codegen);
bool extern_decl_is_size_param(const ExternDeclNode* decl, size_t index);

// The LLVM type of the C function of `type`, a Goo function type with an extern_decl.
LLVMTypeRef extern_decl_type(CodeGenerator* codegen, const Type* type);

// The C function of `decl` in the module, declared if needed. NULL after a diagnostic: the program
// uses the symbol for something else, or it declares the function with another type.
LLVMValueRef extern_decl_function(CodeGenerator* codegen, const ExternDeclNode* decl, LLVMTypeRef type);

// False, after a diagnostic, for a float on a freestanding target, which has soft floats.
bool extern_decl_can_pass(CodeGenerator* codegen, const Type* type, Position pos);

#endif
