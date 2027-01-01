// Lowers the calls of the library packages that the runtime implements.
#include "codegen.h"
#include "qir_sim_limits.h"
#include "src/codegen/values.h"
#include "src/types/const_fold.h"
#include <string.h>
#include "src/codegen/call_codegen_internal.h"

#if LLVM_AVAILABLE

static ValueInfo* lower_strings_join(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                     CallExprNode* call) {
    // goo_string_t goo_strings_join(const goo_slice_t* parts, sep, sep_len)
    // Spill the []string value to a slot and pass its address — a
    // 3-field slice can't cross the C ABI by value from hand-emitted IR.
    if (!call->args || !call->args->next) {
        codegen_error(codegen, expr->pos, "strings.Join: expected ([]string, string) -> string");
        return NULL;
    }
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_strings_join");
    if (!fn) { codegen_error(codegen, expr->pos, "goo_strings_join not found in module"); return NULL; }
    ValueInfo* parts = codegen_generate_expression(codegen, checker, call->args);
    if (!parts) return NULL;
    LLVMValueRef parts_val = parts->llvm_value;
    LLVMTypeRef slice_llvm = parts->goo_type ? codegen_type_to_llvm(codegen, parts->goo_type) : NULL;
    if (!slice_llvm) { value_info_free(parts); codegen_error(codegen, expr->pos, "strings.Join: bad []string arg"); return NULL; }
    if (parts->is_lvalue) parts_val = LLVMBuildLoad2(codegen->builder, slice_llvm, parts_val, "parts_val");
    LLVMValueRef slot = codegen_create_entry_alloca(codegen, slice_llvm, "join_parts");
    LLVMBuildStore(codegen->builder, parts_val, slot);
    value_info_free(parts);
    LLVMValueRef sep_ptr = NULL;
    LLVMValueRef sep_len = NULL;
    if (!codegen_arg_as_ptr_len(codegen, checker, call->args->next, &sep_ptr, &sep_len)) {
        return NULL;
    }
    LLVMValueRef args[] = { slot, sep_ptr, sep_len };
    LLVMValueRef result = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 3, "join");
    return value_info_new(NULL, result, type_checker_get_builtin(checker, TYPE_STRING));
}

static ValueInfo* lower_testing_run(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                    CallExprNode* call) {
    // testing.Run(name string, fn func(*T)). `fn` is a Goo function
    // VALUE — the universal fat pointer {fn_ptr, env_ptr}, called as
    // fn_ptr(env, args...). Both halves are extracted and passed
    // separately, because the runtime is what performs the call:
    // handing it only fn_ptr would put the test pointer in the
    // thunk's env parameter instead of its argument.
    if (!call->args || !call->args->next) {
        codegen_error(codegen, expr->pos, "internal: testing.Run needs (name, func)");
        return NULL;
    }
    ValueInfo* nv = codegen_generate_expression(codegen, checker, call->args);
    if (!nv) return NULL;
    LLVMValueRef name_val = nv->llvm_value;
    if (nv->is_lvalue && nv->goo_type) {
        LLVMTypeRef nt = codegen_type_to_llvm(codegen, nv->goo_type);
        if (nt) name_val = LLVMBuildLoad2(codegen->builder, nt, name_val, "trun.name");
    }
    value_info_free(nv);

    ValueInfo* fv = codegen_generate_expression(codegen, checker, call->args->next);
    if (!fv) return NULL;
    LLVMValueRef fnval = fv->llvm_value;
    if (fv->is_lvalue && fv->goo_type) {
        LLVMTypeRef ft = codegen_type_to_llvm(codegen, fv->goo_type);
        if (ft) fnval = LLVMBuildLoad2(codegen->builder, ft, fnval, "trun.fnv");
    }
    value_info_free(fv);
    LLVMValueRef fn_ptr  = LLVMBuildExtractValue(codegen->builder, fnval, 0, "trun.fn");
    LLVMValueRef env_ptr = LLVMBuildExtractValue(codegen->builder, fnval, 1, "trun.env");

    LLVMContextRef tctx = codegen->context;
    LLVMTypeRef tvoid = LLVMVoidTypeInContext(tctx);
    LLVMTypeRef tptr  = LLVMPointerType(LLVMInt8TypeInContext(tctx), 0);
    LLVMTypeRef tstr  = codegen_get_basic_type(codegen, TYPE_STRING);
    LLVMTypeRef rparams[] = { tstr, tptr, tptr };
    LLVMTypeRef rty = LLVMFunctionType(tvoid, rparams, 3, 0);
    LLVMValueRef rfn = LLVMGetNamedFunction(codegen->module, "goo_testing_run");
    if (!rfn) rfn = LLVMAddFunction(codegen->module, "goo_testing_run", rty);
    LLVMValueRef rargs[] = { name_val, fn_ptr, env_ptr };
    LLVMBuildCall2(codegen->builder, rty, rfn, rargs, 3, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static bool lower_testing_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call, const SelectorExprNode* sel,
                               const char* dispatch_pkg, ValueInfo** result) {
    if (strcmp(dispatch_pkg, "testing") == 0 && strcmp(sel->selector, "Summary") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_testing_summary", TYPE_VOID, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "testing") == 0 && strcmp(sel->selector, "Run") == 0) {
        *result = lower_testing_run(codegen, checker, expr, call);
        return true;
    }
    static const struct { const char* name; const char* symbol; TypeKind result; } OF_CRASH[] = {
        { "confirm", "goo_crash_confirm", TYPE_VOID },
        { "confirmed", "goo_crash_confirmed", TYPE_INT64 },
        { "isConfirmed", "goo_crash_is_confirmed", TYPE_BOOL },
    };
    for (size_t i = 0; strcmp(dispatch_pkg, "testing/crash") == 0 && i < sizeof OF_CRASH / sizeof OF_CRASH[0]; i++) {
        if (strcmp(sel->selector, OF_CRASH[i].name) == 0) {
            *result = codegen_generate_stdlib_call(codegen, checker, expr, OF_CRASH[i].symbol, OF_CRASH[i].result, 0);
            return true;
        }
    }
    return false;
}

// The functions of os whose last result is an error (src/runtime/os_file.c).
static const struct {
    const char* name;
    const char* symbol;
    ValueInfo* (*generate)(CodeGenerator*, TypeChecker*, const ASTNode*, const char*);
} OS_ERROR_CALLS[] = {
    { "WriteFile", "goo_os_write_file", codegen_generate_error_call },
    { "Rename", "goo_os_rename", codegen_generate_error_call },
    { "fileOpen", "goo_os_file_open", codegen_generate_int_error_call },
    { "fileWrite", "goo_os_file_write_all", codegen_generate_int_error_call },
    { "fileReadAt", "goo_os_file_read_at", codegen_generate_int_error_call },
    { "fileWriteAt", "goo_os_file_write_at", codegen_generate_int_error_call },
    { "fileTruncate", "goo_os_file_truncate", codegen_generate_error_call },
    { "fileSync", "goo_os_file_sync", codegen_generate_error_call },
    { "fileClose", "goo_os_file_close", codegen_generate_error_call },
};

static bool lower_os_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                          CallExprNode* call, const SelectorExprNode* sel, const char* dispatch_pkg,
                          ValueInfo** result) {
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "Exit") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_exit", TYPE_VOID, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "Getenv") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_os_getenv", TYPE_STRING, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "os") == 0) {
        for (size_t i = 0; i < sizeof OS_ERROR_CALLS / sizeof OS_ERROR_CALLS[0]; i++) {
            if (strcmp(sel->selector, OS_ERROR_CALLS[i].name) == 0) {
                *result = OS_ERROR_CALLS[i].generate(codegen, checker, expr, OS_ERROR_CALLS[i].symbol);
                return true;
            }
        }
    }
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadByte") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_sys_read_byte", TYPE_INT32, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "FileSize") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_sys_file_size", TYPE_INT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadFile") == 0) {
        if (!call->args) {
            codegen_error(codegen, expr->pos, "os.ReadFile: expected one string argument");
            *result = NULL;
            return true;
        }
        *result = codegen_generate_string_result_call(codegen, checker, expr,
                                                    "goo_os_read_file", call->args);
        return true;
    }
    if (strcmp(dispatch_pkg, "os") == 0 && strcmp(sel->selector, "ReadLine") == 0) {
        *result = codegen_generate_string_result_call(codegen, checker, expr,
                                                    "goo_os_read_line", NULL);
        return true;
    }
    return false;
}

