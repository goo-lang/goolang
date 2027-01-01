// The type set of a constraint interface: `interface { ~int | ~string }`.
//
// It answers which type arguments the constraint permits, and which operators its type
// parameter has. It makes no set from the source: type_syntax.c does, because that needs the
// names in scope. Every term of a set is a predeclared type that Go calls a basic type. The
// predeclared constraint `comparable` is a set too: each type whose values == can compare.
#ifndef GOO_TYPES_TYPE_SET_H
#define GOO_TYPES_TYPE_SET_H

#include "types.h"

// Adds the predeclared type `basic` to the set, or with `tilde` every type whose underlying
// type it is. False when the type cannot be a term.
bool type_set_add(TypeSet* set, const Type* basic, bool tilde);

// A new `comparable`.
Type* type_set_comparable(void);

// Does `type` have a set? Such an interface is a constraint only, and no value has it.
bool type_is_type_set(const Type* type);

// Is the type argument `arg` in the set of `constraint`? A type parameter is in it when each
// type that its own constraint permits is in it.
bool type_set_contains(const TypeChecker* checker, const Type* constraint, const Type* arg);

// True when type_set_contains refuses `arg` although Go permits it: `comparable` has the
// interfaces and the arrays, and a generic function cannot compare them yet.
bool type_set_awaits(const Type* constraint, const Type* arg);

// Does each type in the set of `constraint` have the operators < <= > >= ?
bool type_set_is_ordered(const Type* constraint);

// Does each type in the set of `constraint` have == and != ? Without a set, `any` type can come.
bool type_set_is_comparable(const Type* constraint);

#endif
