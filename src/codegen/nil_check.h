// The inline test for a nil pointer, which panics at run time.
#ifndef NIL_CHECK_H
#define NIL_CHECK_H

#include "codegen.h"

// ADR 0001: emit an INLINE `ptr == null` compare + conditional branch to a
// cold fail block calling the noreturn goo_nil_deref_fail(file, line) — the
// shape of codegen_emit_bounds_check (element_access.h), applied to nil. The cond variant exists
// because some sites start from an extracted value or an existing i1 rather
// than a raw pointer. Both split the current block; the builder is left in
// the continue block.
void codegen_emit_nil_check_cond(CodeGenerator* codegen, LLVMValueRef is_nil,
                                 ASTNode* expr);
void codegen_emit_nil_check(CodeGenerator* codegen, LLVMValueRef ptr,
                            ASTNode* expr);
// Position-taking core of the cond variant, for a SYNTHESIZED body that has
// no ASTNode to take a position from (build_thunk's embedded-interface
// dispatch). Prefer the ASTNode forms everywhere an expression exists.
void codegen_emit_nil_check_cond_pos(CodeGenerator* codegen, LLVMValueRef is_nil,
                                     Position pos);

#endif
