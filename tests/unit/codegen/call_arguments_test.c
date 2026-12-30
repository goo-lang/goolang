// What a call does with an argument: the questions about the call, then the value of T(x), then
// the value that a parameter gets.

#include "ast.h"
#include "codegen.h"
#include "types.h"
#include "checked_program.h"
#include "goo_check.h"
#include "src/codegen/call_arguments.h"
#include "src/codegen/generator.h"
#include "src/codegen/values.h"
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <stdio.h>

typedef struct {
    const char* decls;
    const char* call;
    bool conversion;
    bool boxes;
    const char* reason;
} CallRow;

static const CallRow calls[] = {
    {"", "g(1)", false, false, "a function"},
    {"", "int8(1)", true, false, "a numeric type"},
    {"", "string(65)", true, false, "string is a type too"},
    {"type T int\n", "T(1)", true, false, "a type of the program"},
    {"func int8(x int) int { return x }\n", "int8(1)", false, false,
     "a function with the name of a type"},
    {"", "println(1)", false, true, "println"},
    {"", "print(1)", false, true, "print"},
    {"type P struct { n int }\nfunc (p P) print(x int) {}\n", "P{1}.print(1)", false, false,
     "a method with the name of a builtin"},
};

static void check_names(int row) {
    static const char* const numeric[] = {"int",    "int8",   "int16",  "int32", "int64",
                                          "uint",   "uint8",  "uint16", "uint32", "uint64",
                                          "byte",   "rune",   "float32", "float64"};
    static const char* const other[] = {"string", "bool", "int128", "T", ""};
    goo_check_row(row, "the names of the numeric types");
    for (size_t i = 0; i < sizeof(numeric) / sizeof(numeric[0]); i++) {
        goo_check(codegen_is_numeric_type_name(numeric[i]), numeric[i]);
    }
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        goo_check(!codegen_is_numeric_type_name(other[i]), other[i]);
    }
}

static void check_calls(void) {
    for (size_t i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        const CallRow* row = &calls[i];
        goo_check_row((int)i + 1, row->reason);
        char src[256];
        (void)snprintf(src, sizeof(src), "package main\nfunc g(x int) {}\n%sfunc f() {\n    %s\n}\n",
                       row->decls, row->call);
        TypeChecker* checker = checked_program_open(src);
        const CallExprNode* call = checker ? checked_program_last_call() : NULL;
        goo_check(call != NULL, "the program compiles");
        if (call) {
            goo_check(codegen_call_is_conversion(checker, call) == row->conversion, "conversion");
            goo_check(codegen_call_boxes_args(call) == row->boxes, "boxes its arguments");
        }
        checked_program_close(checker);
    }
}

// x.print(1), where x is a package or a value of a type in a package.
static void check_packages(int row) {
    goo_check_row(row, "a function of fmt and a method of testing.T box their arguments");
    TypeChecker* checker = checked_program_open(
        "package main\ntype P struct { n int }\nfunc (p P) print(x int) {}\n"
        "func f() { p := P{1}; p.print(1) }\n");
    const CallExprNode* call = checker ? checked_program_last_call() : NULL;
    goo_check(call != NULL, "the program compiles");
    if (call) {
        SelectorExprNode* callee = (SelectorExprNode*)call->function;
        callee->package_path = "fmt";
        goo_check(codegen_call_boxes_args(call), "fmt");
        callee->package_path = "strings";
        goo_check(!codegen_call_boxes_args(call), "a function of another package");
        callee->package_path = NULL;
        char testing[] = "testing";
        char other[] = "strings";
        Package package = {.import_path = testing, .name = testing};
        Type* receiver = callee->expr->node_type;
        Package* owner = receiver->owner_package;
        receiver->owner_package = &package;
        goo_check(codegen_call_boxes_args(call), "a method of a type in testing");
        package.import_path = other;
        goo_check(!codegen_call_boxes_args(call), "a method of a type in another package");
        receiver->owner_package = owner;
    }
    checked_program_close(checker);
}

typedef struct {
    TypeKind from;
    TypeKind to;
    double value;
    double expected;
    const char* reason;
} NumberRow;

