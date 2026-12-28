// The target of the module: the triple, the CPU, the features and the data layout.
#include "src/codegen/backend.h"
#include "src/codegen/backend_internal.h"

#include "diagnostic.h"
#include "freestanding.h"
#include "goo_assert.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

// WebAssembly target configuration
#if LLVM_AVAILABLE
static int codegen_configure_wasm_target(CodeGenerator* codegen) {
    if (!codegen) return 0;
    
    // Configure WebAssembly-specific settings
    // For example, set the correct calling convention, enable SIMD, etc.
    // This is a placeholder for actual WebAssembly target configuration
    Position pos = {0, 0, 0, "codegen"};
    codegen_warning(codegen, pos, "Configuring WebAssembly target - this is a placeholder");
    return 1;
}
#endif

int codegen_set_target(CodeGenerator* codegen __attribute__((unused)), const char* triple __attribute__((unused)), const char* cpu __attribute__((unused)), const char* features __attribute__((unused))) {
    if (!codegen) return 0;
    
#if LLVM_AVAILABLE
    if (triple) {
        free(codegen->target_triple);
        codegen->target_triple = xstrdup(triple);
    }
    if (cpu) {
        free(codegen->target_cpu);
        codegen->target_cpu = xstrdup(cpu);
    }
    if (features) {
        free(codegen->target_features);
        codegen->target_features = xstrdup(features);
    }
    return 1;
#else
    return 0;
#endif
}

#if LLVM_AVAILABLE
// Did the last POSIX call (read, waitpid) fail only because a signal
// interrupted it? cppcheck's Rule 22.10 check accepts an errno test only after
// an ISO C errno-setting function, so each EINTR test in this file is one
// finding; the retry loops share this one.
bool backend_interrupted_by_signal(void) {
    return errno == EINTR;
}

// Child half of target_cpu_usable: compile an empty function for the CPU.
// LLVM rejects a CPU in two ways a caller cannot catch: an unknown name prints
// "not a recognized processor" and carries on with a generic subtarget, and a
// CPU that cannot run the triple (i386 on x86_64) ends in report_fatal_error,
// which exits the process. So the trial runs here, in a child, and its exit
// status and stderr are the verdict. Never returns.
static void target_cpu_trial(const char* triple, const char* cpu, const char* features) {
    int status = 2;
    LLVMTargetRef target = NULL;
    char* err = NULL;
    // The driver checks the CPU before codegen_initialize_target registers
    // the targets; registering twice is harmless, and this is the child's copy.
    (void)LLVMInitializeNativeTarget();
    (void)LLVMInitializeNativeAsmPrinter();
    if (LLVMGetTargetFromTriple(triple, &target, &err) == 0) {
        LLVMTargetMachineRef tm = LLVMCreateTargetMachine(
            target, triple, cpu, features,
            LLVMCodeGenLevelNone, LLVMRelocDefault, LLVMCodeModelDefault);
        LLVMContextRef ctx = LLVMContextCreate();
        LLVMModuleRef mod = LLVMModuleCreateWithNameInContext("target_cpu_trial", ctx);
        LLVMSetTarget(mod, triple);
        LLVMTypeRef fn_type = LLVMFunctionType(LLVMVoidTypeInContext(ctx), NULL, 0, 0);
        LLVMValueRef fn = LLVMAddFunction(mod, "trial", fn_type);
        LLVMBuilderRef b = LLVMCreateBuilderInContext(ctx);
        LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(ctx, fn, "entry"));
        (void)LLVMBuildRetVoid(b);
        LLVMMemoryBufferRef obj = NULL;
        if ((tm != NULL) &&
            (LLVMTargetMachineEmitToMemoryBuffer(tm, mod, LLVMObjectFile, &err, &obj) == 0)) {
            status = 0;
        }
    }
    if (err != NULL) {
        (void)fprintf(stderr, "%s\n", err);
    }
    (void)fflush(stderr);
    _exit(status);
}

