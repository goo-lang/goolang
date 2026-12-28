// The table of the extern "C" names. It calls no other file of this package, so that the
// backend module can read the table and stay outside the cycle of the lowering code.
#include "src/codegen/extern_symbols.h"

#include "xalloc.h"

#include <stdlib.h>
#include <string.h>

const ExternSymbol* extern_symbol_find(const CodeGenerator* codegen, const char* name) {
    for (size_t i = 0; i < codegen->extern_symbol_count; i++) {
        const ExternSymbol* symbol = &codegen->extern_symbols[i];
        if (strcmp(symbol->name, name) == 0) {
            return symbol;
        }
    }
    return NULL;
}

bool codegen_is_extern_name(const CodeGenerator* codegen, const char* name) {
    return extern_symbol_find(codegen, name) != NULL;
}

void extern_symbol_record(CodeGenerator* codegen, const char* name, LLVMTypeRef type) {
    const size_t count = codegen->extern_symbol_count + 1U;
    codegen->extern_symbols = xrealloc(codegen->extern_symbols, count * sizeof(ExternSymbol));
    // Field by field from a variable: for a shorter form, GCC 14 or cppcheck 2.13 reports a leak.
    char* copy = xstrdup(name);
    codegen->extern_symbols[count - 1U].name = copy;
    codegen->extern_symbols[count - 1U].type = type;
    codegen->extern_symbol_count = count;
}

void codegen_free_externs(CodeGenerator* codegen) {
    for (size_t i = 0; i < codegen->extern_symbol_count; i++) {
        free(codegen->extern_symbols[i].name);
    }
    free(codegen->extern_symbols);
}
