// The comment `//goo:wraps`: which functions get FuncDeclNode.wraps, and which
// uses of the comment the parser refuses. Each row is one source text for
// parse_input. The rows run in one process, so a row also shows that the
// comment table of an earlier parse does not reach it.

#include "ast.h"
#include "diagnostic.h"
#include "parser.h"
#include "../goo_check.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MISPLACED "//goo:wraps must be directly above a function"

typedef struct {
    const char* description;
    const char* src;
    const char* wraps;  // names of the marked functions, each with one space
    const char* error;  // a part of the diagnostic, or NULL for a clean parse
} Row;

static const Row rows[] = {
    {"a function", "package main\n//goo:wraps\nfunc f() {}\nfunc g() {}\n", "f ", NULL},
    {"a method", "package main\ntype T struct{ n int }\n//goo:wraps\nfunc (t *T) m(a int) {}\n", "m ", NULL},
    {"a generic function", "package main\n//goo:wraps\nfunc f[T any](x T) T { return x }\n", "f ", NULL},
    {"an unsafe function", "package main\n//goo:wraps\nunsafe func f() {}\n", "f ", NULL},
    {"a func literal inside a marked function",
     "package main\n//goo:wraps\nfunc f() {\n\tg := func() int { return 1 }\n\t_ = g\n}\n", "f ", NULL},
    {"two comments above one function", "package main\n//goo:wraps\n//goo:wraps\nfunc f() {}\n", "f ", NULL},
    {"between other comment lines",
     "package main\n// f hashes.\n//goo:wraps\n// More text.\n/* A block\n   comment. */\nfunc f() {}\n", "f ", NULL},
    {"two marked functions",
     "package main\n//goo:wraps\nfunc f() {}\n\n//goo:wraps\nfunc g() {}\nfunc h() {}\n", "f g ", NULL},
    {"after code with no blank line", "package main\nvar x = 1\n//goo:wraps\nfunc f() {}\n", "f ", NULL},
    {"text after the name", "package main\n//goo:wraps a hash\nfunc f() {}\n", "f ", NULL},
    {"Windows line ends", "package main\r\n\r\n//goo:wraps\r\nfunc f() {\r\n}\r\n", "f ", NULL},
    {"a space after the slashes", "package main\n// goo:wraps\nfunc f() {}\n", "", NULL},
    {"a block comment", "package main\n/*goo:wraps*/\nfunc f() {}\n", "", NULL},
    {"a string that holds the comment",
     "package main\nvar s = \"//goo:wraps\"\nvar r = `\n//goo:wraps\n`\nfunc f() {}\n", "", NULL},

    {"above a type", "package main\n//goo:wraps\ntype T int\nfunc f() {}\n", "", MISPLACED},
    {"above a variable", "package main\n//goo:wraps\nvar x = 1\nfunc f() {}\n", "", MISPLACED},
    {"inside a function body", "package main\nfunc f() {\n\t//goo:wraps\n\tvar x int\n\t_ = x\n}\n", "", MISPLACED},
    {"above a func literal",
     "package main\nfunc f() {\n\tg :=\n\t//goo:wraps\n\tfunc() {}\n\t_ = g\n}\n", "", MISPLACED},
    {"above a func literal with a result, outside a function",
     "package main\nvar g =\n//goo:wraps\nfunc() int { return 1 }\nfunc h() {}\n", "", MISPLACED},
    {"at the end of a line of code", "package main\nvar x = 1 //goo:wraps\nfunc f() {}\n", "", MISPLACED},
    {"after a raw string on its line", "package main\nvar r = `\n` //goo:wraps\nfunc f() {}\n", "", MISPLACED},
    {"at the end of the file", "package main\nfunc f() {}\n//goo:wraps\n", "", MISPLACED},
    {"at the end of the file, no line end", "package main\nfunc f() {}\n//goo:wraps", "", MISPLACED},
    {"a blank line before the function", "package main\n//goo:wraps\n\nfunc f() {}\n", "", MISPLACED},
    {"a blank line, then a comment", "package main\n//goo:wraps\n\n// f.\nfunc f() {}\n", "", MISPLACED},
    {"a blank line with Windows line ends", "package main\r\n//goo:wraps\r\n\r\nfunc f() {}\r\n", "", MISPLACED},
    {"above an interface method",
     "package main\ntype I interface {\n\t//goo:wraps\n\tm()\n}\n", "", MISPLACED},
    {"a wrong name", "package main\n//goo:wrap\nfunc f() {}\n", "", "unknown directive //goo:wrap"},
    {"no name", "package main\n//goo:\nfunc f() {}\n", "", "unknown directive //goo:"},
    {"the position of the comment", "package main\n\n  //goo:wraps\n\nfunc f() {}\n", "",
     "row.goo:3:3"},   // no format text: diagnostic_test owns it
};

