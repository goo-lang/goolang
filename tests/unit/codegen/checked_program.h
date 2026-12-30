// A program that the parser and the type checker accept, for a test that asks about one part of it.
#ifndef CHECKED_PROGRAM_H
#define CHECKED_PROGRAM_H

#include "ast.h"
#include "parser.h"
#include "types.h"
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

// The type checker, or NULL if the program has an error. checked_program_close frees the program,
// also after a NULL.
static inline TypeChecker* checked_program_open(const char* src) {
    if (parse_input(src, "test.goo") != 0 || !ast_root) { return NULL; }
    TypeChecker* checker = type_checker_new();
    if (checker && type_check_program(checker, ast_root)) { return checker; }
    if (checker) { type_checker_free(checker); }
    return NULL;
}

static inline void checked_program_close(TypeChecker* checker) {
    if (checker) { type_checker_free(checker); }
    if (ast_root) { ast_node_free(ast_root); }
    ast_root = NULL;
}

// The last statement of the function `f`, which must be a call.
static inline const CallExprNode* checked_program_last_call(void) {
    for (const ASTNode* d = ((const ProgramNode*)ast_root)->decls; d; d = d->next) {
        if (d->type != AST_FUNC_DECL || strcmp(((const FuncDeclNode*)d)->name, "f") != 0) {
            continue;
        }
        const ASTNode* s = ((const BlockStmtNode*)((const FuncDeclNode*)d)->body)->statements;
        while (s && s->next) { s = s->next; }
        if (!s || s->type != AST_EXPR_STMT) { return NULL; }
        const ASTNode* expr = ((const ExprStmtNode*)s)->expr;
        return (expr && expr->type == AST_CALL_EXPR) ? (const CallExprNode*)expr : NULL;
    }
    return NULL;
}

#endif
