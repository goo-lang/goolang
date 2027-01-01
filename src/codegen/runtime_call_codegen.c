// Calls a function of the runtime and makes the result type of the program from its result.
#include "codegen.h"
#include "goo_assert.h"
#include "src/codegen/error_unions.h"
#include "src/codegen/values.h"
#include "xalloc.h"
#include <stdlib.h>
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

// strconv.Atoi(string) -> !int
// Calls the runtime goo_string_to_int(goo_string_t s, int64_t* out) -> int.
// On success (ok!=0) wraps *out as a !int success union; on failure wraps
// "strconv.Atoi: invalid syntax" as the error string.
ValueInfo* codegen_generate_atoi_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for strconv.Atoi");
    return NULL;
#else
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    CallExprNode* call = (CallExprNode*)expr;
    if (!call->args) {
        codegen_error(codegen, expr->pos, "strconv.Atoi: expected one string argument");
        return NULL;
    }

    // The !int result type is in expr->node_type (set by type_check_call_expr).
    Type* result_type = expr->node_type;
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "strconv.Atoi: no !int type context");
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    // Locate the pre-declared runtime function.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_string_to_int");
    if (!fn) {
        codegen_error(codegen, expr->pos, "goo_string_to_int not found in module");
        return NULL;
    }

    // Evaluate the string argument; load through lvalue if needed.
    ValueInfo* str_vi = codegen_generate_expression(codegen, checker, call->args);
    if (!str_vi) return NULL;
    LLVMValueRef str_val = str_vi->llvm_value;
    if (str_vi->is_lvalue && str_vi->goo_type) {
        LLVMTypeRef st = codegen_type_to_llvm(codegen, str_vi->goo_type);
        if (st) str_val = LLVMBuildLoad2(codegen->builder, st, str_val, "atoi_str");
    }
    value_info_free(str_vi);

    // alloca i64 out — receives the parsed value on success.
    LLVMTypeRef i64_type = LLVMInt64TypeInContext(codegen->context);
    LLVMValueRef out_ptr = codegen_create_entry_alloca(codegen, i64_type, "atoi_out");

    // ok = goo_string_to_int(str_val, out_ptr)
    LLVMValueRef call_args[] = { str_val, out_ptr };
    LLVMValueRef ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                     fn, call_args, 2, "atoi_ok");

    // Branch on ok != 0.
    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "atoi_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "atoi.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "atoi.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "atoi.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    // Success block: load *out, wrap in !int success union.
    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef int_val = LLVMBuildLoad2(codegen->builder, i64_type, out_ptr, "atoi_val");
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, int_val);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    // Error block: build a goo_string_t from the literal message and wrap in !int error union.
    codegen_set_insert_point(codegen, error_block);
    const char* err_msg = "strconv.Atoi: invalid syntax";
    LLVMValueRef msg_ptr = LLVMBuildGlobalStringPtr(codegen->builder, err_msg, "atoi_err_ptr");
    LLVMTypeRef str_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef msg_val = LLVMGetUndef(str_llvm);
    msg_val = LLVMBuildInsertValue(codegen->builder, msg_val, msg_ptr, 0, "atoi_err_data");
    LLVMValueRef msg_len = LLVMConstInt(i64_type,
                                        (unsigned long long)strlen(err_msg), 0);
    msg_val = LLVMBuildInsertValue(codegen->builder, msg_val, msg_len, 1, "atoi_err_len");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, msg_val);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    // Merge block: PHI the two !int union values.
    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "atoi_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}

// os.ReadFile(string) -> ![]byte / os.ReadLine() -> !string (P4.8).
// Both runtime functions (goo_os_read_file, goo_os_read_line) share the
// SAME ok-flag + goo_string_t* out-param shape as goo_string_to_int above
// (see codegen_generate_atoi_call) — an i32 ok return plus one out-param
// that the callee fills with EITHER the success value OR the error message,
// so both branches below load the same out_ptr rather than needing two
// separate value sources (Atoi's error branch instead builds a compile-time
// literal, since strconv's error text never depends on runtime state; P4.8's
// errors do — "os.ReadFile <path>: <strerror>" — so the message has to come
// from the runtime call itself). Shared between the two P4.8 call sites
// (rather than one bespoke function per site, Atoi-style) because they are
// otherwise IDENTICAL beyond the runtime symbol name and the presence of a
// path argument; path_arg is NULL for ReadLine (no arguments), non-NULL for
// ReadFile's single string argument.
ValueInfo* codegen_generate_string_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                ASTNode* expr, const char* runtime_symbol,
                                                ASTNode* path_arg) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for %s", runtime_symbol);
    return NULL;