static bool lower_far_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                           CallExprNode* call, const SelectorExprNode* sel,
                           const char* dispatch_pkg, ValueInfo** result) {
    // M2-B1: far transport shims. Listen/Dial/RecvF64 are !T results
    // (codegen_generate_far_result_call, ReadFile-arm style single-
    // arg check); SendF64 and the two closes are plain void calls, so they reuse
    // codegen_generate_stdlib_call exactly like os.Exit above.
    if (strcmp(dispatch_pkg, "far") == 0) {
        if (strcmp(sel->selector, "Listen") == 0 || strcmp(sel->selector, "Dial") == 0) {
            if (!call->args) {
                codegen_error(codegen, expr->pos, "far.%s: expected one string argument", sel->selector);
                *result = NULL;
                return true;
            }
            const char* sym = (strcmp(sel->selector, "Listen") == 0) ? "goo_far_listen" : "goo_far_dial";
            *result = codegen_generate_far_result_call(codegen, checker, expr, sym,
                                                    FAR_RESULT_I64, call->args, 1);
            return true;
        }
        if (strcmp(sel->selector, "RecvF64") == 0) {
            if (!call->args) {
                codegen_error(codegen, expr->pos, "far.RecvF64: expected one int argument");
                *result = NULL;
                return true;
            }
            *result = codegen_generate_far_result_call(codegen, checker, expr, "goo_far_recv_f64",
                                                    FAR_RESULT_F64, call->args, 0);
            return true;
        }
        if (strcmp(sel->selector, "SendF64") == 0) {
            *result = codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_send_f64", TYPE_VOID, 0);
            return true;
        }
        if (strcmp(sel->selector, "Close") == 0) {
            *result = codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_close", TYPE_VOID, 0);
            return true;
        }
        if (strcmp(sel->selector, "CloseAfterPeer") == 0) {
            *result = codegen_generate_stdlib_call(codegen, checker, expr, "goo_far_close_after_peer", TYPE_VOID, 0);
            return true;
        }
    }
    return false;
}

// math.Float64bits and its three companions: a value and the integer with the same
// bits. Goo source cannot read the bits of a float, because it has no unsafe.Pointer.
typedef struct {
    const char* name;
    TypeKind from;
    TypeKind to;
} FloatBitsCall;

static const FloatBitsCall* codegen_find_float_bits_call(const char* name) {
    static const FloatBitsCall calls[] = {
        { "Float64bits",     TYPE_FLOAT64, TYPE_UINT64 },
        { "Float64frombits", TYPE_UINT64,  TYPE_FLOAT64 },
        { "Float32bits",     TYPE_FLOAT32, TYPE_UINT32 },
        { "Float32frombits", TYPE_UINT32,  TYPE_FLOAT32 },
    };
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        if (strcmp(name, calls[i].name) == 0) {
            return &calls[i];
        }
    }
    return NULL;
}

static ValueInfo* codegen_generate_float_bits_call(CodeGenerator* codegen, TypeChecker* checker,
                                                   const ASTNode* expr, const FloatBitsCall* bits) {
    ASTNode* arg = ((const CallExprNode*)expr)->args;
    Type* from = type_checker_get_builtin(checker, bits->from);
    Type* to = type_checker_get_builtin(checker, bits->to);
    LLVMValueRef value = NULL;
    if (!codegen_emit_fixed_call_arg(codegen, checker, arg, from,
                                     codegen_type_to_llvm(codegen, from), &value)) {
        return NULL;
    }
    value = LLVMBuildBitCast(codegen->builder, value, codegen_type_to_llvm(codegen, to), "bits");
    return value_info_new(NULL, value, to);
}

