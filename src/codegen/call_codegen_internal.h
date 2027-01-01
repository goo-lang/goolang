// The functions that the files of the call lowering share. It is private to them.
#ifndef GOO_CALL_CODEGEN_INTERNAL_H
#define GOO_CALL_CODEGEN_INTERNAL_H

#include "codegen.h"
#include <stdbool.h>

// The value type of a `!T` that codegen_generate_far_result_call makes: !int or !float64.
typedef enum { FAR_RESULT_I64, FAR_RESULT_F64 } FarResultKind;

// math.Float64bits and its three companions: a value and the integer with the same
// bits. Goo source cannot read the bits of a float, because it has no unsafe.Pointer.
typedef struct {
    const char* name;
    TypeKind from;
    TypeKind to;
} FloatBitsCall;

// call_codegen.c

// Calls the noreturn runtime function `panic_name` when `bad` is true. Returns 1
// with the insert point on the other path, or 0 after a diagnostic.
int codegen_make_emit_panic_branch(CodeGenerator* codegen, LLVMValueRef bad, const char* panic_name,
                                   const char* bad_label, const char* ok_label, Position pos);
#if LLVM_AVAILABLE

// Gives the pointer and the length of a Goo string. `str_val` is the loaded string
// value, not its address.
void codegen_string_parts(CodeGenerator* codegen, LLVMValueRef str_val,
                          LLVMValueRef* ptr, LLVMValueRef* len);

// Evaluates the string argument `arg` and gives its pointer and length. Returns 0
// on failure, also when `arg` is not a string.
int codegen_arg_as_ptr_len(CodeGenerator* codegen, TypeChecker* checker, ASTNode* arg,
                           LLVMValueRef* ptr, LLVMValueRef* len);

// Lowers a call into a source-compiled package. `*handled` stays 0 when no package
// function has the name of `sel`. If it is 1, NULL means a failure.
ValueInfo* codegen_generate_pkg_selector_call(CodeGenerator* codegen,
                                              TypeChecker* checker,
                                              ASTNode* expr,
                                              const SelectorExprNode* sel,
                                              int* handled);
#endif

// Makes the one slice for a variadic parameter from `first_trailing` and its
// successors (NULL: none). With `has_spread`, `first_trailing` is the slice itself
// and is not copied. The caller frees the result. NULL on failure.
ValueInfo* codegen_emit_variadic_pack(CodeGenerator* codegen, TypeChecker* checker,
                                      ASTNode* first_trailing, int has_spread,
                                      Type* slice_type, Position pos);

// Evaluates one fixed argument as a value of `param_type` (may be NULL) into `*out`.
// A NULL `param_llvm` means no width conversion. Returns 0 on failure.
int codegen_emit_fixed_call_arg(CodeGenerator* codegen, TypeChecker* checker,
                                ASTNode* arg, Type* param_type,
                                LLVMTypeRef param_llvm, LLVMValueRef* out);

// The math bit-cast function with this name, or NULL.
const FloatBitsCall* codegen_find_float_bits_call(const char* name);

// Lowers the call `expr` of the function that `bits` describes. NULL on failure.
ValueInfo* codegen_generate_float_bits_call(CodeGenerator* codegen, TypeChecker* checker,
                                            const ASTNode* expr, const FloatBitsCall* bits);

// print_codegen.c
#if LLVM_AVAILABLE

// Lowers a function of fmt. `dispatch_pkg` is the package path of `sel`. Returns
// false when the call is not one. If true, `*result` is NULL after a failure.
bool codegen_lower_fmt_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                            const SelectorExprNode* sel, const char* dispatch_pkg,
                            ValueInfo** result);

// Prints the loaded value `val` with no newline. Start with `depth` 0. `stringer_ok`
// is 0 where Go cannot call String(). Returns 0 after a diagnostic.
int codegen_emit_fmt_value(CodeGenerator* codegen, TypeChecker* checker,
                            LLVMValueRef val, Type* declared, int depth, Position pos,
                            int stringer_ok);
#endif

// format_codegen.c

// These five lower the call `expr` of the fmt function. They read its arguments and
// position, not its callee. Each returns NULL on failure.

// The format must be a string literal.
ValueInfo* codegen_generate_printf_call(CodeGenerator* codegen,
                                         TypeChecker* checker,
                                         ASTNode* expr);

// The format must be a string literal. The result is a string.
ValueInfo* codegen_generate_sprintf_call(CodeGenerator* codegen,
                                          TypeChecker* checker,
                                          ASTNode* expr);

// The result is a string.
ValueInfo* codegen_generate_fmt_sprint_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

// The result is a string with a newline at the end.
ValueInfo* codegen_generate_fmt_sprintln_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

// The format must be a string literal. The result is an error.
ValueInfo* codegen_generate_errorf_call(CodeGenerator* codegen,
                                        TypeChecker* checker,
                                        ASTNode* expr);

// runtime_call_codegen.c

// Lowers strconv.Atoi. `expr->node_type` must be `!int`. NULL on failure.
ValueInfo* codegen_generate_atoi_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr);

// For a runtime function that returns an ok flag and gives a string (the value or
// the message). `expr->node_type` is `!string` or `![]byte`. `path_arg` is its one
// string argument, or NULL.
ValueInfo* codegen_generate_string_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                                ASTNode* expr, const char* runtime_symbol,
                                                ASTNode* path_arg);

// The same for a value of `kind`, with a second string for the message.
// `arg_is_string` must be true when `arg` is a string.
ValueInfo* codegen_generate_far_result_call(CodeGenerator* codegen, TypeChecker* checker,
                                             ASTNode* expr, const char* runtime_symbol,
                                             FarResultKind kind, ASTNode* arg,
                                             int arg_is_string);
#if LLVM_AVAILABLE

// For a runtime function that returns NULL or an error. The result is an `error`.
ValueInfo* codegen_generate_error_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                       const char* runtime_symbol);

// For a runtime function that returns a number and gives the error through its last
// parameter. `expr->node_type` is the type of the two results.
ValueInfo* codegen_generate_int_error_call(CodeGenerator* codegen, TypeChecker* checker, const ASTNode* expr,
                                           const char* runtime_symbol);
#endif

// Calls `runtime_symbol` with the arguments of `expr`. `return_kind` is the Goo type
// of the result. Pass 0 for `unused_extra`. NULL on failure.
ValueInfo* codegen_generate_stdlib_call(CodeGenerator* codegen, TypeChecker* checker,
                                        ASTNode* expr, const char* runtime_symbol,
                                        TypeKind return_kind, int unused_extra);

// library_call_codegen.c
#if LLVM_AVAILABLE

// Lowers a call with a package path. Returns false when no package claims it. If
// true, `*result` is NULL after a failure.
bool codegen_lower_package_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                CallExprNode* call, const SelectorExprNode* sel, ValueInfo** result);
#endif

// builtin_call_codegen.c
#if LLVM_AVAILABLE

// The callee must be an identifier. Returns false when the call is not a builtin or
// a conversion. If true, `*result` is NULL after a failure.
bool codegen_lower_identifier_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                                   CallExprNode* call, ValueInfo** result);
#endif

// method_call_codegen.c
#if LLVM_AVAILABLE

// The callee must be a selector. Returns false when it names no method. If true,
// `*result` is NULL after a failure.
bool codegen_lower_method_call(CodeGenerator* codegen, TypeChecker* checker, ASTNode* expr,
                               CallExprNode* call, ValueInfo** result);
#endif

#endif
