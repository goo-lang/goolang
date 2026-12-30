// The frame of the function that codegen emits: its FunctionInfo, and the state that starts and
// ends with it (the values of its locals, its goto labels and its release slots).
#ifndef FUNCTION_FRAME_H
#define FUNCTION_FRAME_H

#include "codegen.h"

FunctionInfo* function_info_new(const char* name, LLVMValueRef function, Type* goo_type);
void function_info_free(FunctionInfo* info);

// Make a function the current one. Gives 1, or 0 if an argument is NULL.
//
// These two calls do not nest: enter overwrites codegen->value_table_function_start, and exit
// leaves no current function. A caller that emits a function literal in the middle of another
// function saves that state first (codegen_generate_func_lit).
int codegen_enter_function(CodeGenerator* codegen, FunctionInfo* func_info);
void codegen_exit_function(CodeGenerator* codegen);

#endif