static bool lower_math_or_qsim_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                    const SelectorExprNode* sel, const char* dispatch_pkg,
                                    ValueInfo** result) {
    if (strcmp(dispatch_pkg, "math") == 0) {
        const FloatBitsCall* bits = codegen_find_float_bits_call(sel->selector);
        if (bits) {
            *result = codegen_generate_float_bits_call(codegen, checker, expr, bits);
            return true;
        }
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Sqrt") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_sqrt", TYPE_FLOAT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Sin") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_sin", TYPE_FLOAT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Cos") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_cos", TYPE_FLOAT64, 0);
        return true;
    }
    // qsim: the state-vector simulator (include/qsim.h). Scalars only.
    if (strcmp(dispatch_pkg, "qsim") == 0) {
        static const struct { const char* sel; const char* sym; TypeKind ret; } qsim_arms[] = {
            { "New",     "goo_qsim_new",     TYPE_INT64 },
            { "Free",    "goo_qsim_free",    TYPE_VOID },
            { "Gate",    "goo_qsim_gate",    TYPE_VOID },
            { "Sample",  "goo_qsim_sample",  TYPE_INT64 },
            { "Outcome", "goo_qsim_outcome", TYPE_INT64 },
            { "Count",   "goo_qsim_count",   TYPE_INT64 },
            { "Prob",    "goo_qsim_prob",    TYPE_FLOAT64 },
        };
        for (size_t qi = 0; qi < sizeof(qsim_arms) / sizeof(qsim_arms[0]); qi++) {
            if (strcmp(sel->selector, qsim_arms[qi].sel) == 0) {
                *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                                    qsim_arms[qi].sym, qsim_arms[qi].ret, 0);
                return true;
            }
        }
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Pow") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_pow", TYPE_FLOAT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Abs") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_abs", TYPE_FLOAT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Exp") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_exp", TYPE_FLOAT64, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "math") == 0 && strcmp(sel->selector, "Log") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_math_log", TYPE_FLOAT64, 0);
        return true;
    }
    return false;
}

static ValueInfo* lower_strings_split(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                      CallExprNode* call) {
    // void goo_strings_split(goo_slice_t* out, s, s_len, sep, sep_len)
    // The []string result returns through an out-pointer: a 3-field
    // slice can't cross the C ABI by value from hand-emitted IR.
    // Spill a result slot, call, then load the populated slice.
    Type* ret_type = expr->node_type;
    if (!ret_type || ret_type->kind != TYPE_SLICE || !call->args || !call->args->next) {
        codegen_error(codegen, expr->pos, "strings.Split: expected (string, string) -> []string");
        return NULL;
    }
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_strings_split");
    if (!fn) { codegen_error(codegen, expr->pos, "goo_strings_split not found in module"); return NULL; }
    LLVMValueRef s_ptr = NULL;
    LLVMValueRef s_len = NULL;
    LLVMValueRef sep_ptr = NULL;
    LLVMValueRef sep_len = NULL;
    if (!codegen_arg_as_ptr_len(codegen, checker, call->args, &s_ptr, &s_len)) {
        return NULL;
    }
    if (!codegen_arg_as_ptr_len(codegen, checker, call->args->next, &sep_ptr, &sep_len)) {
        return NULL;
    }
    LLVMTypeRef slice_llvm = codegen_type_to_llvm(codegen, ret_type);
    LLVMValueRef out = codegen_create_entry_alloca(codegen, slice_llvm, "split_out");
    LLVMValueRef args[] = { out, s_ptr, s_len, sep_ptr, sep_len };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args, 5, "");
    LLVMValueRef slice_val = LLVMBuildLoad2(codegen->builder, slice_llvm, out, "split_slice");
    return value_info_new(NULL, slice_val, ret_type);
}

static bool lower_strings_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call, const SelectorExprNode* sel,
                               const char* dispatch_pkg, ValueInfo** result) {
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Contains") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_strings_contains", TYPE_BOOL, 1);
        return true;
    }
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "ToUpper") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_strings_to_upper", TYPE_STRING, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "ToLower") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_strings_to_lower", TYPE_STRING, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "TrimSpace") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_strings_trim_space", TYPE_STRING, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Split") == 0) {
        *result = lower_strings_split(codegen, checker, expr, call);
        return true;
    }
    return false;
}

static bool lower_strconv_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               const SelectorExprNode* sel, const char* dispatch_pkg,
                               ValueInfo** result) {
    if (strcmp(dispatch_pkg, "strconv") == 0 && strcmp(sel->selector, "Itoa") == 0) {
        *result = codegen_generate_stdlib_call(codegen, checker, expr,
                                            "goo_int_to_string", TYPE_STRING, 0);
        return true;
    }
    if (strcmp(dispatch_pkg, "strconv") == 0 && strcmp(sel->selector, "Atoi") == 0) {
        *result = codegen_generate_atoi_call(codegen, checker, expr);
        return true;
    }
    return false;
}

