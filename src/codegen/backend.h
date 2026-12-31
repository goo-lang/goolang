// The backend: from a finished LLVM module to LLVM IR, an object file or an executable.
// It knows nothing of the syntax tree and calls none of the lowering code.
#ifndef BACKEND_H
#define BACKEND_H

#include <stdbool.h>

#include "codegen.h"

// Target configuration
int codegen_set_target(CodeGenerator* codegen, const char* triple, const char* cpu, const char* features);
// --target-cpu: set the CPU every target machine is built for. "native" means
// this machine: its CPU name AND its feature string, as clang's -march=native
// does, since the name alone can leave out features the host has. Returns 1,
// or 0 with a diagnostic.
int codegen_set_target_cpu(CodeGenerator* codegen, const char* cpu);
int codegen_initialize_target(CodeGenerator* codegen);

// Remove each load and store of a value that has no size, for example a `struct{}`. They give
// no machine code. But the address sanitizer reads the byte before the address of such an
// access, and that byte can be outside the object. Call it before the optimizer.
void codegen_drop_empty_accesses(CodeGenerator* codegen);
int codegen_optimize(CodeGenerator* codegen, int level);
int codegen_verify_module(CodeGenerator* codegen);

int codegen_emit_llvm_ir(CodeGenerator* codegen, const char* filename);
// Remove the functions and variables that nothing outside the module can reach. False: LLVM
// refused, and there is a diagnostic.
bool codegen_remove_unused(CodeGenerator* codegen);
// Write the module as an object file. With --target, a symbol outside the contract of
// freestanding.h is an error, and then no file is written.
int codegen_emit_object_file(CodeGenerator* codegen, const char* filename);
// Create an empty file with a new name in $TMPDIR, or in /tmp. The template is as for
// mkstemps: XXXXXX, then suffix_length characters. The caller owns the name and removes the
// file. NULL after a message.
char* backend_make_temp_file(const char* name_template, int suffix_length);
// It removes the unused functions from the module first.
int codegen_emit_executable(CodeGenerator* codegen, const char* filename);

#endif
