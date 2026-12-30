// The storage of a named local: a stack slot, or a slot on the heap.
#ifndef LOCAL_SLOTS_H
#define LOCAL_SLOTS_H

#include "codegen.h"

// The slot of a local. It is on the heap if the escape pre-pass says so (escape_prepass.h).
LLVMValueRef codegen_alloc_local(CodeGenerator* codegen, LLVMTypeRef type, const char* name);
// The same for a caller with a declaration that a closure can capture: `force_promote` is its
// VarDeclNode.is_captured, and a captured local always goes to the heap.
LLVMValueRef codegen_alloc_local_promoted(CodeGenerator* codegen, LLVMTypeRef type,
                                          const char* name, int force_promote);

#endif