#else
    if (!codegen || !checker || !expr) return NULL;

    // The !string or ![]byte result type is in expr->node_type (set by
    // shim_signature_lookup via SHIM_RET_STRING_RESULT / SHIM_RET_BYTES_RESULT).
    Type* result_type = expr->node_type;
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "%s: no error-union type context", runtime_symbol);
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!fn) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    // alloca goo_string_t out — receives EITHER the success value or the
    // error message, decided by the ok flag below.
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef out_ptr = codegen_create_entry_alloca(codegen, string_llvm, "str_result_out");

    LLVMValueRef ok;
    if (path_arg) {
        LLVMValueRef path_ptr = NULL;
        LLVMValueRef path_len = NULL;
        if (!codegen_arg_as_ptr_len(codegen, checker, path_arg, &path_ptr, &path_len)) {
            return NULL;
        }
        LLVMValueRef call_args[] = { path_ptr, path_len, out_ptr };
        ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, call_args, 3, "str_result_ok");
    } else {
        LLVMValueRef call_args[] = { out_ptr };
        ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, call_args, 1, "str_result_ok");
    }

    // Branch on ok != 0.
    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "str_result_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "str_result.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "str_result.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "str_result.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    // Success block: load *out (the success content), wrap in the success union.
    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef success_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_ptr, "str_result_val");
    Type* value_type = result_type->data.error_union.value_type;
    LLVMValueRef success_val = success_str;
    if (value_type && value_type->kind == TYPE_SLICE) {
        // os.ReadFile's ![]byte: the runtime read the file into a fresh
        // goo_alloc block that nothing else holds, which is exactly a slice's
        // backing array, so the slice takes the buffer over as {data, len,
        // cap=len}. No copy, and no second owner.
        // The slice adopts a byte buffer, so only []byte may take this arm.
        GOO_ASSERT((value_type->data.slice.element_type != NULL) &&
                   (value_type->data.slice.element_type->kind == TYPE_UINT8));
        LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, value_type);
        if (!slice_llvm) {
            codegen_error(codegen, expr->pos, "%s: cannot lower the []byte result type",
                          runtime_symbol);
            return NULL;
        }
        LLVMValueRef data = LLVMBuildExtractValue(codegen->builder, success_str, 0, "bytes_result_data");
        LLVMValueRef len = LLVMBuildExtractValue(codegen->builder, success_str, 1, "bytes_result_len");
        success_val = LLVMGetUndef(slice_llvm);
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, data, 0, "bytes_result_sl_data");
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, len, 1, "bytes_result_sl_len");
        success_val = LLVMBuildInsertValue(codegen->builder, success_val, len, 2, "bytes_result_sl_cap");
    }
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, success_val);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    // Error block: load *out (the error message the SAME runtime call wrote
    // on the ok=0 path), wrap in !string error union.
    codegen_set_insert_point(codegen, error_block);
    LLVMValueRef error_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_ptr, "str_result_err");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, error_str);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    // Merge block: PHI the two !string union values.
    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "str_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}

// far.Listen/Dial (!int) and far.RecvF64 (!float64), M2-B1. Same ok-flag
// shape as codegen_generate_string_result_call above, but with TWO
// out-params (typed value slot + goo_string_t error slot) because the
// success type is not a string: ok=1 -> load *out_val, wrap success;
// ok=0 -> load *out_err, wrap error. `arg` is the single ASTNode* argument
// (the caller passes call->args directly, ReadFile-arm style); arg_is_string
// selects codegen_arg_as_ptr_len (Listen/Dial's url) vs a plain
// codegen_generate_expression + lvalue-load (RecvF64's int handle).
ValueInfo* codegen_generate_far_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* expr, const char* runtime_symbol,
                                             FarResultKind kind, ASTNode* arg,
                                             int arg_is_string) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available for %s", runtime_symbol);
    return NULL;
