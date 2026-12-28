// Helpers on CodeGenerator that decide nothing: diagnostics, basic blocks and stack slots.
//
// Many modules call these, so they are below all of them. A function that walks an AST
// node or evaluates an expression does not belong here: it would close a cycle of
// targets, which Bazel refuses.
#include "codegen.h"
#include "diagnostic.h"
#include <stdarg.h>
#include <stdio.h>

// Report a code-generation error and count it.
void codegen_error(CodeGenerator* codegen, Position pos, const char* format, ...) {
    if (!codegen) {
        return;
    }

    va_list args;
    va_start(args, format);
    diag_vemit(DIAG_ERROR, pos, NULL, NULL, format, args);
    va_end(args);

    codegen->error_count++;
}

// Report a warning and count it. Here because the backend module calls it.
void codegen_warning(CodeGenerator* codegen, Position pos, const char* format, ...) {
    if (!codegen) return;
    
    va_list args;
    va_start(args, format);
    diag_vemit(DIAG_WARNING, pos, NULL, NULL, format, args);
    va_end(args);
    codegen->warning_count++;
}

#if LLVM_AVAILABLE

// Append a basic block to the function being generated. Guarded exactly as it
// was in codegen.c, where it sat inside the #if LLVM_AVAILABLE span that runs
// from line 571 to the end of the emitting code.
LLVMBasicBlockRef codegen_create_block(CodeGenerator* codegen, const char* name) {
    if (!codegen || !codegen->current_function) {
        return NULL;
    }

    return LLVMAppendBasicBlockInContext(codegen->context, codegen->current_function, name);
}

// Helper functions
LLVMValueRef codegen_create_alloca(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    if (!codegen || !type) return NULL;

    return LLVMBuildAlloca(codegen->builder, type, name);
}

LLVMValueRef codegen_create_entry_alloca(CodeGenerator* codegen, LLVMTypeRef type, const char* name) {
    if (!codegen || !type || !codegen->current_function_info) return NULL;
    
    // Save current position
    LLVMBasicBlockRef current_block = LLVMGetInsertBlock(codegen->builder);
    
    // Move to beginning of entry block
    LLVMBasicBlockRef entry = codegen->current_function_info->entry_block;
    if (!entry) {
        entry = LLVMGetEntryBasicBlock(codegen->current_function);
    }
    
    LLVMValueRef first_instruction = LLVMGetFirstInstruction(entry);
    if (first_instruction) {
        LLVMPositionBuilderBefore(codegen->builder, first_instruction);
    } else {
        LLVMPositionBuilderAtEnd(codegen->builder, entry);
    }
    
    // Create alloca
    LLVMValueRef alloca = LLVMBuildAlloca(codegen->builder, type, name);
    
    // Restore position
    if (current_block) {
        LLVMPositionBuilderAtEnd(codegen->builder, current_block);
    }
    
    return alloca;
}

void codegen_set_insert_point(CodeGenerator* codegen, LLVMBasicBlockRef block) {
    if (!codegen || !block) return;
    
    LLVMPositionBuilderAtEnd(codegen->builder, block);
}

#endif