#define NROWS (sizeof(rows) / sizeof(rows[0]))

static void marked_names(const ASTNode* root, char* out, size_t cap) {
    out[0] = '\0';
    if (!root || root->type != AST_PROGRAM) {
        return;
    }
    for (const ASTNode* d = ((const ProgramNode*)root)->decls; d; d = d->next) {
        if (d->type == AST_FUNC_DECL && ((const FuncDeclNode*)d)->wraps) {
            size_t used = strlen(out);
            (void)snprintf(out + used, cap - used, "%s ", ((const FuncDeclNode*)d)->name);
        }
    }
}

// Parse `src`. Puts the diagnostics in `diags` and the marked names in `names`.
static int parse(const char* src, char* diags, size_t diag_cap, char* names, size_t name_cap) {
    FILE* sink = tmpfile();
    if (!sink) {
        perror("tmpfile");
        exit(2);
    }
    diag_set_stream(sink);
    ast_root = NULL;
    int rc = parse_input(src, "row.goo");
    diag_set_stream(NULL);
    rewind(sink);
    size_t n = fread(diags, 1, diag_cap - 1, sink);
    diags[n] = '\0';
    (void)fclose(sink);
    marked_names(ast_root, names, name_cap);
    ast_node_free(ast_root);
    ast_root = NULL;
    return rc;
}

// A source of `count` copies of `line` between a package clause and a function.
static char* repeated(const char* line, size_t count) {
    const char* head = "package main\n";
    const char* tail = "func f() {}\n";
    size_t len = strlen(line);
    char* src = malloc(strlen(head) + (len * count) + strlen(tail) + 1);
    if (!src) {
        perror("malloc");
        exit(2);
    }
    char* p = stpcpy(src, head);
    for (size_t i = 0; i < count; i++) {
        p = stpcpy(p, line);
    }
    (void)stpcpy(p, tail);
    return src;
}

int main(void) {
    char diags[4096];
    char names[256];
    char label[4608];
    goo_check_expect((int)NROWS + 2);

    for (size_t i = 0; i < NROWS; i++) {
        const Row* row = &rows[i];
        goo_check_row((int)i + 1, row->description);
        int rc = parse(row->src, diags, sizeof(diags), names, sizeof(names));
        (void)snprintf(label, sizeof(label), "rc %d, diagnostics: %s", rc, diags);
        if (row->error) {
            goo_check((rc != 0) && (strstr(diags, row->error) != NULL), label);
        } else {
            goo_check((rc == 0) && (diags[0] == '\0'), label);
            (void)snprintf(label, sizeof(label), "marked '%s', want '%s'", names, row->wraps);
            goo_check(strcmp(names, row->wraps) == 0, label);
        }
    }

    const char* const lines[] = {"// text\n", "//goo:wraps\n"};
    for (size_t i = 0; i < 2; i++) {
        goo_check_row((int)(NROWS + i) + 1, "400,000 comment lines");
        char* src = repeated(lines[i], 400000);
        int rc = parse(src, diags, sizeof(diags), names, sizeof(names));
        (void)snprintf(label, sizeof(label), "rc %d, marked '%s', diagnostics: %s", rc, names, diags);
        goo_check((rc == 0) && (strcmp(names, i == 0 ? "" : "f ") == 0), label);
        free(src);
    }
    return goo_check_done("src/parser/lexer_bridge.c (//goo:wraps)");
}
