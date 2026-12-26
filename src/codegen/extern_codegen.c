// A C function and its calls. The symbol is the C name, the types are those of the C
// function, and a small value gets the extension that the C side trusts.
#include "extern_codegen.h"

#include "c_abi.h"
#include "freestanding.h"
#include "goo_assert.h"
#include "xalloc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The declared type is kept here, because the symbol can have another one: codegen itself
// declares memcmp, and perhaps before it comes to the line of the program.
typedef struct ExternSymbol {
    char* name;
    LLVMTypeRef type;
} ExternSymbol;

static const ExternSymbol* find_symbol(const CodeGenerator* codegen, const char* name) {
    for (size_t i = 0; i < codegen->extern_symbol_count; i++) {
        const ExternSymbol* symbol = &codegen->extern_symbols[i];
        if (strcmp(symbol->name, name) == 0) {
            return symbol;
        }
    }
    return NULL;
}

bool codegen_is_extern_name(const CodeGenerator* codegen, const char* name) {
    return find_symbol(codegen, name) != NULL;
}

static void record_symbol(CodeGenerator* codegen, const char* name, LLVMTypeRef type) {
    const size_t count = codegen->extern_symbol_count + 1U;
    codegen->extern_symbols = xrealloc(codegen->extern_symbols, count * sizeof(ExternSymbol));
    // Field by field from a variable: for a shorter form, GCC 14 or cppcheck 2.13 reports a leak.
    char* copy = xstrdup(name);
    codegen->extern_symbols[count - 1U].name = copy;
    codegen->extern_symbols[count - 1U].type = type;
    codegen->extern_symbol_count = count;
}

void codegen_free_externs(CodeGenerator* codegen) {
    for (size_t i = 0; i < codegen->extern_symbol_count; i++) {
        free(codegen->extern_symbols[i].name);
    }
    free(codegen->extern_symbols);
}

bool codegen_takes_extern_symbol(CodeGenerator* codegen, LLVMValueRef function, Position pos) {
    size_t length = 0;
    const char* name = function ? LLVMGetValueName2(function, &length) : NULL;
    if (!name || !codegen_is_extern_name(codegen, name)) {
        return false;
    }
    codegen_error(codegen, pos, "'%s' is declared as extern \"C\", so no Goo function can have this name", name);
    return true;
}

// ---- The types ----

static LLVMTypeRef size_type(CodeGenerator* codegen) {
    const unsigned bytes = LLVMPointerSize(LLVMGetModuleDataLayout(codegen->module));
    return LLVMIntTypeInContext(codegen->context, bytes * 8U);
}

static LLVMTypeRef crossing_type(CodeGenerator* codegen, const Type* type, bool is_size) {
    if (is_size) {
        return size_type(codegen);
    }
    if (type->kind == TYPE_STRING) {
        return LLVMPointerTypeInContext(codegen->context, 0);
    }
    return codegen_type_to_llvm(codegen, type);
}

static bool is_size_param(const ExternDeclNode* decl, size_t index) {
    return ((decl->size_params >> index) & 1U) != 0U;
}

