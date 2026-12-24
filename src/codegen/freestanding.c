#include "freestanding.h"

#include <llvm-c/Transforms/PassBuilder.h>
#include <stdint.h>
#include <string.h>

static void initialise_x86(void) {
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
}

static void initialise_arm(void) {
    LLVMInitializeARMTargetInfo();
    LLVMInitializeARMTarget();
    LLVMInitializeARMTargetMC();
    LLVMInitializeARMAsmPrinter();
}

static void initialise_riscv(void) {
    LLVMInitializeRISCVTargetInfo();
    LLVMInitializeRISCVTarget();
    LLVMInitializeRISCVTargetMC();
    LLVMInitializeRISCVAsmPrinter();
}

// The ARM926EJ-S has no divide instruction, so each division by a variable is a call.
static const char* const k_arm_division[] = {
    "__aeabi_idiv", "__aeabi_idivmod", "__aeabi_uidiv", "__aeabi_uidivmod", "__aeabi_ldivmod", "__aeabi_uldivmod", NULL,
};

// Each row has soft floats: a kernel does not save the floating-point registers of the
// program that it interrupts, and with hard floats even the copy of a struct with a float
// uses them. Arithmetic on a float is then a call (__muldf3), and the contract refuses it.
// ARM has soft floats from its triple. riscv64 has them because the features have no f and
// no d, as clang does for this triple.
//
// strict-align: the ARM926EJ-S reads a wrong value from an unaligned address, and without
// the feature LLVM makes such a load. The medium code model is for a kernel above 2 GiB.
static const FreestandingTarget k_targets[] = {
    {"armv5te-none-eabi", "arm926ej-s", "+strict-align", LLVMRelocStatic, LLVMCodeModelDefault, false, k_arm_division,
     initialise_arm},
    {"i386-unknown-none-elf", "i686", "+soft-float", LLVMRelocStatic, LLVMCodeModelDefault, false, NULL,
     initialise_x86},
    {"riscv64-unknown-none-elf", "generic-rv64", "+m,+a,+c", LLVMRelocStatic, LLVMCodeModelMedium, true, NULL,
     initialise_riscv},
};

const FreestandingTarget* freestanding_target_find(const char* triple) {
    for (size_t i = 0; i < sizeof(k_targets) / sizeof(k_targets[0]); i++) {
        if (strcmp(k_targets[i].triple, triple) == 0) {
            return &k_targets[i];
        }
    }
    return NULL;
}

const char* freestanding_target_names(void) {
    return "armv5te-none-eabi, i386-unknown-none-elf, riscv64-unknown-none-elf";
}

void freestanding_select(CodeGenerator* codegen, const FreestandingTarget* target) {
    target->initialise();
    codegen->freestanding = target;
    // LLVM reads the ABI from the fourth part of a triple, and "armv5te-none-eabi" has
    // three. Without this step the ARM object has other names for its support functions.
    char* triple = LLVMNormalizeTargetTriple(target->triple);
    (void)codegen_set_target(codegen, triple, target->cpu, target->features);
    LLVMDisposeMessage(triple);
}

// ---- What C can use ----

// One machine word or a 64-bit integer. A string, a slice and the other kinds have two
// or more words, and C and Goo do not pass them in the same way.
static bool is_c_scalar(const Type* type) {
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_INT64:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_UINT64:
        case TYPE_POINTER:
            return true;
        default:
            return false;
    }
}

static bool is_c_data(const Type* type) {
    if (type->kind == TYPE_ARRAY) {
        return is_c_data(type->data.array.element_type);
    }
    if (type->kind == TYPE_STRUCT) {
        for (size_t i = 0; i < type->data.struct_type.field_count; i++) {
            if (!is_c_data(type->data.struct_type.fields[i].type)) {
                return false;
            }
        }
        return true;
    }
    return is_c_scalar(type);
}

static bool is_c_function(const Type* type) {
    if (type->kind != TYPE_FUNCTION) {
        return false;
    }
    for (size_t i = 0; i < type->data.function.param_count; i++) {
        if (!is_c_scalar(type->data.function.param_types[i])) {
            return false;
        }
    }
    const Type* result = type->data.function.return_type;
    return !result || (result->kind == TYPE_VOID) || is_c_scalar(result);
}

// A C caller trusts the upper bits of a register that holds a small result, and LLVM
// leaves them undefined with no attribute. A small parameter needs nothing: with no
// attribute, the function does not trust its upper bits.
static const char* result_extension(const FreestandingTarget* target, const Type* result) {
    switch (result->kind) {
        case TYPE_BOOL:
        case TYPE_UINT8:
        case TYPE_UINT16:
            return "zeroext";
        case TYPE_INT8:
        case TYPE_INT16:
            return "signext";
        case TYPE_INT32:
        case TYPE_UINT32:
            return target->extends_words ? "signext" : NULL;
        default:
            return NULL;
    }
}

