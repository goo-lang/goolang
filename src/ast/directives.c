#include "src/ast/directives.h"
#include "diagnostic.h"
#include <stddef.h>
#include <string.h>

static const char k_prefix[] = "//goo:";
static const char k_no_heap[] = "noheap";

typedef struct {
    const char* at;
    int line;
    const char* line_start;
} Cursor;

static void step(Cursor* cursor) {
    if (*cursor->at == '\n') {
        cursor->line++;
        cursor->line_start = cursor->at + 1;
    }
    cursor->at++;
}

// Moves to the byte after a string, a rune or a raw string that starts under the cursor.
static void skip_quoted(Cursor* cursor) {
    const char quote = *cursor->at;
    step(cursor);
    while (*cursor->at && (*cursor->at != quote)) {
        const bool escape = (*cursor->at == '\\') && (quote != '`') && cursor->at[1];
        if (escape) { step(cursor); }
        step(cursor);
    }
    if (*cursor->at) { step(cursor); }
}

static void skip_comment(Cursor* cursor) {
    if (cursor->at[1] == '/') {
        cursor->at += strcspn(cursor->at, "\n");
        return;
    }
    const char* end = strstr(cursor->at + 2, "*/");
    while (*cursor->at && (cursor->at != end)) { step(cursor); }
    if (end) { cursor->at += 2; }
}

// Moves to the next comment. False at the end of the text.
static bool find_comment(Cursor* cursor) {
    while (*cursor->at) {
        const char c = *cursor->at;
        if ((c == '"') || (c == '\'') || (c == '`')) {
            skip_quoted(cursor);
        } else if ((c == '/') && ((cursor->at[1] == '/') || (cursor->at[1] == '*'))) {
            return true;
        } else {
            step(cursor);
        }
    }
    return false;
}

static const char* skip_blanks(const char* text) {
    return text + strspn(text, " \t\r");
}

// The line of code directly below the comments that start at the cursor, or 0 if the comment
// under the cursor stands after code.
static int line_below(Cursor cursor) {
    if (skip_blanks(cursor.line_start) != cursor.at) { return 0; }
    while (strncmp(skip_blanks(cursor.at), "//", 2) == 0) {
        cursor.at += strcspn(cursor.at, "\n");
        if (*cursor.at) { step(&cursor); }
    }
    return cursor.line;
}

// A comment that holds only the name of the directive, but in a form that has no effect:
// `// goo:noheap`, `//go:noheap`, or goo:noheap in a block comment.
static bool is_misspelled(const char* comment) {
    const char* rest = skip_blanks(comment + 2);
    if (strncmp(rest, "go", 2) != 0) { return false; }
    rest += (rest[2] == 'o') ? 3 : 2;
    if (*rest != ':') { return false; }
    rest++;
    if (strncmp(rest, k_no_heap, strlen(k_no_heap)) != 0) { return false; }
    rest = skip_blanks(rest + strlen(k_no_heap));
    return (*rest == '\0') || (*rest == '\n') || (strncmp(rest, "*/", 2) == 0);
}

static FuncDeclNode* function_at(ASTNode* program, int line) {
    for (ASTNode* decl = ((ProgramNode*)program)->decls; decl; decl = decl->next) {
        if ((decl->type == AST_FUNC_DECL) && (decl->pos.line == line)) { return (FuncDeclNode*)decl; }
    }
    return NULL;
}

// Applies the comment under the cursor. False after an error.
static bool apply_comment(Cursor cursor, const char* filename, ASTNode* program) {
    const ptrdiff_t bytes_before = cursor.at - cursor.line_start;
    const Position pos = {cursor.line, (int)bytes_before + 1, 0, filename};
    if (strncmp(cursor.at, k_prefix, strlen(k_prefix)) != 0) {
        const bool misspelled = is_misspelled(cursor.at);
        if (misspelled) {
            diag_emit(DIAG_ERROR, pos, NULL, NULL, "this comment does nothing, write it as //goo:noheap");
        }
        return !misspelled;
    }
    const char* name = cursor.at + strlen(k_prefix);
    const size_t length = strcspn(name, " \t\r\n");
    if ((length != strlen(k_no_heap)) || (strncmp(name, k_no_heap, length) != 0)) {
        diag_emit(DIAG_ERROR, pos, NULL, NULL, "unknown directive //goo:%.*s, the only one is //goo:noheap",
                  (int)length, name);
        return false;
    }
    FuncDeclNode* function = function_at(program, line_below(cursor));
    if (!function) {
        diag_emit(DIAG_ERROR, pos, NULL, NULL,
                  "//goo:noheap must be directly above a function, with no empty line between them");
        return false;
    }
    function->no_heap = true;
    return true;
}

bool directives_apply(const char* text, const char* filename, ASTNode* program) {
    // Almost no file has a directive. "o:noheap" is in each misspelled form.
    if (!strstr(text, k_prefix) && !strstr(text, "o:noheap")) { return true; }
    bool ok = true;
    Cursor cursor = {text, 1, text};
    while (find_comment(&cursor)) {
        ok = apply_comment(cursor, filename, program) && ok;
        skip_comment(&cursor);
    }
    return ok;
}
