// The names that the program declares with extern "C", and the C type of each one.
#ifndef EXTERN_SYMBOLS_H
#define EXTERN_SYMBOLS_H

#include "codegen.h"

#include <stdbool.h>

// The declared type is kept here, because the symbol can have another one: codegen itself
// declares memcmp, and perhaps before it comes to the line of the program.
typedef struct ExternSymbol {
    char* name;
    LLVMTypeRef type;
} ExternSymbol;

// The entry of `name`, or NULL. The next extern_symbol_record can move it.
const ExternSymbol* extern_symbol_find(const CodeGenerator* codegen, const char* name);

void extern_symbol_record(CodeGenerator* codegen, const char* name, LLVMTypeRef type);

// Did a source declare `name` with extern "C"?
bool codegen_is_extern_name(const CodeGenerator* codegen, const char* name);

void codegen_free_externs(CodeGenerator* codegen);

#endif