static void extend_result(CodeGenerator* codegen, LLVMValueRef function, const Type* result) {
    const char* name = result ? result_extension(codegen->freestanding, result) : NULL;
    if (name) {
        const unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
        LLVMAddAttributeAtIndex(function, LLVMAttributeReturnIndex, LLVMCreateEnumAttribute(codegen->context, kind, 0));
    }
}

static void export_declaration(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* decl) {
    if (decl->type == AST_FUNC_DECL) {
        const FuncDeclNode* function = (const FuncDeclNode*)decl;
        LLVMValueRef value = function->receiver ? NULL : LLVMGetNamedFunction(codegen->module, function->name);
        const Variable* symbol = type_checker_lookup_variable(checker, function->name);
        if (value && symbol && is_c_function(symbol->type)) {
            LLVMSetLinkage(value, LLVMExternalLinkage);
            extend_result(codegen, value, symbol->type->data.function.return_type);
        }
    }
    if (decl->type == AST_VAR_DECL) {
        const VarDeclNode* variables = (const VarDeclNode*)decl;
        for (size_t i = 0; i < variables->name_count; i++) {
            LLVMValueRef value = LLVMGetNamedGlobal(codegen->module, variables->names[i]);
            const Variable* symbol = type_checker_lookup_variable(checker, variables->names[i]);
            if (value && symbol && is_c_data(symbol->type)) {
                LLVMSetLinkage(value, LLVMExternalLinkage);
            }
        }
    }
}

// Everything that the module defines is internal, except what C can use. A wrong call
// from C is then a link error and not a call with wrong arguments.
static void set_linkage(CodeGenerator* codegen, TypeChecker* checker, ASTNode* const* files, size_t file_count) {
    for (LLVMValueRef f = LLVMGetFirstFunction(codegen->module); f; f = LLVMGetNextFunction(f)) {
        if (!LLVMIsDeclaration(f)) {
            LLVMSetLinkage(f, LLVMInternalLinkage);
        }
    }
    // The one byte that a pointer to a value of size 0 points to. The runtime defines it
    // for other programs.
    LLVMValueRef zerobase = LLVMGetNamedGlobal(codegen->module, "goo_zerobase");
    if (zerobase) {
        LLVMSetInitializer(zerobase, LLVMConstNull(LLVMGlobalGetValueType(zerobase)));
    }
    for (LLVMValueRef g = LLVMGetFirstGlobal(codegen->module); g; g = LLVMGetNextGlobal(g)) {
        const bool is_exported = !LLVMIsDeclaration(g) && (LLVMGetLinkage(g) == LLVMExternalLinkage);
        if (is_exported) {
            LLVMSetLinkage(g, LLVMInternalLinkage);
        }
    }
    for (size_t i = 0; i < file_count; i++) {
        for (const ASTNode* decl = ((const ProgramNode*)files[i])->decls; decl; decl = decl->next) {
            export_declaration(codegen, checker, decl);
        }
    }
}

// ---- What the object cannot have ----

static bool is_allowed_name(CodeGenerator* codegen, Position pos, const char* name) {
    if (strncmp(name, "goo_", strlen("goo_")) != 0) {
        return true;
    }
    codegen_error(codegen, pos, "the name '%s' is reserved, because the Goo runtime uses the prefix goo_", name);
    return false;
}

static bool is_allowed_function(CodeGenerator* codegen, const FuncDeclNode* function) {
    if (function->receiver) {
        return true;
    }
    if (strcmp(function->name, "main") == 0) {
        codegen_error(codegen, function->base.pos, "a freestanding object has no func main, because nothing calls it");
        return false;
    }
    return is_allowed_name(codegen, function->base.pos, function->name);
}

static bool check_names(CodeGenerator* codegen, ASTNode* const* files, size_t file_count) {
    bool ok = true;
    for (size_t i = 0; i < file_count; i++) {
        for (const ASTNode* decl = ((const ProgramNode*)files[i])->decls; decl; decl = decl->next) {
            if (decl->type == AST_FUNC_DECL) {
                ok = is_allowed_function(codegen, (const FuncDeclNode*)decl) && ok;
            }
            if (decl->type == AST_VAR_DECL) {
                const VarDeclNode* variables = (const VarDeclNode*)decl;
                for (size_t n = 0; n < variables->name_count; n++) {
                    ok = is_allowed_name(codegen, decl->pos, variables->names[n]) && ok;
                }
            }
        }
    }
    return ok;
}

