// Holds the variables of each lexical scope.
#include "types.h"
#include "comptime.h"
#include "diagnostic.h"
#include "goo_assert.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "src/types/types_internal.h"

// Variable management

Variable* variable_new(const char* name, Type* type, Position pos) {
    // Zeroed, so a field nobody lists below still starts NULL/0. The list
    // missed owner_pkg for five months: comptime_instantiate read a garbage
    // package pointer and crashed under ASan (tests/unit/types/variable_new_test.c).
    Variable* var = xcalloc(1, sizeof(Variable));
    if (!var) return NULL;

    var->name = types_str_dup(name);
    var->type = type;
    var->ownership = OWNERSHIP_OWNED;  // Default ownership
    var->mutability = MUTABILITY_IMMUTABLE;  // Default immutable
    var->is_moved = 0;
    var->is_borrowed = 0;
    var->borrow_count = 0;
    var->is_initialized = 0;
    var->is_builtin = 0;
    var->declared_pos = pos;
    var->comptime_value = NULL;  // populated by type_check_const_decl for is_comptime consts
    var->package = NULL;  // set only on TYPE_PACKAGE markers (stdlib Phase 0)
    var->next = NULL;
    var->decl_node = NULL;  // Closures Task 2: set by VarDeclNode-backed registration sites
    var->is_captured = 0;   // Closures Task 2: set by type_checker_record_capture
    var->is_loop_var = 0;   // Closures Task 2: set by type_check_for_stmt's loop-binding sites
    var->has_const_int_value = 0;  // fix/const-array-length: set by type_check_const_decl
    var->has_const_float_value = 0;
    var->const_float_value = 0.0;
    var->is_untyped_const = false;
    var->is_untyped_int = false;
    var->const_int_value = 0;
    var->const_int_sign = GOO_CONST_SIGN_UNKNOWN;
    var->is_generic = 0;       // Function generics Task 4: set by declare_function_signature
    var->generic_decl = NULL;
    var->generic_home = NULL;
    var->type_param_count = 0;
    var->func_decl_node = NULL;  // Comptime value params Task 2: set by declare_function_signature

    return var;
}

void variable_free(Variable* var) {
    if (var) {
        free(var->name);
        if (var->comptime_value) comptime_value_free(var->comptime_value);
        free(var->const_string_value);
        free(var);
    }
}

int variable_set_const_string(Variable* var, const char* bytes, size_t len) {
    if (!var || (!bytes && len > (size_t)0)) {
        return 0;
    }
    char* copy = (char*)malloc(len + (size_t)1);
    if (!copy) {
        return 0;
    }
    if (len > (size_t)0) {
        memcpy(copy, bytes, len);
    }
    copy[len] = '\0';
    free(var->const_string_value);
    var->const_string_value = copy;
    var->const_string_len = len;
    var->has_const_string_value = 1;
    return 1;
}

// Scope management

Scope* scope_new(Scope* parent) {
    Scope* scope = xmalloc(sizeof(Scope));
    if (!scope) return NULL;
    
    scope->variables = NULL;
    scope->parent = parent;
    scope->scope_id = parent ? parent->scope_id + 1 : 0;
    scope->is_function_boundary = 0;  // Closures Task 2: set explicitly by function/literal body pushes
    scope->arena_depth = parent ? parent->arena_depth : 0U;

    return scope;
}

void scope_free(Scope* scope) {
    if (!scope) return;
    
    Variable* var = scope->variables;
    while (var) {
        Variable* next = var->next;
        variable_free(var);
        var = next;
    }
    
    free(scope);
}

int scope_add_variable(Scope* scope, Variable* var) {
    if (!scope || !var) return 0;
    
    // Check for redeclaration in current scope
    Variable* existing = scope->variables;
    while (existing) {
        if (strcmp(existing->name, var->name) == 0) {
            return 0;  // Variable already exists
        }
        existing = existing->next;
    }
    
    // Add to front of list
    var->next = scope->variables;
    scope->variables = var;
    return 1;
}

Variable* scope_lookup_variable(Scope* scope, const char* name) {
    if (!scope || !name) return NULL;
    
    Variable* var = scope->variables;
    while (var) {
        if (strcmp(var->name, name) == 0) {
            return var;
        }
        var = var->next;
    }
    
    // Look in parent scope
    if (scope->parent) {
        return scope_lookup_variable(scope->parent, name);
    }
    
    return NULL;
}

bool type_name_in_current_scope(const TypeChecker* checker, const char* name) {
    if (!checker || !checker->current_scope || !name) { return false; }
    for (const Variable* v = checker->current_scope->variables; v; v = v->next) {
        if (v->name && strcmp(v->name, name) == 0) { return true; }
    }
    return false;
}
