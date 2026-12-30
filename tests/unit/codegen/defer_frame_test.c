// codegen_setup_defer_frame(): how a function keeps its deferred calls.
//
// An inline env is one stack slot for one `defer` statement. If that statement can run twice,
// the second run overwrites the values of the first, and nothing reports it. So each shape that
// can repeat a statement must turn the inline env off, also a loop inside an expression.

#include "ast.h"
#include "codegen.h"
#include "parser.h"
#include "goo_check.h"
#include "src/codegen/defer_frame.h"
#include "src/codegen/function_frame.h"
#include "src/codegen/generator.h"
#include <llvm-c/Core.h>
#include <stdio.h>

typedef struct {
    const char* description;
    const char* body;
    bool has_defer;
    bool inline_env;
    bool inline_push;
} Row;

static const Row rows[] = {
    {"no defer: no frame", "h()", false, false, false},
    {"one defer", "defer h()", true, true, true},
    {"a defer in an if runs at most once", "if c { defer h() }", true, true, true},
    {"four defers fill the array of the frame",
     "defer h(); defer h(); defer h(); defer h()", true, true, true},
    {"five defers do not fit in it",
     "defer h(); defer h(); defer h(); defer h(); defer h()", true, true, false},
    {"a defer in a loop", "for i := 0; i < 3; i++ { defer h() }", true, false, false},
    {"a defer in a block in a loop", "for c { if c { defer h() } }", true, false, false},
    {"a loop with no defer in it, then a defer", "for c { h() }; defer h()", true, true, true},
    {"a goto can repeat a defer with no loop", "again:\n defer h()\n if c { goto again }",
     true, false, false},
    {"a loop in a catch body", "x := e() catch err { for c { defer h() }; 0 }; _ = x",
     true, false, false},
    {"a defer of a function literal is not of this function", "k := func() { defer h() }; k()",
     false, false, false},
};

static ASTNode* parse_body(const char* body) {
    char src[512];
    (void)snprintf(src, sizeof(src), "package main\nfunc f(c bool) {\n%s\n}\n", body);
    if (parse_input(src, "test.goo") != 0 || !ast_root) { return NULL; }
    ASTNode* decl = ((ProgramNode*)ast_root)->decls;
    return decl && decl->type == AST_FUNC_DECL ? ((FuncDeclNode*)decl)->body : NULL;
}

static void check_row(int number, const Row* row) {
    goo_check_row(number, row->description);
    ASTNode* body = parse_body(row->body);
    goo_check(body != NULL, "the body parses");
    if (body) {
        CodeGenerator* cg = codegen_new("defer_frame_test");
        LLVMTypeRef none = LLVMVoidTypeInContext(cg->context);
        LLVMValueRef fn = LLVMAddFunction(cg->module, "f", LLVMFunctionType(none, NULL, 0, 0));
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(cg->context, fn, "entry");
        LLVMPositionBuilderAtEnd(cg->builder, entry);
        FunctionInfo* info = function_info_new("f", fn, NULL);

        codegen_setup_defer_frame(cg, info, body);
        goo_check((info->has_defer != 0) == row->has_defer, "has_defer");
        goo_check((info->defer_inline_env != 0) == row->inline_env, "defer_inline_env");
        goo_check((info->defer_inline_push != 0) == row->inline_push, "defer_inline_push");
        goo_check((info->defer_frame != NULL) == row->has_defer, "a frame only for a defer");
        goo_check((LLVMGetFirstInstruction(entry) != NULL) == row->has_defer,
                  "code only for a defer");

        function_info_free(info);
        codegen_free(cg);
    }
    if (ast_root) { ast_node_free(ast_root); }
    ast_root = NULL;
}

int main(void) {
    const int count = (int)(sizeof(rows) / sizeof(rows[0]));
    goo_check_expect(count);
    for (int i = 0; i < count; i++) { check_row(i + 1, &rows[i]); }
    return goo_check_done("the defer frame");
}
