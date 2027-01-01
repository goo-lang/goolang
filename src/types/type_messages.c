// Reports the errors and warnings of the checker, with the text of their help lines.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// Error reporting

void type_error(TypeChecker* checker, Position pos, const char* format, ...) {
    if (!checker) return;
    
    va_list args;
    va_start(args, format);
    
    diag_vemit(DIAG_ERROR, pos, NULL, NULL, format, args);
    
    va_end(args);
    checker->error_count++;
}

void type_error_help(TypeChecker* checker, Position pos, const char* help, const char* format, ...) {
    if (!checker) { return; }

    va_list args;
    va_start(args, format);

    diag_vemit(DIAG_ERROR, pos, NULL, help, format, args);

    va_end(args);
    checker->error_count++;
}

bool type_help_format(char* buf, size_t cap, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(buf, cap, format, args);
    va_end(args);
    return n > 0 && (size_t)n < cap;
}

const char* type_package_alias(TypeChecker* checker, const char* import_path) {
    if (!checker || !import_path) { return NULL; }
    for (const Scope* sc = checker->current_scope; sc; sc = sc->parent) {
        for (const Variable* v = sc->variables; v; v = v->next) {
            if (!v->name || !v->package || !v->package->import_path ||
                strcmp(v->package->import_path, import_path) != 0) {
                continue;
            }
            // A nearer binding of the same name hides this alias.
            const Variable* seen = type_checker_lookup_variable(checker, v->name);
            if (seen == v) { return v->name; }
        }
    }
    return NULL;
}

bool type_call_help_text(const ASTNode* call, char* buf, size_t cap) {
    if (!call || call->type != AST_CALL_EXPR) { return false; }
    return diag_source_call_text(call->pos, buf, cap);
}

void type_warning(TypeChecker* checker, Position pos, const char* format, ...) {
    if (!checker) return;
    
    va_list args;
    va_start(args, format);
    
    diag_vemit(DIAG_WARNING, pos, NULL, NULL, format, args);
    
    va_end(args);
    checker->warning_count++;
}
