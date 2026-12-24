// extern "C": the types that cross, and the arguments of a call. A C function is only
// ever called, so no other check sees its Variable as a value.
#include "extern_check.h"

#include "c_abi.h"
#include "nonretaining.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The size_t parameters are a set of bits (ExternDeclNode.size_params).
#define EXTERN_MAX_PARAMS 64U

// ---- The declaration ----

// The name of a type that the source writes as one word, else NULL.
static const char* plain_type_name(const ASTNode* node) {
    if (node->type == AST_IDENTIFIER) {
        return ((const IdentifierNode*)node)->name;
    }
    if (node->type == AST_BASIC_TYPE) {
        const BasicTypeNode* basic = (const BasicTypeNode*)node;
        return basic->package ? NULL : basic->name;
    }
    return NULL;
}

// "int" or "uint" if the source means that type, also through `type T int` and behind
// pointers, else NULL. The checker cannot tell int from int64 by the Type, so read the
// words.
static const char* goo_word_name(const TypeChecker* checker, const ASTNode* node, bool* is_pointer) {
    *is_pointer = false;
    // `type P *P` has no end, so there is a limit.
    for (int depth = 0; node && (depth < 64); depth++) {
        if (node->type == AST_POINTER_TYPE) {
            *is_pointer = true;
            node = ((const PointerTypeNode*)node)->element_type;
            continue;
        }
        const char* name = plain_type_name(node);
        if (name && ((strcmp(name, "int") == 0) || (strcmp(name, "uint") == 0))) {
            return name;
        }
        node = name ? type_checker_declared_type_node(checker, name) : NULL;
    }
    return NULL;
}

// Is `node` the C type size_t? A type of the program with that name wins.
static bool is_size_type(TypeChecker* checker, const ASTNode* node) {
    const char* name = plain_type_name(node);
    if (!name || (strcmp(name, "size_t") != 0)) {
        return false;
    }
    if (type_checker_resolve_pending_decl(checker, name, node->pos) != 0) {
        return false;
    }
    return type_checker_lookup_variable(checker, name) == NULL;
}

// The Goo type of a parameter or of the result, or NULL after a diagnostic. `what`
// names it in the message.
static Type* crossing_type(TypeChecker* checker, ASTNode* node, const char* what, bool is_param, bool* is_size) {
    *is_size = is_size_type(checker, node);
    if (*is_size) {
        return type_checker_get_builtin(checker, TYPE_UINT64);
    }
    Type* type = type_from_ast(checker, node);
    if (!type) {
        return NULL;
    }
    bool is_pointer = false;
    const char* word = goo_word_name(checker, node, &is_pointer);
    if (word) {
        const char* star = is_pointer ? "*" : "";
        type_error(checker, node->pos, "extern \"C\": %s %s %s, and C %s has 32 bits. Use %s%s32 or %s%s64.", what,
                   is_pointer ? "points to" : "has type", word, (word[0] == 'i') ? "int" : "unsigned int", star, word,
                   star, word);
        return NULL;
    }
    const bool is_string_param = is_param && (type->kind == TYPE_STRING);
    if (!is_string_param && !c_abi_is_scalar(type)) {
        type_error(checker, node->pos, "extern \"C\": %s has type %s, which cannot cross a C call", what,
                   type_to_string(type));
        return NULL;
    }
    return type;
}

static bool is_any_type(TypeChecker* checker, const ASTNode* node) {
    const char* name = plain_type_name(node);
    return name && (strcmp(name, "any") == 0) && !type_checker_lookup_variable(checker, name);
}

static bool check_variadic_param(TypeChecker* checker, const VarDeclNode* param, size_t index) {
    if (param->base.next) {
        type_error(checker, param->base.pos, "extern \"C\": ...any must be the last parameter");
        return false;
    }
    if (!is_any_type(checker, param->type)) {
        type_error(checker, param->base.pos, "extern \"C\": a variadic C function has ...any, and no other ...T");
        return false;
    }
    if (index == 0U) {
        type_error(checker, param->base.pos, "extern \"C\": a variadic C function needs a parameter before ...any");
        return false;
    }
    return true;
}

