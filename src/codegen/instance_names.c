#include "src/codegen/instance_names.h"
#include "xalloc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

IdentifierNode* codegen_call_ident_callee(ASTNode* func_node) {
    if (!func_node) return NULL;
    if (func_node->type == AST_IDENTIFIER) return (IdentifierNode*)func_node;
    if (func_node->type == AST_INDEX_EXPR) {
        ASTNode* base = ((IndexExprNode*)func_node)->expr;
        if (base && base->type == AST_IDENTIFIER) return (IdentifierNode*)base;
    }
    return NULL;
}

char* codegen_mangle_instance(const char* base, Type* const* args, size_t n) {
    size_t cap = strlen(base) + 1U;
    char** toks = xcalloc(n ? n : 1U, sizeof(char*));
    for (size_t i = 0; i < n; i++) { toks[i] = type_identity(args[i], NULL, 0U); cap += strlen(toks[i]) + 2U; }
    char* out = xmalloc(cap); strcpy(out, base);
    for (size_t i = 0; i < n; i++) { strcat(out, "__"); strcat(out, toks[i]); free(toks[i]); }
    free(toks); return out;
}

char* codegen_mangle_comptime_instance(const char* base, const int64_t* values, size_t n) {
    if (!base) return NULL;
    // Worst case per value: "__n" (3) + a sign + 20 digits (INT64_MIN) — 32
    // bytes is generous headroom.
    size_t cap = strlen(base) + 1U + n * 32U;
    char* out = malloc(cap);
    if (!out) return NULL;
    strcpy(out, base);
    for (size_t i = 0; i < n; i++) {
        char tok[40];
        snprintf(tok, sizeof(tok), "__n%lld", (long long)values[i]);
        strcat(out, tok);
    }
    return out;
}

char* codegen_mangle_combined_instance(const char* base, Type* const* targs, size_t nt,
                                        const int64_t* values, size_t nv) {
    if (!base) return NULL;
    char* typed = codegen_mangle_instance(base, targs, nt);
    if (!typed) return NULL;
    char* out = codegen_mangle_comptime_instance(typed, values, nv);
    free(typed);
    return out;
}
