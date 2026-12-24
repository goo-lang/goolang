// A freestanding object: an ELF object that a C kernel links, with no Goo runtime, no
// libc and no start code. The contract is one rule: the object refers only to the hooks
// of goo_freestanding.h.
#ifndef FREESTANDING_H
#define FREESTANDING_H

#include "codegen.h"

#include <stdbool.h>
#include <stddef.h>

struct FreestandingTarget {
    const char* triple;
    const char* cpu;
    const char* features;
    LLVMRelocMode reloc;
    LLVMCodeModel code_model;
    // A C caller trusts that a 32-bit result fills a 64-bit register with its sign.
    bool extends_words;
    // The division functions that the kernel takes from libgcc, up to a NULL, or NULL if the
    // processor divides itself. The object may refer to them besides the hooks.
    const char* const* division;
    void (*initialise)(void);
};

// The row of the target table for a triple, or NULL. The table is closed: each row is
// one set of values that the gate tests, and a free choice could give wrong code with
// no message.
const FreestandingTarget* freestanding_target_find(const char* triple);

// The triples of the table, for an error message.
const char* freestanding_target_names(void);

// Make the module one for this target. Call it before the first lowering.
void freestanding_select(CodeGenerator* codegen, const FreestandingTarget* target);

// Between lowering and the optimizer: refuse func main and the reserved names, give C the
// symbols that it can use, and remove each call that LLVM would add for a memory intrinsic. `files` are the
// source files of the package. Lowering itself refuses an initialiser that needs code at
// start (codegen_generate_var_decl).
bool freestanding_prepare(CodeGenerator* codegen, TypeChecker* checker, ASTNode* const* files, size_t file_count);

// Does the object refer to the hooks only? Reports each other symbol. It reads the
// object and not the IR, because the back end adds calls after the IR (__udivdi3,
// __muldf3).
bool freestanding_check_object(CodeGenerator* codegen, const char* object, size_t size);

#endif