// Is cpu one LLVM can generate code for on the target triple? 1 if so;
// otherwise 0 with ONE diagnostic that quotes LLVM's first complaint.
static int target_cpu_usable(CodeGenerator* codegen, const char* cpu, const char* features) {
    // The triple every emit path uses: the configured one, else LLVM's default.
    char* default_triple = (codegen->target_triple == NULL) ? LLVMGetDefaultTargetTriple() : NULL;
    const char* triple = (default_triple != NULL) ? default_triple : codegen->target_triple;
    GOO_ASSERT((triple != NULL) && (triple[0] != '\0'));
    int usable = 0;
    const char* sys_error = NULL;   // set when the check itself could not run
    char first[256] = {0};          // the first line LLVM wrote, NUL-terminated
    int fds[2] = {-1, -1};
    pid_t pid = -1;
    if (pipe(fds) != 0) {
        sys_error = strerror(errno);
    } else {
        // LLVM's fatal path in the child can end in exit(), which flushes
        // inherited stdio buffers: empty them first so nothing prints twice.
        (void)fflush(stdout);
        (void)fflush(stderr);
        pid = fork();
        if (pid < 0) {
            sys_error = strerror(errno);
            (void)close(fds[0]);
            (void)close(fds[1]);
        }
    }
    if (pid > 0) {
        (void)close(fds[1]);
        // Keep the first 255 bytes; drain the rest so the child never blocks.
        char chunk[512];
        size_t used = 0;
        ssize_t n = read(fds[0], chunk, sizeof chunk);
        while ((n > 0) || ((n < 0) && backend_interrupted_by_signal())) {
            for (ssize_t k = 0; (k < n) && (used < (sizeof first - 1U)); k++) {
                first[used] = chunk[k];
                used++;
            }
            n = read(fds[0], chunk, sizeof chunk);
        }
        (void)close(fds[0]);
        int status = 0;
        pid_t waited = waitpid(pid, &status, 0);
        while ((waited < 0) && backend_interrupted_by_signal()) {
            waited = waitpid(pid, &status, 0);
        }
        char* nl = strchr(first, '\n');
        if (nl != NULL) {
            *nl = '\0';
        }
        // A clean exit is not enough: an unknown name only WARNS and builds
        // for the generic CPU, which is exactly the silent fallback refused
        // here. A failed waitpid is no verdict at all, so it refuses too.
        usable = ((waited == pid) && WIFEXITED(status) &&
                  (WEXITSTATUS(status) == 0) && (used == 0U)) ? 1 : 0;
    }
    if (pid == 0) {
        // A refused CPU may end in abort(); it must not leave a core file.
        const struct rlimit no_core = {0, 0};
        (void)setrlimit(RLIMIT_CORE, &no_core);
        (void)close(fds[0]);
        (void)dup2(fds[1], STDERR_FILENO);
        target_cpu_trial(triple, cpu, features);
    }
    LLVMDisposeMessage(default_triple);
    if (sys_error != NULL) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                      "--target-cpu=%s: cannot check the CPU: %s", cpu, sys_error);
    } else if (usable == 0) {
        const char* why = (first[0] != '\0') ? first : "LLVM cannot generate code for it";
        // LLVM's fatal errors begin "LLVM ERROR: "; the flag is the context.
        if (strncmp(why, "LLVM ERROR: ", 12) == 0) {
            why += 12;
        }
        // goo refuses the CPU, so LLVM's "(ignoring processor)" is not true here.
        char* ignoring = strstr(first, " (ignoring processor)");
        if (ignoring != NULL) {
            *ignoring = '\0';
        }
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "--target-cpu=%s: %s", cpu, why);
    } else {
        // usable: nothing to report
    }
    return usable;
}
#endif

