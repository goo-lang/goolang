#ifndef LEXER_H
#define LEXER_H

#include "token.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

// One `//goo:` comment. It makes no token: the lexer records it here, and
// parse_input matches it with a function after the parse.
typedef struct {
    int line;           // position of the first '/'
    int column;
    size_t word;        // offset in `input` of the name after "//goo:"
    size_t word_length;
    bool own_line;      // only white space comes before it on its line
    int func_line;      // position of the name of the function directly below,
    int func_column;    // or 0. The parser bridge sets it.
} LexerDirective;

// Lexer state structure
typedef struct {
    const char* input;      // Source code input
    size_t input_length;    // Length of input
    size_t position;        // Current position in input
    size_t read_position;   // Current reading position (after current char)
    char ch;                // Current character under examination
    Position pos;           // Current position info (line, column, etc.)
    const char* filename;   // Name of the file being lexed
    TokenType prev_token_type; // Last significant token, for newline -> ';'
                               // insertion (targeted ASI; see lexer.c).
    // Struct/interface-body- and var-group-scoped ASI (struct embedding;
    // interface method specs; grouped `var ( ... )` specs): one entry per
    // currently-open bracket, '{'/'}' AND '('/')' sharing the same depth
    // stack (they always nest properly with respect to each other, so a
    // single LIFO counter tracks whichever bracket is innermost). asi_ctx[d]
    // == 1 iff the bracket opened at depth d started a scoped body — a '{'
    // immediately following `struct`/`interface`, or a '(' immediately
    // following `var` — in which case a newline after a value-ending token
    // inserts ';' so a 1-token embedded struct field (`Base`), a void
    // interface method spec (`Inc()`), or a result-less func-typed var spec
    // (`f func(int)`) terminates at the line break instead of absorbing the
    // next line's token (e.g. a following member/spec name mistaken for a
    // return type via func_result's identifier-starting FIRST set). All
    // other brackets (enum/composite-literal braces, ordinary parenthesized
    // expressions and call argument lists, const/import groups) are no-emit.
    // Depths beyond the array are treated as no-emit (depth still tracked for
    // correct pops). Appended at the struct tail per the no-header-deps
    // convention.
    unsigned char asi_ctx[256];
    int asi_depth;
    // Specific reason for the last NULL return of lexer_read_string /
    // lexer_read_char_literal, or NULL for the generic cause (unterminated).
    // Points at a string literal, so it is never freed.
    const char* literal_error;
    LexerDirective* directives;
    size_t directive_count;
    size_t directive_capacity;
    // The last run of comments with no blank line between them.
    int comment_run_first_line;
    int comment_run_last_line;
} Lexer;

// Lexer functions
// The lexer the current parse reads from. DEFINED in src/parser/parser_state.c.
// One declaration here, visible at the definition and at every user, keeps
// MISRA 8.4 (declaration visible at definition) and 8.5 (one declaration)
// clean under both Cppcheck 2.13 and 2.22.
extern Lexer* current_lexer;

Lexer* lexer_new(const char* input, const char* filename);
void lexer_free(Lexer* lexer);

// Main lexing function
Token* lexer_next_token(Lexer* lexer);

// Character handling functions
void lexer_read_char(Lexer* lexer);
char lexer_peek_char(Lexer* lexer);
void lexer_skip_whitespace(Lexer* lexer);

// Literal parsing functions
char* lexer_read_identifier(Lexer* lexer, size_t* length);
char* lexer_read_number(Lexer* lexer, size_t* length, int* is_float);
char* lexer_read_string(Lexer* lexer, size_t* length);
char* lexer_read_raw_string(Lexer* lexer, size_t* length);
char* lexer_read_char_literal(Lexer* lexer, size_t* length);
int lexer_decode_char_value(const char* body, size_t len, long* out, const char** err);

// Utility functions
int lexer_is_letter(char ch);
int lexer_is_digit(char ch);
int lexer_is_hex_digit(char ch);
int lexer_is_whitespace(char ch);

// Error handling
void lexer_error(Lexer* lexer, const char* message);

#endif // LEXER_H