static ValueInfo* lower_errors_new(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                   CallExprNode* call) {
    // errors.New(string) -> error. Box the message into a heap goo_error and
    // store its pointer (as i8*) in the nullable error handle.
    if (!call->args) {
        codegen_error(codegen, expr->pos, "errors.New: expected a string argument");
        return NULL;
    }
    ValueInfo* msg = codegen_generate_expression(codegen, checker, call->args);
    if (!msg) return NULL;
    LLVMValueRef msg_val = msg->llvm_value;
    if (msg->is_lvalue && msg->goo_type) {
        LLVMTypeRef mt = codegen_type_to_llvm(codegen, msg->goo_type);
        if (mt) msg_val = LLVMBuildLoad2(codegen->builder, mt, msg_val, "errnew_msg");
    }
    value_info_free(msg);

    LLVMValueRef from_str = LLVMGetNamedFunction(codegen->module, "goo_error_from_string");
    if (!from_str) { codegen_error(codegen, expr->pos, "goo_error_from_string not found in module"); return NULL; }
    LLVMTypeRef from_str_ty = LLVMGlobalGetValueType(from_str);
    LLVMValueRef args1[] = { msg_val };
    LLVMValueRef handle = LLVMBuildCall2(codegen->builder, from_str_ty, from_str, args1, 1, "errnew_box");

    Type* err_type = type_checker_error_type(checker);
    LLVMTypeRef err_llvm = codegen_type_to_llvm(codegen, err_type);
    LLVMValueRef err_val = LLVMGetUndef(err_llvm);
    err_val = LLVMBuildInsertValue(codegen->builder, err_val,
                                   codegen_nullable_flag_const(codegen, 0), 0, "en.has_value");
    err_val = LLVMBuildInsertValue(codegen->builder, err_val, handle, 1, "en.ptr");
    return value_info_new(NULL, err_val, err_type);
}

static ValueInfo* lower_errors_is(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                  CallExprNode* call) {
    // errors.Is(err, target) -> bool. An error value is
    // {i1 has_value, i8* handle}; the handle IS the identity, and a
    // nil error carries a null handle, so passing the two handles
    // to the runtime covers the nil cases without a separate test
    // here. Mirrors the Unwrap arm below.
    if (!call->args || !call->args->next) {
        codegen_error(codegen, expr->pos,
                      "errors.Is: expected (error, error) -> bool");
        return NULL;
    }
    LLVMTypeRef is_i8p = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef handles[2];
    ASTNode* ia = call->args;
    for (int k = 0; k < 2; k++, ia = ia->next) {
        // A bare `nil` argument is NOT an error-shaped value —
        // evaluating it yields nothing to extract a field from, so
        // the extract below would fault on it. Its handle is simply
        // null, which is exactly what the runtime's nil cases read.
        // The shared codegen_emit_fixed_call_arg carries the same
        // nil-literal pre-arm for the same reason.
        if (ia->type == AST_LITERAL &&
            ((LiteralNode*)ia)->literal_type == TOKEN_NIL) {
            handles[k] = LLVMConstNull(is_i8p);
            continue;
        }
        ValueInfo* iv = codegen_generate_expression(codegen, checker, ia);
        if (!iv) return NULL;
        LLVMValueRef loaded = iv->llvm_value;
        if (iv->is_lvalue && iv->goo_type) {
            LLVMTypeRef it = codegen_type_to_llvm(codegen, iv->goo_type);
            if (it) loaded = LLVMBuildLoad2(codegen->builder, it, loaded, "is_load");
        }
        value_info_free(iv);
        handles[k] = LLVMBuildExtractValue(codegen->builder, loaded, 1, "is.handle");
    }
    LLVMValueRef is_fn = LLVMGetNamedFunction(codegen->module, "goo_error_is");
    if (!is_fn) {
        codegen_error(codegen, expr->pos, "goo_error_is not found in module");
        return NULL;
    }
    LLVMValueRef raw = LLVMBuildCall2(codegen->builder,
        LLVMGlobalGetValueType(is_fn), is_fn, handles, 2, "errors.is");
    // The runtime returns int (0/1) to match the other
    // SHIM_RET_BOOL entries; Goo's bool is narrower, so truncate.
    Type* bool_type = type_checker_get_builtin(checker, TYPE_BOOL);
    LLVMTypeRef bool_llvm = codegen_type_to_llvm(codegen, bool_type);
    LLVMValueRef res = LLVMBuildTrunc(codegen->builder, raw, bool_llvm, "errors.is.b");
    return value_info_new(NULL, res, bool_type);
}

static ValueInfo* lower_errors_unwrap(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                      CallExprNode* call) {
    // errors.Unwrap(error) -> error: read goo_error.cause via the runtime
    // helper, rebuild the nullable {has_value = cause!=null, ptr = cause}.
    if (!call->args) {
        codegen_error(codegen, expr->pos, "errors.Unwrap: expected an error argument");
        return NULL;
    }
    ValueInfo* ev = codegen_generate_expression(codegen, checker, call->args);
    if (!ev) return NULL;
    LLVMValueRef err_loaded = ev->llvm_value;
    if (ev->is_lvalue && ev->goo_type) {
        LLVMTypeRef et = codegen_type_to_llvm(codegen, ev->goo_type);
        if (et) err_loaded = LLVMBuildLoad2(codegen->builder, et, err_loaded, "unwrap_load");
    }
    value_info_free(ev);

    LLVMValueRef handle2 = LLVMBuildExtractValue(codegen->builder, err_loaded, 1, "unwrap.handle");
    LLVMValueRef unwrap_fn = LLVMGetNamedFunction(codegen->module, "goo_error_unwrap");
    if (!unwrap_fn) { codegen_error(codegen, expr->pos, "goo_error_unwrap not found in module"); return NULL; }
    LLVMValueRef uargs[] = { handle2 };
    LLVMValueRef cause = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(unwrap_fn), unwrap_fn, uargs, 1, "unwrap.cause");

    LLVMTypeRef i8pt = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef uw_has_value = LLVMBuildICmp(codegen->builder, LLVMIntNE, cause, LLVMConstNull(i8pt), "unwrap.hasvalue");
    Type* uw_err_type = type_checker_error_type(checker);
    LLVMTypeRef uw_err_llvm = codegen_type_to_llvm(codegen, uw_err_type);
    LLVMValueRef uw_err_val = LLVMGetUndef(uw_err_llvm);
    uw_err_val = LLVMBuildInsertValue(codegen->builder, uw_err_val, uw_has_value, 0, "uw.has_value");
    uw_err_val = LLVMBuildInsertValue(codegen->builder, uw_err_val, cause, 1, "uw.ptr");
    return value_info_new(NULL, uw_err_val, uw_err_type);
}

