// A call of a C function. extern_decl.c declares the function. A small value gets the extension
// that the C side trusts.
#include "extern_codegen.h"

#include "c_abi.h"
#include "freestanding.h"
#include "src/codegen/extern_decl.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include "xalloc.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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
    LLVMTypeRef size = extern_decl_size_type(codegen);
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
        return extern_decl_can_pass(codegen, declared, arg->pos)
                   ? LLVMBuildFPCast(codegen->builder, value, wide, "cdouble")
                   : NULL;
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
            const bool is_size = extern_decl_is_size_param(decl, i);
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
    LLVMTypeRef llvm_type = extern_decl_type(codegen, type);
    LLVMValueRef function = extern_decl_function(codegen, decl, llvm_type);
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