// Fill `types` with the fixed parameters. 0 after a diagnostic.
static int check_params(TypeChecker* checker, ExternDeclNode* decl, Type** types, size_t* count, bool* variadic) {
    size_t index = 0;
    for (const ASTNode* node = decl->params; node; node = node->next) {
        const VarDeclNode* param = (const VarDeclNode*)node;
        if (param->is_comptime_param) {
            type_error(checker, node->pos, "extern \"C\": a C function has no comptime parameter");
            return 0;
        }
        if (param->is_variadic_param) {
            if (!check_variadic_param(checker, param, index)) {
                return 0;
            }
            *variadic = true;
            break;
        }
        if (index == EXTERN_MAX_PARAMS) {
            type_error(checker, node->pos, "extern \"C\": a C function has at most 64 parameters here");
            return 0;
        }
        char what[128];
        if (param->name_count > 0U) {
            (void)snprintf(what, sizeof(what), "parameter '%s'", param->names[0]);
        } else {
            (void)snprintf(what, sizeof(what), "parameter %zu", index + 1U);
        }
        bool is_size = false;
        ASTNode* type_node = param->type;
        types[index] = crossing_type(checker, type_node, what, true, &is_size);
        if (!types[index]) {
            return 0;
        }
        if (is_size) {
            decl->size_params |= UINT64_C(1) << index;
        }
        index++;
    }
    *count = index;
    return 1;
}

static Type* check_result(TypeChecker* checker, ExternDeclNode* decl) {
    ASTNode* node = decl->return_type;
    if (!node) {
        return type_checker_get_builtin(checker, TYPE_VOID);
    }
    const ASTNode* list = result_list_fields(node);
    if (list && list->next) {
        type_error(checker, node->pos, "extern \"C\": a C function has one result or none");
        return NULL;
    }
    if (list) {
        node = ((const VarDeclNode*)list)->type;
    }
    bool is_size = false;
    Type* result = crossing_type(checker, node, "the result", false, &is_size);
    decl->size_result = is_size;
    return result;
}

// The analyses of memory know these builtins by their name, so a C function with one
// of the names would get the rules of the builtin.
static bool is_builtin_name(const char* name) {
    static const char* const others[] = {"new", "make", "append", "panic", "recover"};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        if (strcmp(name, others[i]) == 0) {
            return true;
        }
    }
    return goo_name_is_nonretaining_builtin(name);
}

static bool check_name(TypeChecker* checker, const ExternDeclNode* decl) {
    const char* name = decl->name;
    if (strncmp(name, "goo_", strlen("goo_")) == 0) {
        type_error(checker, decl->base.pos,
                   "extern \"C\": the name '%s' is reserved, because the Goo runtime uses the prefix goo_", name);
        return false;
    }
    if ((strcmp(name, "main") == 0) || (strcmp(name, "init") == 0) || is_builtin_name(name)) {
        type_error(checker, decl->base.pos, "extern \"C\": a C function cannot have the name '%s', which Goo uses", name);
        return false;
    }
    return true;
}

static int declare_function(TypeChecker* checker, const ExternDeclNode* decl, Type* type) {
    // close, delete and the like are C functions too: the declaration replaces the builtin.
    type_checker_evict_builtin(checker, decl->name);
    Variable* function = variable_new(decl->name, type, decl->base.pos);
    if (!function) {
        return 0;
    }
    function->is_initialized = 1;
    if (!scope_add_variable(checker->current_scope, function)) {
        type_error(checker, decl->base.pos, "'%s' already declared", decl->name);
        variable_free(function);
        return 0;
    }
    return 1;
}

