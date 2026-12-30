// The table of the values that have a name in the code that codegen emits.
#ifndef VALUES_H
#define VALUES_H

#include "codegen.h"

// Value management
ValueInfo* value_info_new(const char* name, LLVMValueRef llvm_value, Type* goo_type);
void value_info_free(ValueInfo* info);
ValueInfo* codegen_lookup_value(CodeGenerator* codegen, const char* name);
int codegen_add_value(CodeGenerator* codegen, ValueInfo* info);

#endif
