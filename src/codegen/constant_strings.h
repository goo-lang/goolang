// A string that is known when the program is compiled.
#ifndef CONSTANT_STRINGS_H
#define CONSTANT_STRINGS_H

#include "codegen.h"
#include <stddef.h>

// Build a *constant* goo_string { i8* data, i64 len } value from `len` raw bytes
// (embedded NULs preserved). Builder-free, so it is valid at global scope: string
// literals, folded constants and tables use it. The bytes go into a private global
// constant with the header of a heap object, so a release of the string does nothing.
LLVMValueRef codegen_const_string_value(CodeGenerator* codegen, const char* bytes, size_t len);

#endif