#else
    if (!codegen || !checker || !expr) return NULL;

    Type* result_type = expr->node_type; // !int64 or !float64 via shim table
    if (!result_type || !type_is_error_union(result_type)) {
        codegen_error(codegen, expr->pos, "%s: no error-union type context", runtime_symbol);
        return NULL;
    }
    LLVMTypeRef union_llvm = codegen_type_to_llvm(codegen, result_type);
    if (!union_llvm) return NULL;

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!fn) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    LLVMTypeRef val_llvm = (kind == FAR_RESULT_I64)
        ? LLVMInt64TypeInContext(codegen->context)
        : LLVMDoubleTypeInContext(codegen->context);
    LLVMTypeRef string_llvm = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMValueRef out_val_ptr = codegen_create_entry_alloca(codegen, val_llvm, "far_result_val_out");
    LLVMValueRef out_err_ptr = codegen_create_entry_alloca(codegen, string_llvm, "far_result_err_out");

    LLVMValueRef first;
    LLVMValueRef first_len = NULL;  // the url length, for a string argument only
    if (arg_is_string) {
        if (!codegen_arg_as_ptr_len(codegen, checker, arg, &first, &first_len)) {
            return NULL;
        }
    } else {
        ValueInfo* vi = codegen_generate_expression(codegen, checker, arg);
        if (!vi) {
            return NULL;
        }
        first = vi->llvm_value;
        if (vi->is_lvalue && vi->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, vi->goo_type);
            if (at) first = LLVMBuildLoad2(codegen->builder, at, first, "far_arg_val");
        }
        value_info_free(vi);
    }
    LLVMValueRef call_args[4] = { first, NULL, NULL, NULL };
    unsigned call_argc = 0;
    if (first_len) {
        call_args[1] = first_len;
        call_args[2] = out_val_ptr;
        call_args[3] = out_err_ptr;
        call_argc = 4;
    } else {
        call_args[1] = out_val_ptr;
        call_args[2] = out_err_ptr;
        call_argc = 3;
    }
    LLVMValueRef ok = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn,
                                     call_args, call_argc, "far_result_ok");

    LLVMValueRef zero_i32 = LLVMConstInt(LLVMInt32TypeInContext(codegen->context), 0, 0);
    LLVMValueRef cond = LLVMBuildICmp(codegen->builder, LLVMIntNE, ok, zero_i32, "far_result_cond");

    LLVMBasicBlockRef success_block = codegen_create_block(codegen, "far_result.success");
    LLVMBasicBlockRef error_block   = codegen_create_block(codegen, "far_result.error");
    LLVMBasicBlockRef merge_block   = codegen_create_block(codegen, "far_result.merge");
    LLVMBuildCondBr(codegen->builder, cond, success_block, error_block);

    codegen_set_insert_point(codegen, success_block);
    LLVMValueRef success_val = LLVMBuildLoad2(codegen->builder, val_llvm, out_val_ptr, "far_result_v");
    LLVMValueRef succ = codegen_create_error_union_success(codegen, union_llvm, success_val);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef success_exit = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, error_block);
    LLVMValueRef error_str = LLVMBuildLoad2(codegen->builder, string_llvm, out_err_ptr, "far_result_e");
    LLVMValueRef errv = codegen_create_error_union_error(codegen, union_llvm, error_str);
    LLVMBuildBr(codegen->builder, merge_block);
    LLVMBasicBlockRef error_exit = LLVMGetInsertBlock(codegen->builder);

    codegen_set_insert_point(codegen, merge_block);
    LLVMValueRef phi = LLVMBuildPhi(codegen->builder, union_llvm, "far_result");
    LLVMAddIncoming(phi, &succ, &success_exit, 1);
    LLVMAddIncoming(phi, &errv, &error_exit, 1);

    return value_info_new(NULL, phi, result_type);
#endif
}
#if LLVM_AVAILABLE

