#include "src/codegen/extern_decl.h"
#include "c_abi.h"
#include "freestanding.h"
#include "goo_assert.h"
#include "src/codegen/extern_symbols.h"
#include "xalloc.h"
#include <stdlib.h>

bool codegen_takes_extern_symbol(CodeGenerator* codegen, LLVMValueRef function, Position pos) {
    size_t length = 0;
    const char* name = function ? LLVMGetValueName2(function, &length) : NULL;
    if (!name || !codegen_is_extern_name(codegen, name)) {
        return false;
    }
    codegen_error(codegen, pos, "'%s' is declared as extern \"C\", so no Goo function can have this name", name);
    return true;
}

LLVMTypeRef extern_decl_size_type(CodeGenerator* codegen) {
    const unsigned bytes = LLVMPointerSize(LLVMGetModuleDataLayout(codegen->module));
    return LLVMIntTypeInContext(codegen->context, bytes * 8U);
}

static LLVMTypeRef crossing_type(CodeGenerator* codegen, const Type* type, bool is_size) {
    if (is_size) {
        return extern_decl_size_type(codegen);
    }
    if (type->kind == TYPE_STRING) {
        return LLVMPointerTypeInContext(codegen->context, 0);
    }
    return codegen_type_to_llvm(codegen, type);
}

bool extern_decl_is_size_param(const ExternDeclNode* decl, size_t index) {
    return ((decl->size_params >> index) & 1U) != 0U;
}

LLVMTypeRef extern_decl_type(CodeGenerator* codegen, const Type* type) {
    const ExternDeclNode* decl = (const ExternDeclNode*)type->data.function.extern_decl;
    const size_t count = type->data.function.param_count;
    LLVMTypeRef* params = xcalloc(count + 1U, sizeof(LLVMTypeRef));
    for (size_t i = 0; i < count; i++) {
        params[i] = crossing_type(codegen, type->data.function.param_types[i], extern_decl_is_size_param(decl, i));
    }
    const Type* result = type->data.function.return_type;
    LLVMTypeRef llvm_result = (result->kind == TYPE_VOID)
        ? LLVMVoidTypeInContext(codegen->context)
        : crossing_type(codegen, result, decl->size_result);
    LLVMTypeRef llvm_type =
        LLVMFunctionType(llvm_result, params, (unsigned)count, type->data.function.is_variadic);
    free(params);
    return llvm_type;
}

// The function with the C name. The runtime or codegen can have declared it (memcmp):
// reuse it, because a second one would get the name memcmp.1.
LLVMValueRef extern_decl_function(CodeGenerator* codegen, const ExternDeclNode* decl, LLVMTypeRef type) {
    LLVMValueRef function = LLVMGetNamedFunction(codegen->module, decl->name);
    const bool is_goo = function && !LLVMIsDeclaration(function);
    if (is_goo || LLVMGetNamedGlobal(codegen->module, decl->name)) {
        codegen_error(codegen, decl->base.pos, "extern \"C\": the program already uses the symbol '%s'", decl->name);
        return NULL;
    }
    const ExternSymbol* declared = extern_symbol_find(codegen, decl->name);
    if (!declared) {
        extern_symbol_record(codegen, decl->name, type);
    } else if (declared->type != type) {
        codegen_error(codegen, decl->base.pos, "extern \"C\": '%s' is declared with another type elsewhere",
                      decl->name);
        return NULL;
    } else {
        // The same declaration again, or a call of it.
    }
    return function ? function : LLVMAddFunction(codegen->module, decl->name, type);
}

// False after a diagnostic. See c_abi_is_float for the reason.
bool extern_decl_can_pass(CodeGenerator* codegen, const Type* type, Position pos) {
    if (!codegen->freestanding || !c_abi_is_float(type)) {
        return true;
    }
    codegen_error(codegen, pos, "extern \"C\": a %s cannot cross a C call for the target %s, which has soft floats",
                  type_to_string(type), codegen->freestanding->triple);
    return false;
}

static bool can_pass_all(CodeGenerator* codegen, const Type* function, Position pos) {
    for (size_t i = 0; i < function->data.function.param_count; i++) {
        if (!extern_decl_can_pass(codegen, function->data.function.param_types[i], pos)) {
            return false;
        }
    }
    return extern_decl_can_pass(codegen, function->data.function.return_type, pos);
}

int codegen_declare_extern(CodeGenerator* codegen, TypeChecker* checker, const ExternDeclNode* decl) {
    const Variable* symbol = type_checker_lookup_variable(checker, decl->name);
    GOO_ASSERT(symbol && (symbol->type->kind == TYPE_FUNCTION));
    if (!can_pass_all(codegen, symbol->type, decl->base.pos)) {
        return 0;
    }
    return (extern_decl_function(codegen, decl, extern_decl_type(codegen, symbol->type)) != NULL) ? 1 : 0;
}
