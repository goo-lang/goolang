// The goo_defer_frame_t of a function whose body holds a `defer`.
#ifndef DEFER_FRAME_H
#define DEFER_FRAME_H

#include "codegen.h"

// The LLVM type of goo_defer_frame_t (include/runtime.h).
LLVMTypeRef codegen_get_defer_frame_type(const CodeGenerator* codegen);
// Decide how the function keeps its deferred calls (FunctionInfo.has_defer, defer_inline_env and
// defer_inline_push), and make the frame. Every function generator calls it once, with the entry
// block as the insert point and before any body statement.
void codegen_setup_defer_frame(const CodeGenerator* codegen, FunctionInfo* func_info,
                               ASTNode* body);

#endif