// ---- Memory intrinsics ----

// Build `void name(ptr to, <source> from, i64 count)`, a loop over bytes. The source is
// a byte for a fill and a pointer for a copy.
static LLVMValueRef build_byte_loop(CodeGenerator* codegen, const char* name, bool copy) {
    LLVMValueRef existing = LLVMGetNamedFunction(codegen->module, name);
    if (existing) {
        return existing;
    }
    LLVMContextRef context = codegen->context;
    LLVMTypeRef byte = LLVMInt8TypeInContext(context);
    LLVMTypeRef word = LLVMInt64TypeInContext(context);
    LLVMTypeRef pointer = LLVMPointerTypeInContext(context, 0);
    LLVMTypeRef params[3] = {pointer, copy ? pointer : byte, word};
    LLVMValueRef function =
        LLVMAddFunction(codegen->module, name, LLVMFunctionType(LLVMVoidTypeInContext(context), params, 3, 0));
    LLVMSetLinkage(function, LLVMInternalLinkage);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context, function, "entry");
    LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(context, function, "loop");
    LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(context, function, "done");
    LLVMBuilderRef b = LLVMCreateBuilderInContext(context);
    LLVMValueRef to = LLVMGetParam(function, 0);
    LLVMValueRef from = LLVMGetParam(function, 1);
    LLVMValueRef count = LLVMGetParam(function, 2);
    LLVMValueRef zero = LLVMConstNull(word);

    LLVMPositionBuilderAtEnd(b, entry);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, count, zero, "empty"), done, loop);
    LLVMPositionBuilderAtEnd(b, loop);
    LLVMValueRef i = LLVMBuildPhi(b, word, "i");
    LLVMValueRef value = from;
    if (copy) {
        value = LLVMBuildLoad2(b, byte, LLVMBuildInBoundsGEP2(b, byte, from, &i, 1, "from_i"), "value");
    }
    LLVMBuildStore(b, value, LLVMBuildInBoundsGEP2(b, byte, to, &i, 1, "to_i"));
    LLVMValueRef next = LLVMBuildAdd(b, i, LLVMConstInt(word, 1, 0), "next");
    LLVMValueRef values[2] = {zero, next};
    LLVMBasicBlockRef blocks[2] = {entry, loop};
    LLVMAddIncoming(i, values, blocks, 2);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, next, count, "last"), done, loop);
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
    return function;
}

// The back end turns a large memory intrinsic into a call of memset or memcpy. Replace
// the call with our loop.
static void replace_memory_intrinsic(CodeGenerator* codegen, LLVMValueRef instruction) {
    const bool fill = LLVMIsAMemSetInst(instruction) != NULL;
    if (!fill && !LLVMIsAMemCpyInst(instruction)) {
        return;
    }
    LLVMValueRef loop = fill ? build_byte_loop(codegen, "goo.fill", false) : build_byte_loop(codegen, "goo.copy", true);
    LLVMValueRef args[3] = {LLVMGetOperand(instruction, 0), LLVMGetOperand(instruction, 1),
                            LLVMGetOperand(instruction, 2)};
    LLVMBuilderRef b = LLVMCreateBuilderInContext(codegen->context);
    LLVMPositionBuilderBefore(b, instruction);
    LLVMBuildCall2(b, LLVMGlobalGetValueType(loop), loop, args, 3, "");
    LLVMDisposeBuilder(b);
    LLVMInstructionEraseFromParent(instruction);
}

static void replace_memory_intrinsics(CodeGenerator* codegen, LLVMValueRef function) {
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block; block = LLVMGetNextBasicBlock(block)) {
        LLVMValueRef next = NULL;
        for (LLVMValueRef instruction = LLVMGetFirstInstruction(block); instruction; instruction = next) {
            next = LLVMGetNextInstruction(instruction);
            replace_memory_intrinsic(codegen, instruction);
        }
    }
}

// Without "no-builtins", the optimizer finds the loops again and makes a memset.
static void set_attributes(CodeGenerator* codegen, LLVMValueRef function) {
    const unsigned nounwind = LLVMGetEnumAttributeKindForName("nounwind", strlen("nounwind"));
    LLVMAttributeRef attributes[2] = {
        LLVMCreateEnumAttribute(codegen->context, nounwind, 0),
        LLVMCreateStringAttribute(codegen->context, "no-builtins", (unsigned)strlen("no-builtins"), "", 0),
    };
    for (size_t i = 0; i < 2U; i++) {
        LLVMAddAttributeAtIndex(function, LLVMAttributeFunctionIndex, attributes[i]);
    }
}

