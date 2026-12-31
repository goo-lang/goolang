// The init functions of a package. See init_functions.h.
#include "init_functions.h"
#include "xalloc.h"

#include <stdio.h>
#include <string.h>

static const char INIT_NAME[] = "init";
// No Goo identifier has a dot.
static const char INIT_PREFIX[] = "init.";

bool func_decl_is_init(const FuncDeclNode* func) {
    return !func->receiver && func->name &&
           (strncmp(func->name, INIT_PREFIX, sizeof(INIT_PREFIX) - 1U) == 0);
}

static bool is_init_name(const char* name) {
    return name && (strcmp(name, INIT_NAME) == 0);
}

// True for a declaration of a value or a type with the name init.
static bool takes_init_name(const ASTNode* decl) {
    if (decl->type == AST_VAR_DECL) {
        const VarDeclNode* var = (const VarDeclNode*)decl;
        for (size_t i = 0; i < var->name_count; i++) {
            if (is_init_name(var->names[i])) { return true; }
        }
    } else if (decl->type == AST_CONST_DECL) {
        const ConstDeclNode* constant = (const ConstDeclNode*)decl;
        for (size_t i = 0; i < constant->name_count; i++) {
            if (is_init_name(constant->names[i])) { return true; }
        }
    } else if (decl->type == AST_TYPE_DECL) {
        return is_init_name(((const TypeDeclNode*)decl)->name);
    } else {
        // No other declaration takes a name of the package from init.
    }
    return false;
}

static bool check_init_signature(TypeChecker* checker, const FuncDeclNode* func) {
    if (func->type_params) {
        type_error(checker, func->base.pos, "func init must have no type parameters");
        return false;
    }
    if (func->params || func->return_type) {
        type_error(checker, func->base.pos, "func init must have no arguments and no return values");
        return false;
    }
    return true;
}

static void name_init(FuncDeclNode* func, size_t number) {
    char name[sizeof(INIT_PREFIX) + 20U];  // the digits of a size_t
    const int length = snprintf(name, sizeof(name), "%s%zu", INIT_PREFIX, number);
    char* owned = xmalloc((size_t)length + 1U);
    memcpy(owned, name, (size_t)length + 1U);
    free(func->name);
    func->name = owned;
}

bool init_functions_name(TypeChecker* checker, ASTNode** programs, size_t program_count) {
    size_t number = 0;
    for (size_t i = 0; i < program_count; i++) {
        for (ASTNode* decl = ((ProgramNode*)programs[i])->decls; decl; decl = decl->next) {
            if (takes_init_name(decl)) {
                type_error(checker, decl->pos, "cannot declare init - must be func");
                return false;
            }
            if (decl->type != AST_FUNC_DECL) { continue; }
            FuncDeclNode* func = (FuncDeclNode*)decl;
            if (func->receiver || !is_init_name(func->name)) { continue; }
            if (!check_init_signature(checker, func)) { return false; }
            name_init(func, number);
            number++;
        }
    }
    return true;
}
