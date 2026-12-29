// What the files of the backend module share. It is in the srcs of the Bazel target, so a
// file outside the module cannot include it.
#ifndef BACKEND_INTERNAL_H
#define BACKEND_INTERNAL_H

#include "codegen.h"

#include <stdbool.h>
#include <stddef.h>

#if LLVM_AVAILABLE
bool backend_interrupted_by_signal(void);
LLVMTargetMachineRef backend_create_target_machine(CodeGenerator* codegen, LLVMCodeGenOptLevel level);
LLVMCodeGenOptLevel backend_level(int opt_level);
void backend_apply_sim_rename(CodeGenerator* codegen);
#endif

// Does the object refer to the hooks only? Reports each other symbol. It reads the
// object and not the IR, because the back end adds calls after the IR (__udivdi3,
// __muldf3).
bool freestanding_check_object(CodeGenerator* codegen, const char* object, size_t size);

#endif