// Without this, an unused function of an imported package brings its symbols along.
static bool remove_unused(CodeGenerator* codegen) {
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    LLVMErrorRef error = LLVMRunPasses(codegen->module, "globaldce", NULL, options);
    LLVMDisposePassBuilderOptions(options);
    if (error) {
        char* message = LLVMGetErrorMessage(error);
        codegen_error(codegen, (Position){0}, "cannot remove the unused functions: %s", message);
        LLVMDisposeErrorMessage(message);
        return false;
    }
    return true;
}

bool freestanding_prepare(CodeGenerator* codegen, TypeChecker* checker, ASTNode* const* files, size_t file_count) {
    if (!check_names(codegen, files, file_count)) {
        return false;
    }
    set_linkage(codegen, checker, files, file_count);
    if (!remove_unused(codegen)) {
        return false;
    }
    for (LLVMValueRef f = LLVMGetFirstFunction(codegen->module); f; f = LLVMGetNextFunction(f)) {
        if (!LLVMIsDeclaration(f)) {
            replace_memory_intrinsics(codegen, f);
            set_attributes(codegen, f);
        }
    }
    return true;
}

// ---- The symbols of the object ----

static uint64_t read_field(const char* object, size_t offset, size_t width) {
    uint64_t value = 0;
    for (size_t i = 0; i < width; i++) {
        value |= (uint64_t)(unsigned char)object[offset + i] << (8U * i);
    }
    return value;
}

// Where ELF keeps the fields that this file reads. Each target is little endian.
typedef struct ElfLayout {
    size_t word;            // bytes of an address or an offset
    size_t section_offset;  // in the file header
    size_t section_size;
    size_t section_count;
    size_t offset;          // in a section header
    size_t size;
    size_t link;
    size_t symbol_size;
    size_t symbol_section;  // in a symbol
} ElfLayout;

static const ElfLayout k_elf32 = {4, 0x20, 0x2E, 0x30, 0x10, 0x14, 0x18, 16, 14};
static const ElfLayout k_elf64 = {8, 0x28, 0x3A, 0x3C, 0x18, 0x20, 0x28, 24, 6};

static bool is_in(const char* const* names, const char* name) {
    for (size_t i = 0; names && names[i]; i++) {
        if (strcmp(names[i], name) == 0) {
            return true;
        }
    }
    return false;
}

static const char* const k_hooks[] = {
    "goo_panic", "goo_panic_n", "goo_bounds_fail", "goo_slice_bounds_fail", "goo_nil_deref_fail", NULL,
};

bool freestanding_check_object(CodeGenerator* codegen, const char* object, size_t size) {
    const uint64_t magic = 0x464C457FU;  // 0x7F and "ELF"
    if ((size < 0x40U) || (read_field(object, 0, 4) != magic)) {
        codegen_error(codegen, (Position){0}, "internal: the freestanding object is not an ELF file");
        return false;
    }
    const uint64_t symbol_table = 2;  // SHT_SYMTAB
    const ElfLayout* elf = (read_field(object, 4, 1) == 1U) ? &k_elf32 : &k_elf64;
    const size_t sections = (size_t)read_field(object, elf->section_offset, elf->word);
    const size_t header = (size_t)read_field(object, elf->section_size, 2);
    const size_t count = (size_t)read_field(object, elf->section_count, 2);
    bool found = false;
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        const size_t section = sections + (i * header);
        if (read_field(object, section + 4U, 4) != symbol_table) {
            continue;
        }
        found = true;
        const size_t strings_section = sections + ((size_t)read_field(object, section + elf->link, 4) * header);
        const char* names = &object[read_field(object, strings_section + elf->offset, elf->word)];
        const size_t first = (size_t)read_field(object, section + elf->offset, elf->word);
        const size_t end = first + (size_t)read_field(object, section + elf->size, elf->word);
        // The first symbol is a null entry.
        for (size_t symbol = first + elf->symbol_size; symbol < end; symbol += elf->symbol_size) {
            const char* name = &names[read_field(object, symbol, 4)];
            const bool undefined = read_field(object, symbol + elf->symbol_section, 2) == 0U;
            if (undefined && !is_in(k_hooks, name) && !is_in(codegen->freestanding->division, name)) {
                codegen_error(codegen, (Position){0},
                              "the object needs '%s', and a freestanding object has only the hooks of "
                              "goo_freestanding.h", name);
                ok = false;
            }
        }
    }
    if (!found) {
        codegen_error(codegen, (Position){0}, "internal: the freestanding object has no symbol table");
    }
    return found && ok;
}
