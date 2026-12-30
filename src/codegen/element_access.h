// The index of an element, its bounds check, and the store of a whole array.
#ifndef ELEMENT_ACCESS_H
#define ELEMENT_ACCESS_H

#include "codegen.h"

// Widen an integer index value to a signed-correct i64 offset (zero-extend for
// unsigned index types, sign-extend for signed). Prevents a narrow unsigned
// index (e.g. uint8 255) from sign-extending to -1 in an element GEP. Used by
// both the index read path and the index-assignment lvalue path.
LLVMValueRef codegen_widen_index(CodeGenerator* codegen, const ValueInfo* idx);

// Emit `index >= length` as an unsigned comparison, so a negative index fails too,
// and a branch to a cold block that calls goo_bounds_fail. The builder is then in the
// block after the check. Give an index from codegen_widen_index. `expr` gives the
// position for the message.
void codegen_emit_bounds_check(CodeGenerator* codegen, LLVMValueRef index,
                               LLVMValueRef length, ASTNode* expr);

// LLVMBuildStore, but a large zero array or struct becomes a memset.
void codegen_build_store(CodeGenerator* codegen, LLVMValueRef value, LLVMValueRef ptr);

#endif
