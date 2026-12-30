// The `//goo:name` comments of a source file. Go ignores them. The lexer gives no token for a
// comment, so this module reads the text again after the parser.
#ifndef DIRECTIVES_H
#define DIRECTIVES_H

#include "ast.h"
#include <stdbool.h>

// Marks the functions of `program` that have a directive directly above them: `//goo:noheap` sets
// FuncDeclNode.no_heap. False after an error: an unknown name, or a directive at another place.
// `text` is the source that the parser read, and it must have no syntax error.
bool directives_apply(const char* text, const char* filename, ASTNode* program);

#endif