int codegen_set_target_cpu(CodeGenerator* codegen, const char* cpu) {
    GOO_ASSERT((codegen != NULL) && (cpu != NULL));
    int ok = 0;
#if LLVM_AVAILABLE
    if (strcmp(cpu, "native") != 0) {
        ok = target_cpu_usable(codegen, cpu, "");
        if (ok != 0) {
            ok = codegen_set_target(codegen, NULL, cpu, NULL);
        }
    } else {
        char* host_cpu = LLVMGetHostCPUName();
        char* host_features = LLVMGetHostCPUFeatures();
        if ((host_cpu == NULL) || (host_cpu[0] == '\0')) {
            codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                          "--target-cpu=native: LLVM cannot name this machine's CPU");
        } else {
            ok = codegen_set_target(codegen, NULL, host_cpu, host_features);
        }
        LLVMDisposeMessage(host_cpu);
        LLVMDisposeMessage(host_features);
    }
#else
    codegen_error(codegen, (Position){0, 0, 0, "codegen"},
                  "--target-cpu needs LLVM support");
#endif
    return ok;
}

#if LLVM_AVAILABLE
// The one place that makes a target machine, so that the data layout, the optimizer and
// the back end agree on the CPU, the relocation model and the code model. NULL after an
// error message.
LLVMTargetMachineRef backend_create_target_machine(CodeGenerator* codegen, LLVMCodeGenOptLevel level) {
    const char* triple = LLVMGetTarget(codegen->module);
    LLVMTargetRef target = NULL;
    char* error = NULL;
    if (LLVMGetTargetFromTriple(triple, &target, &error)) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Failed to get target: %s", error);
        LLVMDisposeMessage(error);
        return NULL;
    }
    LLVMRelocMode reloc = LLVMRelocDefault;
    LLVMCodeModel code_model = LLVMCodeModelDefault;
    if (codegen->freestanding) {
        reloc = codegen->freestanding->reloc;
        code_model = codegen->freestanding->code_model;
    }
    LLVMTargetMachineRef machine = LLVMCreateTargetMachine(
        target, triple, codegen->target_cpu ? codegen->target_cpu : "generic",
        codegen->target_features ? codegen->target_features : "", level,
        reloc, code_model);
    if (!machine) {
        codegen_error(codegen, (Position){0, 0, 0, "codegen"}, "Failed to create target machine");
    }
    return machine;
}

// -O0 keeps LLVMCodeGenLevelDefault, because the output of the default build must not
// change. Only -O3 asks the back end for more. -O1 and -O2 do their work on the IR, in
// codegen_optimize.
LLVMCodeGenOptLevel backend_level(int opt_level) {
    return (opt_level >= 3) ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault;
}

// Give the module the data layout of its triple. This must come before any lowering:
// without a layout LLVM uses its defaults, in which an i64 has the alignment 4. Each
// size that lowering asks for is then wrong: the payload of an enum, the slot of a
// channel, the bytes to clear in an array. An optimizer pass also folds a field offset
// with the layout it finds, so the layout must not change later.
static int set_module_data_layout(CodeGenerator* codegen) {
    LLVMTargetMachineRef machine = backend_create_target_machine(codegen, LLVMCodeGenLevelNone);
    if (!machine) {
        return 0;
    }
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(machine);
    LLVMSetModuleDataLayout(codegen->module, layout);
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(machine);
    return 1;
}
#endif

int codegen_initialize_target(CodeGenerator* codegen) {
    if (!codegen) return 0;
    
#if LLVM_AVAILABLE
    LLVMInitializeNativeTarget();
    LLVMInitializeNativeAsmPrinter();
    LLVMInitializeNativeAsmParser();
    
    // Initialize WebAssembly target
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTargetMC();
    LLVMInitializeWebAssemblyAsmPrinter();
    
    // Set target triple for module
    if (codegen->target_triple) {
        LLVMSetTarget(codegen->module, codegen->target_triple);
        
        // Configure WebAssembly-specific features
        if (strstr(codegen->target_triple, "wasm32")) {
            codegen_configure_wasm_target(codegen);
        }
    } else {
        char* default_triple = LLVMGetDefaultTargetTriple();
        LLVMSetTarget(codegen->module, default_triple);
        LLVMDisposeMessage(default_triple);
    }
    
    return set_module_data_layout(codegen);
#else
    return 0;
#endif
}
