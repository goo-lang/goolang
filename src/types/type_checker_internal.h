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

// Binds `name` to `type` as the name of a type, in the current scope. Returns false
// after a diagnostic: the scope has that name.
bool bind_type_name(TypeChecker* checker, const char* name, Type* type, Position pos);

// Does a value of `type` contain a value of `type`? Then it has no size.
bool type_holds_itself(const Type* type);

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

// defined_type.c

// Gives `type`, a new object, the name of its declaration. Methods, messages and the
// identity of the type use it. A struct, an enum and an interface have a field for it,
// and the other kinds replace the text of their literal (`[]int`).
void set_declared_name(Type* type, const char* name);

// Is the right side of a type declaration the name of a type?
bool is_named_source(const ASTNode* source);

// Declares `type Name Source`, where is_named_source(Source): a new type with the
// definition of Source. Returns 0 after a diagnostic.
int check_defined_type(TypeChecker* checker, const TypeDeclNode* declaration);

// Gives the fields of `source`, which has all of them now, to the types that wait for
// them. Returns false when one of these types contains a value of itself.
bool complete_defined_types(TypeChecker* checker, const Type* source);

// Checks the struct types whose fields other types wait for. No check of a type can be
// in progress: these fields can name that type. Returns false after a diagnostic.
bool check_awaited_types(TypeChecker* checker);

// Empties the list of the types that wait. A declaration that failed leaves one.
void discard_waiting_types(TypeChecker* checker);

// interface_checker.c

// == != < <= > >= on two operands of any types. The result is bool, or NULL after a
// diagnostic at `pos`.
Type* type_check_comparison(TypeChecker* checker, Type* left_type, Type* right_type, TokenType op,
                            Position pos);

// function_checker.c

// Declares the type and the name of a function or method, and does not check its
// body. Returns 0 on failure, for example a duplicate name.
int declare_function_signature(TypeChecker* checker, FuncDeclNode* func);

// package_checker.c

// Checks the type `name` now, if the unit declares it and has not come to it yet.
// Returns false only when that check failed, and then its diagnostic is printed.
bool check_pending_type(TypeChecker* checker, const char* name);

// The type that the program declares as `name`, also a later one. NULL if there
// is none, or if its own check failed. `*failed` tells which.
Type* find_declared_type(TypeChecker* checker, const char* name, bool* failed);

// find_declared_type with a diagnostic at `pos` for a name that is not a type.
Type* type_of_name(TypeChecker* checker, const char* name, Position pos);

// The ComptimeTypeResolver of a checker (`env`). Returns TYPE_UNKNOWN for a name
// that is not a type, and prints nothing.
TypeKind comptime_declared_kind(void* env, ASTNode* type_node);

#endif
