// The finished module as LLVM IR or as an object file, the check of it, and the optimizer.
#include "src/codegen/backend.h"
#include "src/codegen/backend_internal.h"

#include "diagnostic.h"
#include "freestanding.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#if LLVM_AVAILABLE
// Under --sim the archive's sim_main.o defines the C `main`, and runs the
// program's own main as coroutine 0 under the name goo_sim_program_main. The
// rename happens on the module, so --emit-llvm shows what the object holds.
// A second call finds no `main` and does nothing.
void backend_apply_sim_rename(CodeGenerator* codegen) {
    if (!codegen->sim_link) { return; }
    LLVMValueRef main_fn = LLVMGetNamedFunction(codegen->module, "main");
    if (main_fn) {
        LLVMSetValueName2(main_fn, "goo_sim_program_main", strlen("goo_sim_program_main"));
    }
}
#endif

#if LLVM_AVAILABLE
static void drop_empty_access(LLVMTargetDataRef layout, LLVMValueRef instruction) {
    const bool load = LLVMIsALoadInst(instruction) != NULL;
    if (!load && !LLVMIsAStoreInst(instruction)) {
        return;
    }
    LLVMTypeRef type = LLVMTypeOf(load ? instruction : LLVMGetOperand(instruction, 0));
    if (LLVMABISizeOfType(layout, type) != 0U) {
        return;
    }
    if (load) {
        LLVMReplaceAllUsesWith(instruction, LLVMConstNull(type));
    }
    LLVMInstructionEraseFromParent(instruction);
}
#endif

void codegen_drop_empty_accesses(CodeGenerator* codegen) {
#if LLVM_AVAILABLE
    LLVMTargetDataRef layout = LLVMGetModuleDataLayout(codegen->module);
    for (LLVMValueRef f = LLVMGetFirstFunction(codegen->module); f; f = LLVMGetNextFunction(f)) {
        for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block)) {
            LLVMValueRef next = NULL;
            for (LLVMValueRef i = LLVMGetFirstInstruction(block); i; i = next) {
                next = LLVMGetNextInstruction(i);
                drop_empty_access(layout, i);
            }
        }
    }
#else
    (void)codegen;
#endif
}

int codegen_emit_llvm_ir(CodeGenerator* codegen __attribute__((unused)), const char* filename __attribute__((unused))) {
#if LLVM_AVAILABLE
    if (!codegen || !filename) return 0;
    backend_apply_sim_rename(codegen);
    
    char* error_message = NULL;
    if (LLVMPrintModuleToFile(codegen->module, filename, &error_message)) {
        diag_emit(DIAG_ERROR, (Position){0}, NULL, NULL, "Error writing LLVM IR: %s", error_message);
        LLVMDisposeMessage(error_message);
        return 0;
    }
    
    return 1;
#else
    return 0;
#endif
}

bool codegen_remove_unused(CodeGenerator* codegen) {
#if LLVM_AVAILABLE
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    LLVMErrorRef error = LLVMRunPasses(codegen->module, "globaldce", NULL, options);
    LLVMDisposePassBuilderOptions(options);
    if (error) {
        char* message = LLVMGetErrorMessage(error);
        codegen_error(codegen, (Position){0}, "cannot remove the unused functions: %s", message);
        LLVMDisposeErrorMessage(message);
        return false;
    }
#else
    (void)codegen;
#endif
    return true;
}

int codegen_emit_object_file(CodeGenerator* codegen, const char* filename) {
#if LLVM_AVAILABLE
    if (!codegen || !filename) return 0;
    if (!codegen_verify_module(codegen)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Module verification failed");
        return 0;
    }
    if (!codegen->target_machine) {
        codegen->target_machine = backend_create_target_machine(codegen, backend_level(codegen->opt_level));
        if (!codegen->target_machine) {
            return 0;
        }
    }
    char* error = NULL;
    LLVMMemoryBufferRef object = NULL;
    if (LLVMTargetMachineEmitToMemoryBuffer(codegen->target_machine, codegen->module, LLVMObjectFile, &error, &object)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Failed to emit object file: %s", error);
        LLVMDisposeMessage(error);
        return 0;
    }
    const char* bytes = LLVMGetBufferStart(object);
    const size_t size = LLVMGetBufferSize(object);
    bool ok = !codegen->freestanding || freestanding_check_object(codegen, bytes, size);
    if (ok) {
        FILE* file = fopen(filename, "wb");
        ok = file && (fwrite(bytes, 1, size, file) == size);
        ok = file && (fclose(file) == 0) && ok;
        if (!ok) {
            codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "cannot write '%s': %s", filename, strerror(errno));
        }
    }
    LLVMDisposeMemoryBuffer(object);
    return ok ? 1 : 0;
#else
    return 0;
#endif
}

int codegen_optimize(CodeGenerator* codegen, int level) {
#if LLVM_AVAILABLE
    if (!codegen) return 0;
    // O0 is the byte-identical contract: skip entirely, no IR mutation,
    // no target machine built. Every fixture compiled without -O must see
    // exactly the same IR as before this function existed.
    if (level <= 0) return 1;

    // The passes ask the target machine for costs (vectorization does). The driver runs
    // this before it emits, so codegen->target_machine does not exist yet.
    LLVMTargetMachineRef tm = backend_create_target_machine(codegen, backend_level(level));
    if (!tm) {
        return 0;
    }

    const char* pipeline = "default<O1>";
    if (level == 2) pipeline = "default<O2>";
    else if (level >= 3) pipeline = "default<O3>";

    LLVMPassBuilderOptionsRef opts = LLVMCreatePassBuilderOptions();
    LLVMErrorRef err = LLVMRunPasses(codegen->module, pipeline, tm, opts);
    LLVMDisposePassBuilderOptions(opts);
    LLVMDisposeTargetMachine(tm);

    if (err) {
        char* msg = LLVMGetErrorMessage(err);
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                     "Optimization passes failed: %s", msg);
        LLVMDisposeErrorMessage(msg);
        return 0;
    }

    return 1;
#else
    (void)codegen;
    (void)level;
    return 1;
#endif
}

int codegen_verify_module(CodeGenerator* codegen __attribute__((unused))) {
#if LLVM_AVAILABLE
    if (!codegen) return 0;
    
    char* error_message = NULL;
    if (LLVMVerifyModule(codegen->module, LLVMReturnStatusAction, &error_message)) {
        diag_emit(DIAG_ERROR, (Position){0}, NULL, NULL, "Module verification failed: %s", error_message);
        LLVMDisposeMessage(error_message);
        return 0;
    }
    
    return 1;
#else
    return 0;
#endif
}