static LLVMTypeRef function_type(CodeGenerator* codegen, const Type* type) {
    const ExternDeclNode* decl = (const ExternDeclNode*)type->data.function.extern_decl;
    const size_t count = type->data.function.param_count;
    LLVMTypeRef* params = xcalloc(count + 1U, sizeof(LLVMTypeRef));
    for (size_t i = 0; i < count; i++) {
        params[i] = crossing_type(codegen, type->data.function.param_types[i], is_size_param(decl, i));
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
static LLVMValueRef c_function(CodeGenerator* codegen, const ExternDeclNode* decl, LLVMTypeRef type) {
    LLVMValueRef function = LLVMGetNamedFunction(codegen->module, decl->name);
    const bool is_goo = function && !LLVMIsDeclaration(function);
    if (is_goo || LLVMGetNamedGlobal(codegen->module, decl->name)) {
        codegen_error(codegen, decl->base.pos, "extern \"C\": the program already uses the symbol '%s'", decl->name);
        return NULL;
    }
    const ExternSymbol* declared = find_symbol(codegen, decl->name);
    if (!declared) {
        record_symbol(codegen, decl->name, type);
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
static bool can_pass(CodeGenerator* codegen, const Type* type, Position pos) {
    if (!codegen->freestanding || !c_abi_is_float(type)) {
        return true;
    }
    codegen_error(codegen, pos, "extern \"C\": a %s cannot cross a C call for the target %s, which has soft floats",
                  type_to_string(type), codegen->freestanding->triple);
    return false;
}

static bool can_pass_all(CodeGenerator* codegen, const Type* function, Position pos) {
    for (size_t i = 0; i < function->data.function.param_count; i++) {
        if (!can_pass(codegen, function->data.function.param_types[i], pos)) {
            return false;
        }
    }
    return can_pass(codegen, function->data.function.return_type, pos);
}

int codegen_declare_extern(CodeGenerator* codegen, TypeChecker* checker, const ExternDeclNode* decl) {
    const Variable* symbol = type_checker_lookup_variable(checker, decl->name);
    GOO_ASSERT(symbol && (symbol->type->kind == TYPE_FUNCTION));
    if (!can_pass_all(codegen, symbol->type, decl->base.pos)) {
        return 0;
    }
    return (c_function(codegen, decl, function_type(codegen, symbol->type)) != NULL) ? 1 : 0;
}

// ---- The call ----

bool codegen_is_extern_call(const CallExprNode* call) {
    const Type* type = call->function->node_type;
    return type && (type->kind == TYPE_FUNCTION) && type->data.function.extern_decl;
}

// The value of an argument, loaded from its place if it has one.
static LLVMValueRef load_value(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg, const Type** type) {
    ValueInfo* value = codegen_generate_expression(codegen, checker, arg);
    if (!value) {
        return NULL;
    }
    LLVMValueRef result = value->llvm_value;
    if (value->is_lvalue) {
        result = LLVMBuildLoad2(codegen->builder, codegen_type_to_llvm(codegen, value->goo_type), result, "carg");
    }
    *type = value->goo_type;
    value_info_free(value);
    return result;
}

// The checker proved that `arg` is a constant string with no NUL.
static LLVMValueRef c_string(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg) {
    char* bytes = NULL;
    size_t length = 0;
    if (!goo_fold_const_string_ctx(checker, arg, &bytes, &length)) {
        codegen_error(codegen, arg->pos, "internal: the constant string of a C call is unknown here");
        return NULL;
    }
    LLVMValueRef pointer = LLVMBuildGlobalStringPtr(codegen->builder, bytes, "cstr");
    free(bytes);
    return pointer;
}

// Convert an integer or a bool to `to`, with the sign of its Goo type.
static LLVMValueRef to_width(CodeGenerator* codegen, LLVMValueRef value, const Type* from, LLVMTypeRef to) {
    const bool is_integer_target = LLVMGetTypeKind(to) == LLVMIntegerTypeKind;
    if (!is_integer_target) {
        return value;
    }
    const bool is_signed = type_is_integer(from) && type_is_signed(from);
    return LLVMBuildIntCast2(codegen->builder, value, to, is_signed, "cwiden");
}

// size_t has 32 bits on a 32-bit target, and a larger value must not lose bits.
static LLVMValueRef to_size(CodeGenerator* codegen, LLVMValueRef value, const ASTNode* arg) {
    LLVMTypeRef size = size_type(codegen);
    if (LLVMGetIntTypeWidth(size) == 64U) {
        return value;
    }
    LLVMValueRef panic = LLVMGetNamedFunction(codegen->module, "goo_panic");
    if (!panic) {
        codegen_error(codegen, arg->pos, "internal: goo_panic is not declared");
        return NULL;
    }
    LLVMValueRef limit = LLVMConstInt(LLVMTypeOf(value), UINT32_MAX, 0);
    LLVMValueRef too_large = LLVMBuildICmp(codegen->builder, LLVMIntUGT, value, limit, "size_check");
    LLVMBasicBlockRef bad = codegen_create_block(codegen, "size.panic");
    LLVMBasicBlockRef good = codegen_create_block(codegen, "size.cont");
    LLVMBuildCondBr(codegen->builder, too_large, bad, good);
    codegen_set_insert_point(codegen, bad);
    LLVMValueRef message = LLVMBuildGlobalStringPtr(codegen->builder, "a size does not fit size_t", "size_msg");
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(panic), panic, &message, 1, "");
    LLVMBuildUnreachable(codegen->builder);
    codegen_set_insert_point(codegen, good);
    return LLVMBuildTrunc(codegen->builder, value, size, "size");
}

// An argument for a parameter of the declaration.
static LLVMValueRef fixed_argument(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg, const Type* param,
                                   bool is_size) {
    if (param->kind == TYPE_STRING) {
        return c_string(codegen, checker, arg);
    }
    const Type* type = NULL;
    LLVMValueRef value = load_value(codegen, checker, arg, &type);
    if (!value) {
        return NULL;
    }
    if (type->kind == TYPE_UNKNOWN) {
        return LLVMConstNull(codegen_type_to_llvm(codegen, param));
    }
    value = to_width(codegen, value, type, codegen_type_to_llvm(codegen, param));
    return is_size ? to_size(codegen, value, arg) : value;
}

// An argument of the variable part. C promotes a small value to 32 bits, and a float to a
// double. `passed` is the Goo type of the value that C gets, or NULL if it needs no
// extension.
static LLVMValueRef variadic_argument(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg,
                                      const Type** passed) {
    *passed = NULL;
    // The checker gave a constant its width. The value can still have another one.
    const Type* declared = arg->node_type;
    if (declared->kind == TYPE_STRING) {
        return c_string(codegen, checker, arg);
    }
    const Type* type = NULL;
    LLVMValueRef value = load_value(codegen, checker, arg, &type);
    if (!value) {
        return NULL;
    }
    if (declared->kind == TYPE_UNKNOWN) {
        return LLVMConstNull(LLVMPointerTypeInContext(codegen->context, 0));
    }
    if (declared->kind == TYPE_POINTER) {
        return value;
    }
    if (c_abi_is_float(declared)) {
        LLVMTypeRef wide = LLVMDoubleTypeInContext(codegen->context);
        return can_pass(codegen, declared, arg->pos) ? LLVMBuildFPCast(codegen->builder, value, wide, "cdouble") : NULL;
    }
    // These keep their kind. Each other value is an int for C.
    const bool keeps_kind = (declared->kind == TYPE_INT64) || (declared->kind == TYPE_UINT64) ||
                            (declared->kind == TYPE_UINT32);
    const TypeKind kind = keeps_kind ? declared->kind : TYPE_INT32;
    *passed = type_checker_get_builtin(checker, kind);
    return to_width(codegen, value, type, codegen_type_to_llvm(codegen, *passed));
}

static void extend(CodeGenerator* codegen, LLVMValueRef call, LLVMAttributeIndex index, const Type* type) {
    const bool extends_words = codegen->freestanding && codegen->freestanding->extends_words;
    const char* name = c_abi_extension(type, extends_words);
    if (name) {
        const unsigned kind = LLVMGetEnumAttributeKindForName(name, strlen(name));
        LLVMAddCallSiteAttribute(call, index, LLVMCreateEnumAttribute(codegen->context, kind, 0));
    }
}

typedef struct CallArguments {
    LLVMValueRef* values;
    const Type** types;  // the Goo type of what C gets, or NULL if it needs no extension
    unsigned count;
} CallArguments;

static bool lower_arguments(CodeGenerator* codegen, TypeChecker* checker, const CallExprNode* call, const Type* type,
                            CallArguments* args) {
    const ExternDeclNode* decl = (const ExternDeclNode*)type->data.function.extern_decl;
    for (ASTNode* arg = call->args; arg; arg = arg->next) {
        const unsigned i = args->count;
        if (i < type->data.function.param_count) {
            const bool is_size = is_size_param(decl, i);
            const Type* param = type->data.function.param_types[i];
            args->values[i] = fixed_argument(codegen, checker, arg, param, is_size);
            args->types[i] = (is_size || (param->kind == TYPE_STRING)) ? NULL : param;
        } else {
            args->values[i] = variadic_argument(codegen, checker, arg, &args->types[i]);
        }
        if (!args->values[i]) {
            return false;
        }
        args->count++;
    }
    return true;
}

static ValueInfo* emit_call(CodeGenerator* codegen, const Type* type, const CallArguments* args) {
    const ExternDeclNode* decl = (const ExternDeclNode*)type->data.function.extern_decl;
    LLVMTypeRef llvm_type = function_type(codegen, type);
    LLVMValueRef function = c_function(codegen, decl, llvm_type);
    if (!function) {
        return NULL;
    }
    Type* result = type->data.function.return_type;
    const bool is_void = result->kind == TYPE_VOID;
    LLVMValueRef call = LLVMBuildCall2(codegen->builder, llvm_type, function, args->values, args->count,
                                       is_void ? "" : "ccall");
    for (unsigned i = 0; i < args->count; i++) {
        if (args->types[i]) {
            extend(codegen, call, i + 1U, args->types[i]);
        }
    }
    if (decl->size_result) {
        call = LLVMBuildZExt(codegen->builder, call, LLVMInt64TypeInContext(codegen->context), "size_result");
    } else if (!is_void) {
        extend(codegen, call, LLVMAttributeReturnIndex, result);
    } else {
        // A call with no result has no value to extend.
    }
    return value_info_new(NULL, call, result);
}

ValueInfo* codegen_generate_extern_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr) {
    const CallExprNode* call = (const CallExprNode*)expr;
    const Type* type = call->function->node_type;
    size_t count = 0;
    for (const ASTNode* arg = call->args; arg; arg = arg->next) {
        count++;
    }
    CallArguments args = {xcalloc(count + 1U, sizeof(LLVMValueRef)), xcalloc(count + 1U, sizeof(Type*)), 0};
    ValueInfo* result = NULL;
    if (lower_arguments(codegen, checker, call, type, &args)) {
        result = emit_call(codegen, type, &args);
    }
    free(args.values);
    free(args.types);
    return result;
}