// Built-in function implementations
// Calls a function of the runtime library with the arguments of `expr`, and then with
// `last` if it is not NULL. A string becomes two values, its pointer and its length. A
// slice becomes the address of a copy, because a struct of 24 bytes does not cross the C
// ABI by value from hand-emitted IR.
static LLVMValueRef emit_runtime_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                      const char* runtime_symbol, LLVMValueRef last) {
    // Every arm names its runtime function with a literal; LLVM would read a
    // NULL name as a C string.
    GOO_ASSERT(runtime_symbol != NULL);

    const CallExprNode* call = (const CallExprNode*)expr;
    LLVMValueRef func = LLVMGetNamedFunction(codegen->module, runtime_symbol);
    if (!func) {
        codegen_error(codegen, expr->pos, "%s not found in module", runtime_symbol);
        return NULL;
    }

    // Count + materialise args. A string argument takes TWO runtime
    // parameters, (pointer, length): the runtime must not find its end with
    // strlen, because a substring has no NUL byte after it (issue #529).
    size_t arg_count = 0;
    for (ASTNode* a = call->args; a; a = a->next) arg_count++;

    // Declared param types drive int→double coercion below: stdlib args
    // are unchecked by the type checker (type_function(NULL, 0, ret)),
    // so `math.Pow(2, 10)` would otherwise emit verifier-invalid IR.
    LLVMTypeRef fn_type = LLVMGlobalGetValueType(func);
    unsigned param_count = LLVMCountParamTypes(fn_type);
    LLVMTypeRef param_types[8] = {0};
    if (param_count > 8) param_count = 8;
    if (param_count) LLVMGetParamTypes(fn_type, param_types);

    // A string argument adds one value, and `last` is one more.
    LLVMValueRef* args = xmalloc(sizeof(LLVMValueRef) * ((arg_count * 2U) + 1U));
    size_t argc = 0;
    ASTNode* a = call->args;
    const Type* callee = call->function->node_type;
    for (size_t i = 0; i < arg_count; i++, a = a->next) {
        Type* param = (callee && (callee->kind == TYPE_FUNCTION) && (i < callee->data.function.param_count))
                          ? callee->data.function.param_types[i]
                          : NULL;
        if (param && (param->kind == TYPE_SLICE)) {
            LLVMValueRef slice = NULL;
            if (!codegen_emit_fixed_call_arg(codegen, checker, a, param, NULL, &slice)) {
                free(args);
                return NULL;
            }
            args[argc] = codegen_create_entry_alloca(codegen, LLVMTypeOf(slice), "slice_arg");
            LLVMBuildStore(codegen->builder, slice, args[argc]);
            argc++;
            continue;
        }
        ValueInfo* v = codegen_generate_expression(codegen, checker, a);
        if (!v) {
            free(args);
            codegen_error(codegen, expr->pos, "Failed to generate arg %zu for %s", i, runtime_symbol);
            return NULL;
        }
        // Selector/index args arrive as lvalues (field address) — load
        // the value before use, same as the Println arg loop does.
        if (v->is_lvalue && v->goo_type) {
            LLVMTypeRef at = codegen_type_to_llvm(codegen, v->goo_type);
            if (at) {
                v->llvm_value = LLVMBuildLoad2(codegen->builder, at, v->llvm_value, "argval");
                v->is_lvalue = 0;
            }
        }
        LLVMValueRef val = v->llvm_value;
        if (v->goo_type && v->goo_type->kind == TYPE_STRING) {
            LLVMValueRef str_len = NULL;
            codegen_string_parts(codegen, val, &val, &str_len);
            args[argc++] = val;
            args[argc++] = str_len;
            value_info_free(v);
            continue;
        }
        const size_t pi = argc;  // the runtime parameter this value fills
        if (pi < param_count &&
            LLVMGetTypeKind(param_types[pi]) == LLVMDoubleTypeKind &&
            LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMIntegerTypeKind) {
            val = LLVMBuildSIToFP(codegen->builder, val, param_types[pi], "sitofp");
        }
        // Coerce an integer arg to the runtime param's width. Untyped literals
        // default to i64, so a literal must narrow to a runtime fn's i32 param
        // (and a narrow value widens with the arg's signedness).
        else if (pi < param_count &&
                 LLVMGetTypeKind(param_types[pi]) == LLVMIntegerTypeKind &&
                 LLVMGetTypeKind(LLVMTypeOf(val)) == LLVMIntegerTypeKind) {
            unsigned pw = LLVMGetIntTypeWidth(param_types[pi]);
            unsigned vw = LLVMGetIntTypeWidth(LLVMTypeOf(val));
            if (vw > pw) {
                val = LLVMBuildTrunc(codegen->builder, val, param_types[pi], "arg_trunc");
            } else if (vw < pw) {
                val = (v->goo_type && !type_is_signed(v->goo_type))
                    ? LLVMBuildZExt(codegen->builder, val, param_types[pi], "arg_zext")
                    : LLVMBuildSExt(codegen->builder, val, param_types[pi], "arg_sext");
            }
        }
        args[argc++] = val;
        value_info_free(v);
    }

    if (last) {
        args[argc++] = last;
    }
    const bool is_void = LLVMGetTypeKind(LLVMGetReturnType(fn_type)) == LLVMVoidTypeKind;
    LLVMValueRef result = LLVMBuildCall2(codegen->builder, fn_type, func, args, (unsigned)argc,
                                         is_void ? "" : "stdlib_ret");
    free(args);
    return result;
}