static bool lower_errors_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                              CallExprNode* call, const SelectorExprNode* sel,
                              const char* dispatch_pkg, ValueInfo** result) {
    if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "New") == 0) {
        *result = lower_errors_new(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "Is") == 0) {
        *result = lower_errors_is(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(dispatch_pkg, "errors") == 0 && strcmp(sel->selector, "Unwrap") == 0) {
        *result = lower_errors_unwrap(codegen, checker, expr, call);
        return true;
    }
    return false;
}

static ValueInfo* lower_time_sleep(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                   CallExprNode* call) {
    // Duration IS int64 nanoseconds (Go parity), so the argument
    // needs only the usual lvalue-load, no conversion.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_sleep_ns");
    if (!fn) {
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
        LLVMTypeRef fn_type = LLVMFunctionType(
            LLVMVoidTypeInContext(codegen->context), params, 1, 0);
        fn = LLVMAddFunction(codegen->module, "goo_time_sleep_ns", fn_type);
    }
    if (!call->args) {
        codegen_error(codegen, expr->pos, "time.Sleep: expected a Duration argument");
        return NULL;
    }
    ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
    if (!dv) return NULL;
    LLVMValueRef d = dv->llvm_value;
    if (dv->is_lvalue && dv->goo_type) {
        LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
        if (dt) d = LLVMBuildLoad2(codegen->builder, dt, d, "sleep.d_load");
    }
    value_info_free(dv);
    LLVMValueRef sleep_args[] = { d };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, sleep_args, 1, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static ValueInfo* lower_time_after(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   CallExprNode* call) {
    // goo_time_after(i64 ns) -> goo_channel_t*. The runtime makes a
    // capacity-1 channel and spawns the timer goroutine; nothing
    // about select changes, because the result IS an ordinary
    // channel and `case <-time.After(d)` takes the ordinary receive
    // path. See goo_time_after's comment (src/runtime/time_shim.c)
    // for why this is a real channel rather than goo_select's
    // timeout_ns.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_after");
    if (!fn) {
        LLVMTypeRef params[] = { LLVMInt64TypeInContext(codegen->context) };
        LLVMTypeRef fn_type = LLVMFunctionType(
            LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0),
            params, 1, 0);
        fn = LLVMAddFunction(codegen->module, "goo_time_after", fn_type);
    }
    if (!call->args) {
        codegen_error(codegen, expr->pos, "time.After: expected a Duration argument");
        return NULL;
    }
    ValueInfo* dv = codegen_generate_expression(codegen, checker, call->args);
    if (!dv) return NULL;
    LLVMValueRef d = dv->llvm_value;
    if (dv->is_lvalue && dv->goo_type) {
        LLVMTypeRef dt = codegen_type_to_llvm(codegen, dv->goo_type);
        if (dt) d = LLVMBuildLoad2(codegen->builder, dt, d, "after.d_load");
    }
    value_info_free(dv);
    Type* chan_type = expr->node_type;
    if (!chan_type) {
        codegen_error(codegen, expr->pos,
                      "internal: time.After missing resolved channel type");
        return NULL;
    }
    LLVMValueRef after_args[] = { d };
    LLVMValueRef ch = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                     fn, after_args, 1, "time.after_ch");
    return value_info_new(NULL, ch, chan_type);
}

static ValueInfo* lower_time_now(CodeGenerator* codegen, ASTNode* expr) {
    // goo_time_unix_ns() int64 -> wrap into the single-field
    // Time struct {i64 _nanos}. expr->node_type is already the
    // checker-resolved Time struct type (the package-export
    // lookup stamped it) — reuse it rather than re-deriving,
    // mirroring os.Args's use of expr->node_type above.
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "goo_time_unix_ns");
    if (!fn) {
        LLVMTypeRef fn_type = LLVMFunctionType(
            LLVMInt64TypeInContext(codegen->context), NULL, 0, 0);
        fn = LLVMAddFunction(codegen->module, "goo_time_unix_ns", fn_type);
    }
    LLVMValueRef nanos = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                        fn, NULL, 0, "time.now_ns");
    Type* time_type = expr->node_type;
    if (!time_type) {
        codegen_error(codegen, expr->pos, "internal: time.Now missing resolved Time type");
        return NULL;
    }
    LLVMTypeRef time_llvm = codegen_type_to_llvm(codegen, time_type);
    if (!time_llvm) return NULL;
    LLVMValueRef time_val = LLVMGetUndef(time_llvm);
    time_val = LLVMBuildInsertValue(codegen->builder, time_val, nanos, 0, "time.now_val");
    return value_info_new(NULL, time_val, time_type);
}

static bool lower_time_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                            CallExprNode* call, const SelectorExprNode* sel,
                            const char* dispatch_pkg, ValueInfo** result) {
    // P4.6 (packages-C, C1): time.Sleep(Duration) / time.Now() Time —
    // plain package-level function calls (no receiver), so they
    // belong with the package calls, NOT with the method-call
    // intercept in lower_shim_type_method_call (that's for t.UnixNano()
    // only). Declare-on-first-use, same lazy pattern as every other
    // runtime call of the call lowering.
    if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "Sleep") == 0) {
        *result = lower_time_sleep(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "After") == 0) {
        *result = lower_time_after(codegen, checker, expr, call);
        return true;
    }
    if (strcmp(dispatch_pkg, "time") == 0 && strcmp(sel->selector, "Now") == 0) {
        *result = lower_time_now(codegen, expr);
        return true;
    }
    return false;
}