int type_check_extern_decl(TypeChecker* checker, ExternDeclNode* decl) {
    if (!check_name(checker, decl)) {
        return 0;
    }
    Type* params[EXTERN_MAX_PARAMS];
    size_t count = 0;
    bool variadic = false;
    decl->size_params = 0;
    if (!check_params(checker, decl, params, &count, &variadic)) {
        return 0;
    }
    Type* result = check_result(checker, decl);
    if (!result) {
        return 0;
    }
    Type* type = type_function(params, count, result);
    if (!type) {
        return 0;
    }
    if (variadic) {
        type->data.function.is_variadic = 1;
    }
    type->data.function.extern_decl = (ASTNode*)decl;
    return declare_function(checker, decl, type);
}

// ---- The call ----

static bool is_extern_function(const Variable* variable) {
    return variable && variable->type && (variable->type->kind == TYPE_FUNCTION) &&
           variable->type->data.function.extern_decl;
}

Variable* type_check_extern_callee(TypeChecker* checker, const ASTNode* callee) {
    Variable* found = NULL;
    if (callee && (callee->type == AST_IDENTIFIER)) {
        const char* name = ((const IdentifierNode*)callee)->name;
        found = type_checker_lookup_variable(checker, name);
        if (!found && (type_checker_resolve_pending_decl(checker, name, callee->pos) > 0)) {
            found = type_checker_lookup_variable(checker, name);
        }
    }
    if (callee && (callee->type == AST_SELECTOR_EXPR)) {
        const SelectorExprNode* selector = (const SelectorExprNode*)callee;
        if (selector->expr->type == AST_IDENTIFIER) {
            const Variable* package = type_checker_lookup_variable(checker, ((const IdentifierNode*)selector->expr)->name);
            const bool is_package = package && package->package && package->type->kind == TYPE_PACKAGE;
            if (is_package) {
                Scope* exports = package->package->exports;
                found = scope_lookup_variable(exports, selector->selector);
            }
        }
    }
    return is_extern_function(found) ? found : NULL;
}

// C reads a string up to the first NUL, so the bytes must be known now and have none.
static bool check_c_string(TypeChecker* checker, ASTNode* arg, size_t number) {
    char* bytes = NULL;
    size_t length = 0;
    if (!goo_fold_const_string_ctx(checker, arg, &bytes, &length)) {
        type_error(checker, arg->pos,
                   "extern \"C\": argument %zu must be a constant string, because C needs a NUL at the end. "
                   "Use *uint8 for a buffer.",
                   number);
        return false;
    }
    const bool has_nul = memchr(bytes, '\0', length) != NULL;
    free(bytes);
    if (has_nul) {
        type_error(checker, arg->pos,
                   "extern \"C\": argument %zu contains a NUL byte, so C would see a shorter string", number);
        return false;
    }
    return true;
}

static bool check_fixed_argument(TypeChecker* checker, ASTNode* arg, Type* param, size_t number) {
    const Type* type = type_check_expression(checker, arg);
    if (!type || type_is_poison(type)) {
        return false;
    }
    if (param->kind == TYPE_STRING) {
        if (type->kind != TYPE_STRING) {
            type_error(checker, arg->pos, "extern \"C\": argument %zu has type %s, and the parameter has type string",
                       number, type_to_string(type));
            return false;
        }
        return check_c_string(checker, arg, number);
    }
    if (!adapt_var_decl_initializer(checker, arg, param)) {
        return false;
    }
    type = arg->node_type;
    const bool numbers = type_is_numeric(type) && type_is_numeric(param);
    bool matches = false;
    if (numbers) {
        matches = type->kind == param->kind;
    } else {
        matches = type_compatible(type, param) != 0;
    }
    // A named constant, such as `const k = 5` for an int32: 1 if it fits, -1 if the
    // check reported that it does not.
    const int fit = (!matches && type_is_integer(param)) ? check_const_int_expr_fits(checker, arg, param) : 0;
    if (matches || (fit > 0)) {
        (void)store_int_constant(checker, arg, param);
        return true;
    }
    if (fit == 0) {
        type_error(checker, arg->pos, "extern \"C\": argument %zu has type %s, and the parameter has type %s", number,
                   type_to_string(type), type_to_string(param));
    }
    return false;
}