static const NumberRow numbers[] = {
    {TYPE_UINT8, TYPE_INT64, 200, 200, "int64(uint8(200)) is not -56"},
    {TYPE_INT8, TYPE_INT64, -56, -56, "int64(int8(-56))"},
    {TYPE_INT64, TYPE_UINT8, 300, 44, "uint8(x) for x = 300 keeps the low byte"},
    {TYPE_INT8, TYPE_FLOAT64, -1, -1, "float64(int8(-1))"},
    {TYPE_UINT8, TYPE_FLOAT64, 200, 200, "float64(uint8(200))"},
    {TYPE_FLOAT64, TYPE_INT64, -3.7, -3, "int64(x) for x = -3.7 goes to zero"},
    {TYPE_FLOAT64, TYPE_UINT32, 3e9, 3e9, "uint32(x) for x = 3e9, which does not fit an int32"},
    {TYPE_FLOAT32, TYPE_FLOAT64, 1.5, 1.5, "float64(float32(1.5))"},
    {TYPE_FLOAT64, TYPE_FLOAT32, 0.1, (double)0.1f, "float32(0.1) loses bits"},
};

static bool is_float(TypeKind kind) { return kind == TYPE_FLOAT32 || kind == TYPE_FLOAT64; }

// LLVM folds a constant also through a cast that is not legal. So convert a parameter too, and ask
// LLVM about the function.
static bool is_legal(CodeGenerator* cg, const Type* from, const Type* to) {
    LLVMTypeRef param[] = {codegen_type_to_llvm(cg, from)};
    LLVMTypeRef to_l = codegen_type_to_llvm(cg, to);
    LLVMValueRef fn = LLVMAddFunction(cg->module, "convert", LLVMFunctionType(to_l, param, 1, 0));
    LLVMPositionBuilderAtEnd(cg->builder, LLVMAppendBasicBlockInContext(cg->context, fn, "entry"));
    LLVMBuildRet(cg->builder, codegen_numeric_convert(cg, LLVMGetParam(fn, 0), from, to, to_l));
    return !LLVMVerifyFunction(fn, LLVMReturnStatusAction);
}

// Each argument is a constant, so LLVM gives a constant back.
static void check_numbers(CodeGenerator* cg, TypeChecker* checker, int first) {
    for (size_t i = 0; i < sizeof(numbers) / sizeof(numbers[0]); i++) {
        const NumberRow* row = &numbers[i];
        goo_check_row(first + (int)i, row->reason);
        Type* from = type_checker_get_builtin(checker, row->from);
        Type* to = type_checker_get_builtin(checker, row->to);
        LLVMTypeRef from_l = codegen_type_to_llvm(cg, from);
        LLVMTypeRef to_l = codegen_type_to_llvm(cg, to);
        LLVMValueRef value = is_float(row->from)
                                 ? LLVMConstReal(from_l, row->value)
                                 : LLVMConstInt(from_l, (unsigned long long)(long long)row->value, 1);
        LLVMValueRef result = codegen_numeric_convert(cg, value, from, to, to_l);
        goo_check(LLVMTypeOf(result) == to_l, "the type");
        LLVMBool lossy = 0;
        const double got = is_float(row->to)     ? LLVMConstRealGetDouble(result, &lossy)
                           : type_is_signed(to) ? (double)LLVMConstIntGetSExtValue(result)
                                                 : (double)LLVMConstIntGetZExtValue(result);
        goo_check(got == row->expected, "the value");
        goo_check(is_legal(cg, from, to), "a legal cast");
    }
}

// Parameter `param` of the function `f`.
static Type* param_type(size_t param) {
    const CallExprNode* call = checked_program_last_call();
    return call->function->node_type->data.function.param_types[param];
}

// A variable of type `type`, with its address as the value.
static ValueInfo* variable(CodeGenerator* cg, Type* type) {
    LLVMValueRef slot = LLVMBuildAlloca(cg->builder, codegen_type_to_llvm(cg, type), "x");
    ValueInfo* info = value_info_new("x", slot, type);
    info->is_lvalue = 1;
    return info;
}

// The only use of `slot` is a load.
static bool is_loaded(LLVMValueRef slot) {
    LLVMUseRef use = LLVMGetFirstUse(slot);
    return use && !LLVMGetNextUse(use) && LLVMIsALoadInst(LLVMGetUser(use));
}