// A goo_error_t* of the runtime as a value of type `error`. NULL is nil.
static LLVMValueRef error_of_runtime(CodeGenerator* codegen, TypeChecker* checker, LLVMValueRef error) {
    LLVMTypeRef type = codegen_type_to_llvm(codegen, type_checker_error_type(checker));
    LLVMValueRef has_value = LLVMBuildIsNotNull(codegen->builder, error, "err.has_value");
    LLVMValueRef value = LLVMBuildInsertValue(codegen->builder, LLVMGetUndef(type), has_value, 0, "err.flag");
    return LLVMBuildInsertValue(codegen->builder, value, error, 1, "err");
}

// A function of the runtime library that gives an error: NULL, or one for the caller.
ValueInfo* codegen_generate_error_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                       const char* runtime_symbol) {
    LLVMValueRef error = emit_runtime_call(codegen, checker, expr, runtime_symbol, NULL);
    return error ? value_info_new(NULL, error_of_runtime(codegen, checker, error), type_checker_error_type(checker))
                 : NULL;
}

// A function of the runtime library with the results (int, error). C gives the error
// through its last parameter.
ValueInfo* codegen_generate_int_error_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                           const char* runtime_symbol) {
    LLVMTypeRef pointer = LLVMPointerTypeInContext(codegen->context, 0);
    LLVMValueRef slot = codegen_create_entry_alloca(codegen, pointer, "err_slot");
    LLVMValueRef number = emit_runtime_call(codegen, checker, expr, runtime_symbol, slot);
    if (!number) {
        return NULL;
    }
    LLVMValueRef error = LLVMBuildLoad2(codegen->builder, pointer, slot, "err_ptr");
    LLVMTypeRef results = codegen_type_to_llvm(codegen, expr->node_type);
    LLVMValueRef value = LLVMBuildInsertValue(codegen->builder, LLVMGetUndef(results), number, 0, "res.n");
    value = LLVMBuildInsertValue(codegen->builder, value, error_of_runtime(codegen, checker, error), 1, "res.err");
    return value_info_new(NULL, value, expr->node_type);
}
#endif

// codegen_generate_stdlib_call lowers a stdlib package call (e.g.
// os.Exit, math.Sqrt) to a direct LLVM call against a pre-declared
// runtime function. unused_extra exists so future stub flags fit
// into the signature without a refactor; pass 0 for now.
//
// Behaviour notes:
//   - The return-type kind drives the LLVM result. Callers that want a
//     non-primitive return (e.g. a string-builder) need their own path.
ValueInfo* codegen_generate_stdlib_call(CodeGenerator* codegen, TypeChecker* checker,
                                        ASTNode* expr, const char* runtime_symbol,
                                        TypeKind return_kind, int unused_extra) {
#if !LLVM_AVAILABLE
    codegen_error(codegen, expr->pos, "LLVM support not available");
    return NULL;
#else
    (void)unused_extra;
    if (!codegen || !checker || !expr || expr->type != AST_CALL_EXPR) return NULL;
    LLVMValueRef result = emit_runtime_call(codegen, checker, expr, runtime_symbol, NULL);
    if (!result) return NULL;

    // Bool-returning shims (e.g. goo_strings_contains) return an i32 0/1 from
    // the C runtime, but TYPE_BOOL is i1 — so the raw result can't drive a
    // branch (`if strings.Contains(...)` emitted `br i32`). Coerce to i1.
    if (return_kind == TYPE_BOOL &&
        LLVMGetTypeKind(LLVMTypeOf(result)) == LLVMIntegerTypeKind &&
        LLVMGetIntTypeWidth(LLVMTypeOf(result)) != 1) {
        LLVMValueRef zero = LLVMConstInt(LLVMTypeOf(result), 0, 0);
        result = LLVMBuildICmp(codegen->builder, LLVMIntNE, result, zero, "shim_bool_i1");
    }

    // Non-builtin returns (e.g. []string from strings.Split) can't be
    // expressed as a TypeKind — carry the type checker's resolved call
    // type instead. Builtin returns keep the explicit kind so codegen
    // doesn't depend on the checker having run a specific path.
    Type* ret_type = (return_kind == TYPE_SLICE && expr->node_type)
        ? expr->node_type
        : type_checker_get_builtin(checker, return_kind);
    return value_info_new(NULL, result, ret_type);
#endif
}
