// The //goo: comments of a file: which function gets the mark, and which comments are errors.
#include "ast.h"
#include "diagnostic.h"
#include "src/ast/directives.h"
#include "tests/unit/goo_check.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char* what;
    const char* text;     // the declaration of `f` starts at line `line`
    int line;
    bool marked;
    const char* error;    // NULL: no error
} Row;

#define MISPLACED "//goo:noheap must be directly above a function"
#define MISSPELLED "this comment does nothing, write it as //goo:noheap"

static const Row rows[] = {
    {"a line above the function", "package p\n//goo:noheap\nfunc f() {}\n", 3, true, NULL},
    {"no directive", "package p\n// f uses no heap.\nfunc f() {}\n", 3, false, NULL},
    {"a space before the name", "package p\n// goo:noheap\nfunc f() {}\n", 3, false, MISSPELLED},
    {"the prefix of Go", "package p\n//go:noheap\nfunc f() {}\n", 3, false, MISSPELLED},
    {"in a block comment of its own", "package p\n/* goo:noheap */\nfunc f() {}\n", 3, false, MISSPELLED},
    {"a directive of Go", "package p\n//go:noinline\nfunc f() {}\n", 3, false, NULL},
    {"a sentence that starts with the name", "package p\n// goo:noheap is a promise.\nfunc f() {}\n", 3, false, NULL},
    {"in the doc comment", "package p\n// f is fast.\n//goo:noheap\n// It is.\nfunc f() {}\n", 5, true, NULL},
    {"spaces after the name", "package p\n//goo:noheap  \r\nfunc f() {}\n", 3, true, NULL},
    {"the last line of the file has no newline", "package p\n//goo:noheap\nfunc f() {}", 3, true, NULL},
    {"an empty line between them", "package p\n//goo:noheap\n\nfunc f() {}\n", 4, false, MISPLACED},
    {"above a variable", "package p\n//goo:noheap\nvar x int\nfunc f() {}\n", 4, false, MISPLACED},
    {"after the last function", "package p\nfunc f() {}\n//goo:noheap\n", 2, false, MISPLACED},
    {"another name", "package p\n//goo:noheep\nfunc f() {}\n", 3, false, "unknown directive //goo:noheep"},
    {"a longer name", "package p\n//goo:noheaps\nfunc f() {}\n", 3, false, "unknown directive //goo:noheaps"},
    {"no name", "package p\n//goo:\nfunc f() {}\n", 3, false, "unknown directive //goo:"},
    {"after code on the line", "package p\nvar x int //goo:noheap\nfunc f() {}\n", 3, false, MISPLACED},
    {"after a tab", "package p\n\t//goo:noheap\nfunc f() {}\n", 3, true, NULL},
    {"in a comment that only names it", "package p\n// See //goo:other.\nfunc f() {}\n", 3, false, NULL},
    {"in a raw string", "package p\nvar s = `\n//goo:other\n`\nfunc f() {}\n", 5, false, NULL},
    {"in a block comment", "package p\n/*\n//goo:other\n*/\nfunc f() {}\n", 5, false, NULL},
    {"a quote in a rune", "package p\nvar q = '\"'\n//goo:noheap\nfunc f() {}\n", 4, true, NULL},
    {"a backslash in a string", "package p\nvar q = \"\\\"`\"\n//goo:noheap\nfunc f() {}\n", 4, true, NULL},
    {"a raw string that ends with a backslash", "package p\nvar q = `\\`\n//goo:noheap\nfunc f() {}\n", 4, true, NULL},
    {"an error, then a good directive", "package p\n//goo:other\nvar x int\n//goo:noheap\nfunc f() {}\n", 5, true, "unknown directive //goo:other"},
    {"a quote in a comment", "package p\n// don't `\n//goo:noheap\nfunc f() {}\n", 4, true, NULL},
};

int main(void) {
    goo_check_expect((int)(sizeof(rows) / sizeof(rows[0])) + 1);
    for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        const Row* row = &rows[i];
        goo_check_row((int)i + 1, row->what);
        ProgramNode program = {.base = {.type = AST_PROGRAM}};
        FuncDeclNode function = {.base = {.type = AST_FUNC_DECL, .pos = {row->line, 1, 0, "t.goo"}}, .name = "f"};
        program.decls = &function.base;
        char message[512] = "";
        FILE* out = fmemopen(message, sizeof(message) - 1U, "w");
        diag_set_stream(out);
        const bool ok = directives_apply(row->text, "t.goo", &program.base);
        diag_set_stream(NULL);
        (void)fclose(out);
        goo_check(function.no_heap == row->marked, "the mark");
        goo_check(ok == (row->error == NULL), "the result");
        goo_check(row->error ? (strstr(message, row->error) != NULL) : (message[0] == '\0'), message);
    }
    goo_check_row((int)(sizeof(rows) / sizeof(rows[0])) + 1, "a directive marks one function");
    ProgramNode program = {.base = {.type = AST_PROGRAM}};
    FuncDeclNode second = {.base = {.type = AST_FUNC_DECL, .pos = {4, 1, 0, "t.goo"}}, .name = "g"};
    FuncDeclNode first = {.base = {.type = AST_FUNC_DECL, .pos = {2, 1, 0, "t.goo"}, .next = &second.base}, .name = "f"};
    program.decls = &first.base;
    goo_check(directives_apply("package p\nfunc f() {}\n//goo:noheap\nfunc g() {}\n", "t.goo", &program.base), "no error");
    goo_check(!first.no_heap && second.no_heap, "only the second function");
    return goo_check_done("the //goo: directives");
}