static void check_parameters(int first) {
    TypeChecker* checker = checked_program_open(
        "package main\nfunc g(p ?int, i any, n int) {}\nfunc f() { g(1, 2, 3) }\n");
    goo_check_row(first, "the fixture compiles");
    goo_check(checker != NULL, "checked_program_open");
    if (!checker) { return; }
    CodeGenerator* cg = codegen_new("call_arguments_test");
    Type* nullable = param_type(0);
    Type* any = param_type(1);
    Type* integer = param_type(2);
    LLVMTypeRef i64 = codegen_type_to_llvm(cg, integer);
    LLVMValueRef fn = LLVMAddFunction(cg->module, "f",
                                      LLVMFunctionType(LLVMVoidTypeInContext(cg->context), NULL, 0, 0));
    LLVMPositionBuilderAtEnd(cg->builder, LLVMAppendBasicBlockInContext(cg->context, fn, "entry"));
    const Position pos = {0};

    goo_check_row(first + 1, "an int for a ?int: a present value");
    ValueInfo* arg = value_info_new("x", LLVMConstInt(i64, 7, 0), integer);
    goo_check(codegen_coerce_arg_to_param(cg, checker, nullable, arg, pos) == 1, "accepted");
    goo_check(arg->goo_type == nullable, "the Goo type");
    goo_check(LLVMTypeOf(arg->llvm_value) == codegen_type_to_llvm(cg, nullable), "the LLVM type");
    goo_check_row(first + 2, "a ?int for a ?int: no second wrap");
    LLVMValueRef before = arg->llvm_value;
    goo_check(codegen_coerce_arg_to_param(cg, checker, nullable, arg, pos) == 1, "accepted");
    goo_check(arg->llvm_value == before, "the same value");
    value_info_free(arg);

    goo_check_row(first + 3, "an int for an any: a box, and a variable is loaded first");
    arg = variable(cg, integer);
    LLVMValueRef slot = arg->llvm_value;
    goo_check(codegen_coerce_arg_to_param(cg, checker, any, arg, pos) == 1, "accepted");
    goo_check(is_loaded(slot), "the load");
    goo_check(arg->goo_type == any && !arg->is_lvalue, "the type and the kind of the value");
    goo_check(LLVMTypeOf(arg->llvm_value) == codegen_type_to_llvm(cg, any), "the LLVM type");
    value_info_free(arg);

    goo_check_row(first + 4, "a variable for a ?int is loaded first");
    arg = variable(cg, integer);
    slot = arg->llvm_value;
    goo_check(codegen_coerce_arg_to_param(cg, checker, nullable, arg, pos) == 1, "accepted");
    goo_check(is_loaded(slot), "the load");
    goo_check(arg->goo_type == nullable && !arg->is_lvalue, "the type and the kind of the value");
    value_info_free(arg);

    goo_check_row(first + 5, "an int for an int: nothing changes, also not the kind of the value");
    arg = variable(cg, integer);
    slot = arg->llvm_value;
    goo_check(codegen_coerce_arg_to_param(cg, checker, integer, arg, pos) == 1, "accepted");
    goo_check(arg->llvm_value == slot && arg->is_lvalue, "the address of the variable");
    value_info_free(arg);

    goo_check_row(first + 6, "LLVM accepts the code");
    LLVMBuildRetVoid(cg->builder);
    goo_check(!LLVMVerifyFunction(fn, LLVMPrintMessageAction), "LLVMVerifyFunction");
    codegen_free(cg);
    checked_program_close(checker);
}

int main(void) {
    enum { CALLS = sizeof(calls) / sizeof(calls[0]), NUMBERS = sizeof(numbers) / sizeof(numbers[0]) };
    goo_check_expect(CALLS + NUMBERS + 9);
    check_calls();
    TypeChecker* checker = type_checker_new();
    CodeGenerator* cg = codegen_new("numeric_convert");
    check_numbers(cg, checker, CALLS + 1);
    codegen_free(cg);
    type_checker_free(checker);
    check_parameters(CALLS + NUMBERS + 1);
    check_names(CALLS + NUMBERS + 8);
    check_packages(CALLS + NUMBERS + 9);
    return goo_check_done("the arguments of a call");
}