// Is `arg` written as `int64(x)` or `uint64(x)`? int and int64 are one type in the
// checker, so only this form says that C gets 64 bits on purpose.
static bool is_wide_conversion(TypeChecker* checker, const ASTNode* arg) {
    if (arg->type != AST_CALL_EXPR) {
        return false;
    }
    const ASTNode* callee = ((const CallExprNode*)arg)->function;
    if (callee->type != AST_IDENTIFIER) {
        return false;
    }
    const char* name = ((const IdentifierNode*)callee)->name;
    if ((strcmp(name, "int64") != 0) && (strcmp(name, "uint64") != 0)) {
        return false;
    }
    const Variable* shadow = type_checker_lookup_variable(checker, name);
    return !shadow || shadow->is_builtin;
}

// The variable part of a C call: C takes the width from its format, so the program
// must say each width.
static bool check_variadic_argument(TypeChecker* checker, ASTNode* arg, size_t number) {
    const Type* type = type_check_expression(checker, arg);
    if (!type || type_is_poison(type)) {
        return false;
    }
    switch (type->kind) {
        case TYPE_BOOL:
        case TYPE_CHAR:
        case TYPE_INT8:
        case TYPE_INT16:
        case TYPE_INT32:
        case TYPE_UINT8:
        case TYPE_UINT16:
        case TYPE_UINT32:
        case TYPE_POINTER:
        case TYPE_UNKNOWN:  // nil
            return true;
        case TYPE_STRING:
            return check_c_string(checker, arg, number);
        case TYPE_FLOAT32:
        case TYPE_FLOAT64:
            type_error(checker, arg->pos,
                       "extern \"C\": argument %zu has type %s, and a float cannot cross a C call. Use int32 or int64.",
                       number, type_to_string(type));
            return false;
        case TYPE_INT64:
        case TYPE_UINT64: {
            const int constant = adapt_untyped_int_to_word(checker, arg);
            if (constant != 0) {
                return constant > 0;
            }
            if (is_wide_conversion(checker, arg)) {
                return true;
            }
            const bool is_signed = type->kind == TYPE_INT64;
            type_error(checker, arg->pos,
                       "extern \"C\": argument %zu has type %s or %s, which are one type. "
                       "Write %s(x) for 32 bits or %s(x) for 64 bits.",
                       number, is_signed ? "int" : "uint", is_signed ? "int64" : "uint64",
                       is_signed ? "int32" : "uint32", is_signed ? "int64" : "uint64");
            return false;
        }
        default:
            type_error(checker, arg->pos, "extern \"C\": argument %zu has type %s, which cannot cross a C call", number,
                       type_to_string(type));
            return false;
    }
}

Type* type_check_extern_call(TypeChecker* checker, ASTNode* expr, const Variable* function) {
    CallExprNode* call = (CallExprNode*)expr;
    Type* type = function->type;
    const size_t fixed = type->data.function.param_count;
    const bool variadic = type->data.function.is_variadic != 0;
    size_t count = 0;
    for (const ASTNode* arg = call->args; arg; arg = arg->next) {
        count++;
    }
    if (call->has_spread) {
        type_error(checker, expr->pos, "extern \"C\": a C function cannot take a spread slice");
        return NULL;
    }
    if ((count < fixed) || (!variadic && (count > fixed))) {
        type_error(checker, expr->pos, "wrong number of arguments to '%s': want %s%zu, got %zu", function->name,
                   variadic ? "at least " : "", fixed, count);
        return NULL;
    }
    size_t index = 0;
    for (ASTNode* arg = call->args; arg; arg = arg->next) {
        const bool ok = (index < fixed)
            ? check_fixed_argument(checker, arg, type->data.function.param_types[index], index + 1U)
            : check_variadic_argument(checker, arg, index + 1U);
        if (!ok) {
            return NULL;
        }
        index++;
    }
    // Codegen knows a C call by the type of the callee.
    call->function->node_type = type;
    expr->node_type = type->data.function.return_type;
    return expr->node_type;
}
