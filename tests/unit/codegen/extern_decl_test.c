// The declaration of an extern "C" function: the types that C gets, and the symbol.
//
// A wrong type is not a compile error. C then reads another register or the high half of one.

#include "ast.h"
#include "codegen.h"
#include "freestanding.h"
#include "types.h"
#include "checked_program.h"
#include "goo_check.h"
#include "src/codegen/extern_decl.h"
#include "src/codegen/generator.h"
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <string.h>

static const char src[] =
    "package main\n"
    "extern \"C\" func write(fd int32, data *byte, n size_t) size_t\n"
    "extern \"C\" func puts(s string) int32\n"
    "extern \"C\" func printf(format string, args ...any) int32\n"
    "extern \"C\" func srand(seed uint32)\n"
    "extern \"C\" func hypot(x float64, y float64) float64\n"
    "func main() {}\n";

static const ExternDeclNode* find(const char* name) {
    for (const ASTNode* d = ((const ProgramNode*)ast_root)->decls; d; d = d->next) {
        const ExternDeclNode* decl = (const ExternDeclNode*)d;
        if (d->type == AST_EXTERN_DECL && strcmp(decl->name, name) == 0) { return decl; }
    }
    return NULL;
}

// The type of a declared function, or NULL.
static LLVMTypeRef declared(const CodeGenerator* cg, const char* name) {
    LLVMValueRef function = LLVMGetNamedFunction(cg->module, name);
    return function ? LLVMGlobalGetValueType(function) : NULL;
}

static bool has_params(LLVMTypeRef type, const LLVMTypeRef* params, unsigned count) {
    LLVMTypeRef got[4] = {NULL};
    if (!type || LLVMCountParamTypes(type) != count || count > 4U) { return false; }
    LLVMGetParamTypes(type, got);
    return memcmp(got, params, count * sizeof(LLVMTypeRef)) == 0;
}

int main(void) {
    goo_check_expect(9);
    goo_check_row(1, "the fixture compiles");
    TypeChecker* checker = checked_program_open(src);
    goo_check(checker != NULL, "checked_program_open");
    if (!checker) { return goo_check_done("the declaration of a C function"); }
    CodeGenerator* cg = codegen_new("extern_decl_test");
    LLVMTypeRef i32 = LLVMInt32TypeInContext(cg->context);
    LLVMTypeRef i64 = LLVMInt64TypeInContext(cg->context);
    LLVMTypeRef ptr = LLVMPointerTypeInContext(cg->context, 0);

    goo_check_row(2, "size_t is a parameter and a result");
    goo_check(codegen_declare_extern(cg, checker, find("write")) == 1, "accepted");
    goo_check(has_params(declared(cg, "write"), (LLVMTypeRef[]){i32, ptr, i64}, 3), "the parameters");
    goo_check(declared(cg, "write") && LLVMGetReturnType(declared(cg, "write")) == i64, "the result");
    goo_check(extern_decl_is_size_param(find("write"), 2), "n is a size");
    goo_check(!extern_decl_is_size_param(find("write"), 0), "fd is not");

    goo_check_row(3, "a string is a pointer, and printf has a variable part");
    goo_check(codegen_declare_extern(cg, checker, find("puts")) == 1, "accepted");
    goo_check(has_params(declared(cg, "puts"), (LLVMTypeRef[]){ptr}, 1), "the parameter");
    goo_check(declared(cg, "puts") && !LLVMIsFunctionVarArg(declared(cg, "puts")), "puts");
    goo_check(codegen_declare_extern(cg, checker, find("printf")) == 1, "accepted");
    goo_check(declared(cg, "printf") && LLVMIsFunctionVarArg(declared(cg, "printf")), "printf");

    goo_check_row(4, "a function with no result");
    goo_check(codegen_declare_extern(cg, checker, find("srand")) == 1, "accepted");
    goo_check(declared(cg, "srand") &&
                  LLVMGetTypeKind(LLVMGetReturnType(declared(cg, "srand"))) == LLVMVoidTypeKind,
              "void");

    goo_check_row(5, "a second declaration gives the same function");
    LLVMValueRef first = LLVMGetNamedFunction(cg->module, "puts");
    LLVMTypeRef puts_type = declared(cg, "puts");
    goo_check(extern_decl_function(cg, find("puts"), puts_type) == first, "the same type");
    goo_check(extern_decl_function(cg, find("puts"), declared(cg, "write")) == NULL, "another type");

    goo_check_row(6, "no Goo function can have the symbol of a C function");
    const Position pos = {0};
    goo_check(codegen_takes_extern_symbol(cg, first, pos), "puts");
    LLVMValueRef own = LLVMAddFunction(cg->module, "own", puts_type);
    goo_check(!codegen_takes_extern_symbol(cg, own, pos), "a name that no declaration has");
    goo_check(!codegen_takes_extern_symbol(cg, NULL, pos), "no function");

    goo_check_row(7, "the program uses the symbol for its own function");
    LLVMValueRef mine = LLVMAddFunction(cg->module, "hypot", puts_type);
    LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(cg->context, mine, "entry");
    LLVMPositionBuilderAtEnd(cg->builder, body);
    LLVMBuildUnreachable(cg->builder);
    goo_check(codegen_declare_extern(cg, checker, find("hypot")) == 0, "refused");

    goo_check_row(8, "a target with soft floats refuses a float and nothing else");
    const FreestandingTarget soft = {.triple = "soft-test"};
    Type* f64 = type_checker_get_builtin(checker, TYPE_FLOAT64);
    Type* word = type_checker_get_builtin(checker, TYPE_INT64);
    goo_check(extern_decl_can_pass(cg, f64, pos), "a float on the host");
    cg->freestanding = &soft;
    goo_check(!extern_decl_can_pass(cg, f64, pos), "a float");
    goo_check(extern_decl_can_pass(cg, word, pos), "an int");
    cg->freestanding = NULL;

    goo_check_row(9, "size_t has 32 bits on a target with 32-bit pointers");
    goo_check(extern_decl_size_type(cg) == i64, "the host");
    LLVMSetDataLayout(cg->module, "e-p:32:32");
    goo_check(extern_decl_size_type(cg) == i32, "32 bits");
    LLVMTypeRef write_type = extern_decl_type(cg, type_checker_lookup_variable(checker, "write")->type);
    goo_check(has_params(write_type, (LLVMTypeRef[]){i32, ptr, i32}, 3), "the parameters of write");
    goo_check(LLVMGetReturnType(write_type) == i32, "the result of write");

    codegen_free(cg);
    checked_program_close(checker);
    return goo_check_done("the declaration of a C function");
}