static ValueInfo* lower_qir_alloc(CodeGenerator* codegen, ASTNode* expr) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_allocate");
    if (!fn) {
        LLVMTypeRef fn_ty = LLVMFunctionType(ptr_ty, NULL, 0, 0);
        fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_allocate", fn_ty);
    }
    LLVMValueRef raw_q = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                        fn, NULL, 0, "qir.alloc");
    codegen->qir_num_qubits++;
    Type* q_type = expr->node_type;
    LLVMTypeRef q_llvm = q_type ? codegen_type_to_llvm(codegen, q_type) : NULL;
    if (!q_llvm) {
        return NULL;
    }
    LLVMValueRef wrapped = LLVMGetUndef(q_llvm);
    wrapped = LLVMBuildInsertValue(codegen->builder, wrapped, raw_q, 0, "qir.qubit");
    return value_info_new(NULL, wrapped, q_type);
}

static ValueInfo* lower_qir_handle_at(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                      CallExprNode* call, const SelectorExprNode* sel) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    bool is_qubit = (strcmp(sel->selector, "QubitAt") == 0);
    if (!call->args) {
        return NULL;
    }
    uint64_t const_id = 0;
    if (goo_fold_const_int_ctx(checker, call->args, &const_id)) {
        uint64_t sim_limit = is_qubit ? GOO_QIR_SIM_MAX_QUBITS
                                      : GOO_QIR_SIM_MAX_RESULTS;
        if (codegen->qir_sim_linked && const_id >= sim_limit) {
            codegen_error(codegen, call->args->pos,
                          "qir.%s(%llu) is out of range for the embedded simulator "
                          "(%llu %s); use --emit-qasm3 or --emit-qir for a larger device",
                          sel->selector, (unsigned long long)const_id,
                          (unsigned long long)sim_limit,
                          is_qubit ? "qubits" : "results");
            return NULL;
        }
        if (is_qubit) {
            if (const_id + 1U > codegen->qir_num_qubits) {
                codegen->qir_num_qubits = const_id + 1U;
            }
        } else {
            if (const_id + 1U > codegen->qir_num_results) {
                codegen->qir_num_results = const_id + 1U;
            }
        }
    }
    ValueInfo* id_vi = codegen_generate_expression(codegen, checker, call->args);
    if (!id_vi) {
        return NULL;
    }
    LLVMValueRef id_val = id_vi->llvm_value;
    if (id_vi->is_lvalue && id_vi->goo_type) {
        LLVMTypeRef it = codegen_type_to_llvm(codegen, id_vi->goo_type);
        if (it) {
            id_val = LLVMBuildLoad2(codegen->builder, it, id_val, "qir.id_load");
        }
    }
    value_info_free(id_vi);
    LLVMValueRef raw_ptr = LLVMBuildIntToPtr(codegen->builder, id_val, ptr_ty,
                                             is_qubit ? "qir.qubit_at" : "qir.result_at");
    Type* h_type = expr->node_type;
    LLVMTypeRef h_llvm = h_type ? codegen_type_to_llvm(codegen, h_type) : NULL;
    if (!h_llvm) {
        return NULL;
    }
    LLVMValueRef wrapped = LLVMGetUndef(h_llvm);
    wrapped = LLVMBuildInsertValue(codegen->builder, wrapped, raw_ptr, 0, "qir.handle");
    return value_info_new(NULL, wrapped, h_type);
}

static ValueInfo* lower_qir_free_zero(CodeGenerator* codegen, TypeChecker* checker,
                                      CallExprNode* call) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    if (!call->args) {
        return NULL;
    }
    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args);
    if (!qv) {
        return NULL;
    }
    LLVMValueRef q_loaded = qv->llvm_value;
    if (qv->is_lvalue && qv->goo_type) {
        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
        if (qt) {
            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
        }
    }
    value_info_free(qv);
    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_release");
    if (!fn) {
        LLVMTypeRef params[] = { ptr_ty };
        LLVMTypeRef fn_ty = LLVMFunctionType(void_ty, params, 1, 0);
        fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_release", fn_ty);
    }
    LLVMValueRef args1[] = { q_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args1, 1, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static ValueInfo* lower_qir_measure_reset(CodeGenerator* codegen, TypeChecker* checker,
                                          CallExprNode* call) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef i64_ty = LLVMInt64TypeInContext(codegen->context);
    LLVMTypeRef i1_ty = LLVMInt1TypeInContext(codegen->context);
    if (!call->args) {
        return NULL;
    }
    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args);
    if (!qv) {
        return NULL;
    }
    LLVMValueRef q_loaded = qv->llvm_value;
    if (qv->is_lvalue && qv->goo_type) {
        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
        if (qt) {
            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
        }
    }
    value_info_free(qv);
    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");
    uint64_t r_slot = codegen->qir_num_results++;
    LLVMValueRef r_ptr = LLVMBuildIntToPtr(
        codegen->builder, LLVMConstInt(i64_ty, r_slot, 0), ptr_ty, "qir.mreset_r");

    LLVMValueRef mz_fn = LLVMGetNamedFunction(codegen->module, "__quantum__qis__mz__body");
    if (!mz_fn) {
        LLVMTypeRef p2[] = { ptr_ty, ptr_ty };
        mz_fn = LLVMAddFunction(codegen->module, "__quantum__qis__mz__body",
                                LLVMFunctionType(void_ty, p2, 2, 0));
    }
    LLVMValueRef mz_args[] = { q_ptr, r_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(mz_fn), mz_fn, mz_args, 2, "");

    LLVMValueRef rst_fn = LLVMGetNamedFunction(codegen->module, "__quantum__qis__reset__body");
    if (!rst_fn) {
        LLVMTypeRef p1[] = { ptr_ty };
        rst_fn = LLVMAddFunction(codegen->module, "__quantum__qis__reset__body",
                                 LLVMFunctionType(void_ty, p1, 1, 0));
    }
    LLVMValueRef rst_args[] = { q_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rst_fn), rst_fn, rst_args, 1, "");

    LLVMValueRef rd_fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__read_result");
    if (!rd_fn) {
        LLVMTypeRef p1[] = { ptr_ty };
        rd_fn = LLVMAddFunction(codegen->module, "__quantum__rt__read_result",
                                LLVMFunctionType(i1_ty, p1, 1, 0));
    }
    LLVMValueRef rd_args[] = { r_ptr };
    LLVMValueRef bit = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rd_fn),
                                      rd_fn, rd_args, 1, "qir.mreset_bit");

    LLVMValueRef rel_fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__qubit_release");
    if (!rel_fn) {
        LLVMTypeRef p1[] = { ptr_ty };
        rel_fn = LLVMAddFunction(codegen->module, "__quantum__rt__qubit_release",
                                 LLVMFunctionType(void_ty, p1, 1, 0));
    }
    LLVMValueRef rel_args[] = { q_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(rel_fn), rel_fn, rel_args, 1, "");
    return value_info_new(NULL, bit, type_checker_get_builtin(checker, TYPE_BOOL));
}

