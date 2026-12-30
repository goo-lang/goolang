// The life of a CodeGenerator. It emits one LLVM module.
#ifndef GENERATOR_H
#define GENERATOR_H

#include "codegen.h"

// A generator with an empty module that declares the runtime library. The driver sets the
// options (opt_level, link_libs, target_triple and so on) after this call.
CodeGenerator* codegen_new(const char* module_name);
void codegen_free(CodeGenerator* codegen);

#endif
