// The functions that the files of the type checker share. It is private to them.
#ifndef GOO_TYPE_CHECKER_INTERNAL_H
#define GOO_TYPE_CHECKER_INTERNAL_H

#include "types.h"

// type_checker.c

// The builtin type that `name` is (`int`, `byte`, ...), or NULL. `error` and `any`
// are not here: each has its own constructor.
Type* predeclared_type(const TypeChecker* checker, const char* name);

// A new `interface{}` type, which is what `any` names. NULL if there is no memory.
Type* type_checker_any_type(void);

// statement_checker.c

// Adds `name` to the labels of the function. Returns 0 after a diagnostic: a
// duplicate label, or more than 64 labels.
int type_check_register_label(TypeChecker* checker, char* name, Position pos);

// declaration_checker.c

// Can the one value, of type `vt`, give `names` values (2 or more)? Returns 0
// after a diagnostic.
int check_single_value_count(TypeChecker* checker, const ASTNode* value,
                             const Type* vt, size_t names);

// Returns 1 for a form that has a comma-ok result: type assertion, channel
// receive or map index.
int is_comma_ok_shape(const ASTNode* v);

// Marks `name` of the current scope as a for-loop variable, so that a closure
// cannot capture it.
void mark_loop_var_in_scope(const TypeChecker* checker, const char* name);

// The variable `name` of `scope` itself, not of a parent. NULL if there is none.
const Variable* scope_own_variable(const Scope* scope, const char* name);

// Does `:=` find `name` in the scope that it declares into? The parameters and
// named results count as the scope of the function body.
bool short_decl_reuses(const TypeChecker* checker, const char* name);

// Declares each struct and enum name of `decls` before a body resolves, so that
// a forward reference works. Returns 0 on failure.
int declare_type_shells(TypeChecker* checker, ASTNode* decls);

// function_checker.c

// Declares the type and the name of a function or method, and does not check its
// body. Returns 0 on failure, for example a duplicate name.
int declare_function_signature(TypeChecker* checker, FuncDeclNode* func);

// package_checker.c

// The type that the program declares as `name`, also a later one. NULL if there
// is none, or if its own check failed. `*failed` tells which.
Type* find_declared_type(TypeChecker* checker, const char* name, bool* failed);

// find_declared_type with a diagnostic at `pos` for a name that is not a type.
Type* type_of_name(TypeChecker* checker, const char* name, Position pos);

// The ComptimeTypeResolver of a checker (`env`). Returns TYPE_UNKNOWN for a name
// that is not a type, and prints nothing.
TypeKind comptime_declared_kind(void* env, ASTNode* type_node);

#endif