static ValueInfo* lower_qir_read_result(CodeGenerator* codegen, TypeChecker* checker,
                                        CallExprNode* call) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef i1_ty = LLVMInt1TypeInContext(codegen->context);
    if (!call->args) {
        return NULL;
    }
    ValueInfo* rv = codegen_generate_expression(codegen, checker, call->args);
    if (!rv) return NULL;
    LLVMValueRef r_loaded = rv->llvm_value;
    if (rv->is_lvalue && rv->goo_type) {
        LLVMTypeRef rt = codegen_type_to_llvm(codegen, rv->goo_type);
        if (rt) {
            r_loaded = LLVMBuildLoad2(codegen->builder, rt, r_loaded, "qir.r_load");
        }
    }
    value_info_free(rv);
    LLVMValueRef r_ptr = LLVMBuildExtractValue(codegen->builder, r_loaded, 0, "qir.r_ptr");
    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, "__quantum__rt__read_result");
    if (!fn) {
        LLVMTypeRef params[] = { ptr_ty };
        LLVMTypeRef fn_ty = LLVMFunctionType(i1_ty, params, 1, 0);
        fn = LLVMAddFunction(codegen->module, "__quantum__rt__read_result", fn_ty);
    }
    LLVMValueRef args1[] = { r_ptr };
    LLVMValueRef bit = LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn),
                                      fn, args1, 1, "qir.read_res");
    return value_info_new(NULL, bit, type_checker_get_builtin(checker, TYPE_BOOL));
}

static ValueInfo* lower_qir_rotation(CodeGenerator* codegen, TypeChecker* checker,
                                     CallExprNode* call, const SelectorExprNode* sel) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    LLVMTypeRef f64_ty = LLVMDoubleTypeInContext(codegen->context);
    if (!call->args || !call->args->next) {
        return NULL;
    }
    const char* qis_sym = (strcmp(sel->selector, "Rx") == 0) ? "__quantum__qis__rx__body"
                        : (strcmp(sel->selector, "Ry") == 0) ? "__quantum__qis__ry__body"
                                                             : "__quantum__qis__rz__body";
    ValueInfo* tv = codegen_generate_expression(codegen, checker, call->args);
    if (!tv) {
        return NULL;
    }
    LLVMValueRef theta = tv->llvm_value;
    if (tv->is_lvalue && tv->goo_type) {
        LLVMTypeRef tt = codegen_type_to_llvm(codegen, tv->goo_type);
        if (tt) {
            theta = LLVMBuildLoad2(codegen->builder, tt, theta, "qir.theta_load");
        }
    }
    value_info_free(tv);

    ValueInfo* qv = codegen_generate_expression(codegen, checker, call->args->next);
    if (!qv) {
        return NULL;
    }
    LLVMValueRef q_loaded = qv->llvm_value;
    if (qv->is_lvalue && qv->goo_type) {
        LLVMTypeRef qt = codegen_type_to_llvm(codegen, qv->goo_type);
        if (qt) {
            q_loaded = LLVMBuildLoad2(codegen->builder, qt, q_loaded, "qir.q_load");
        }
    }
    value_info_free(qv);
    LLVMValueRef q_ptr = LLVMBuildExtractValue(codegen->builder, q_loaded, 0, "qir.q_ptr");

    LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, qis_sym);
    if (!fn) {
        LLVMTypeRef params[] = { f64_ty, ptr_ty };
        fn = LLVMAddFunction(codegen->module, qis_sym, LLVMFunctionType(void_ty, params, 2, 0));
    }
    LLVMValueRef args2[] = { theta, q_ptr };
    LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, args2, 2, "");
    return value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
}

static bool lower_qir_gate_call(CodeGenerator* codegen, TypeChecker* checker, CallExprNode* call,
                                const SelectorExprNode* sel, ValueInfo** result) {
    LLVMTypeRef ptr_ty = LLVMPointerType(LLVMInt8TypeInContext(codegen->context), 0);
    LLVMTypeRef void_ty = LLVMVoidTypeInContext(codegen->context);
    // Single-, two-, and three-handle QIS operations (all args are Qubit/Result structs).
    const char* qis_sym = NULL;
    unsigned arity = 0;
    if      (strcmp(sel->selector, "H") == 0)     { qis_sym = "__quantum__qis__h__body";     arity = 1; }
    else if (strcmp(sel->selector, "X") == 0)     { qis_sym = "__quantum__qis__x__body";     arity = 1; }
    else if (strcmp(sel->selector, "Y") == 0)     { qis_sym = "__quantum__qis__y__body";     arity = 1; }
    else if (strcmp(sel->selector, "Z") == 0)     { qis_sym = "__quantum__qis__z__body";     arity = 1; }
    else if (strcmp(sel->selector, "S") == 0)     { qis_sym = "__quantum__qis__s__body";     arity = 1; }
    else if (strcmp(sel->selector, "SAdj") == 0)  { qis_sym = "__quantum__qis__s__adj";      arity = 1; }
    else if (strcmp(sel->selector, "T") == 0)     { qis_sym = "__quantum__qis__t__body";     arity = 1; }
    else if (strcmp(sel->selector, "TAdj") == 0)  { qis_sym = "__quantum__qis__t__adj";      arity = 1; }
    else if (strcmp(sel->selector, "Reset") == 0) { qis_sym = "__quantum__qis__reset__body"; arity = 1; }
    else if (strcmp(sel->selector, "CX") == 0)    { qis_sym = "__quantum__qis__cnot__body";  arity = 2; }
    else if (strcmp(sel->selector, "CZ") == 0)    { qis_sym = "__quantum__qis__cz__body";    arity = 2; }
    else if (strcmp(sel->selector, "Swap") == 0)  { qis_sym = "__quantum__qis__swap__body";  arity = 2; }
    else if (strcmp(sel->selector, "Mz") == 0)    { qis_sym = "__quantum__qis__mz__body";    arity = 2; }
    else if (strcmp(sel->selector, "CCX") == 0)   { qis_sym = "__quantum__qis__ccx__body";   arity = 3; }
    else { /* not a gate selector: qis_sym stays NULL and the arity guard below skips it */ }

    if (qis_sym && arity >= 1U && arity <= 3U) {
        LLVMTypeRef param_tys[3] = { ptr_ty, ptr_ty, ptr_ty };
        LLVMValueRef arg_vals[3];
        ASTNode* cur = call->args;
        for (unsigned k = 0; k < arity; k++) {
            if (!cur) {
                *result = NULL;
                return true;
            }
            ValueInfo* vi = codegen_generate_expression(codegen, checker, cur);
            if (!vi) { *result = NULL; return true; }
            LLVMValueRef loaded = vi->llvm_value;
            if (vi->is_lvalue && vi->goo_type) {
                LLVMTypeRef lt = codegen_type_to_llvm(codegen, vi->goo_type);
                if (lt) {
                    loaded = LLVMBuildLoad2(codegen->builder, lt, loaded, "qir.arg_load");
                }
            }
            value_info_free(vi);
            arg_vals[k] = LLVMBuildExtractValue(codegen->builder, loaded, 0, "qir.arg_ptr");
            cur = cur->next;
        }
        LLVMValueRef fn = LLVMGetNamedFunction(codegen->module, qis_sym);
        if (!fn) {
            fn = LLVMAddFunction(codegen->module, qis_sym,
                                 LLVMFunctionType(void_ty, param_tys, arity, 0));
        }
        LLVMBuildCall2(codegen->builder, LLVMGlobalGetValueType(fn), fn, arg_vals, arity, "");
        *result = value_info_new(NULL, NULL, type_checker_get_builtin(checker, TYPE_VOID));
        return true;
    }
    return false;
}

static bool lower_qir_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                           CallExprNode* call, const SelectorExprNode* sel,
                           const char* dispatch_pkg, ValueInfo** result) {
    // Phase 7 M1: Quantum Intermediate Representation (QIR 1.0 Adaptive Profile)
    // package calls (`import "qir"`). `qir.Qubit` and `qir.Result` are
    // 1-field structs `{ ptr _state }`, so extracting field 0 yields
    // the LLVM 22 `ptr` (%Qubit* / %Result* in QIR 1.0) and wrapping a
    // `ptr` inserts it into field 0, identical to `time.Now()` above.
    if (strcmp(dispatch_pkg, "qir") == 0) {
        if (strcmp(sel->selector, "Alloc") == 0) {
            *result = lower_qir_alloc(codegen, expr);
            return true;
        }
        if (strcmp(sel->selector, "QubitAt") == 0 || strcmp(sel->selector, "ResultAt") == 0) {
            *result = lower_qir_handle_at(codegen, checker, expr, call, sel);
            return true;
        }
        if (strcmp(sel->selector, "FreeZero") == 0) {
            *result = lower_qir_free_zero(codegen, checker, call);
            return true;
        }
        if (strcmp(sel->selector, "MeasureReset") == 0) {
            *result = lower_qir_measure_reset(codegen, checker, call);
            return true;
        }
        if (strcmp(sel->selector, "ReadResult") == 0) {
            *result = lower_qir_read_result(codegen, checker, call);
            return true;
        }
        if (strcmp(sel->selector, "Rx") == 0 ||
            strcmp(sel->selector, "Ry") == 0 ||
            strcmp(sel->selector, "Rz") == 0) {
            *result = lower_qir_rotation(codegen, checker, call, sel);
            return true;
        }
        if (lower_qir_gate_call(codegen, checker, call, sel, result)) {
            return true;
        }
    }
    return false;
}

// Stdlib package calls. The type checker resolves these against a
// hardcoded symbol table (see stdlib_package_lookup); codegen routes
// each known call to its runtime backing. This is the deliberate
// shortcut for M7-stdlib-expansion: no multi-file compilation yet,
// so package method calls become direct runtime intrinsic emits.
bool codegen_lower_package_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                CallExprNode* call, const SelectorExprNode* sel, ValueInfo** result) {
    const char* dispatch_pkg = sel->package_path;
    // stdlib Phase 0 (Task 5): a call into a source-compiled package
    // (exports emitted as goo_pkg__<path>__<name>) routes here FIRST. If
    // no such symbol exists we fall through to the hardcoded stdlib shim
    // arms below (the per-symbol FALLBACK, left untouched).
    {
        int handled = 0;
        ValueInfo* pv = codegen_generate_pkg_selector_call(
            codegen, checker, expr, sel, &handled);
        if (handled) { *result = pv; return true; }
    }
    if (codegen_lower_fmt_call(codegen, checker, expr, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_testing_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_os_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_far_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_math_or_qsim_call(codegen, checker, expr, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_strings_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_strconv_call(codegen, checker, expr, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_errors_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (strcmp(dispatch_pkg, "strings") == 0 && strcmp(sel->selector, "Join") == 0) {
        *result = lower_strings_join(codegen, checker, expr, call);
        return true;
    }
    if (lower_time_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    if (lower_qir_call(codegen, checker, expr, call, sel, dispatch_pkg, result)) {
        return true;
    }
    return false;
}
#endif
