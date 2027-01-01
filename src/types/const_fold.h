// The value of a constant expression: the integer, float, string and untyped constants that
// the compiler knows before it makes code. A function with a `checker` reads the constants
// that its scopes bind.
#ifndef GOO_TYPES_CONST_FOLD_H
#define GOO_TYPES_CONST_FOLD_H

#include "types.h"

// Fold an integer constant expression at 128-bit precision (see
// const_fold.c). Returns 1 and sets *out on success; 0 if the
// expression is not a pure compile-time integer constant. Used by const-decl
// type-checking and codegen so masks like `1<<32 - 1` / `1<<64 - 1` evaluate to
// their true value instead of a width-truncated LLVM shift.
int goo_fold_const_int(ASTNode* expr, uint64_t* out);

// Fold with Go's signed constant semantics (division truncates toward zero,
// the remainder takes the dividend's sign, >> on a negative value is
// arithmetic). `checker` may be NULL, which gives the context-free folder.
// goo_fold_const_int and goo_fold_const_int_ctx return the `bits` of this.
int goo_fold_const_int_signed(TypeChecker* checker, ASTNode* expr,
                              GooConstInt* out);

// The count of a shift, or another constant with a type of its own: `^uint(0) >> 63`,
// `uint(5)`, `len("abc")`. The checker must have given a type to each node. Returns false for
// a value that is not constant or not in the range of its type.
bool goo_fold_typed_const_int(TypeChecker* checker, ASTNode* expr, GooConstInt* out);

// Keeps that value of `value` on the constant `var`. For a constant that the other fold cannot
// read. The checker and the code generator each bind a constant, and a later shift reads the last binding.
void goo_cache_typed_const_int(TypeChecker* checker, Variable* var, ASTNode* value);

// The arguments of `n` if it is a call to the builtin min or max, and NULL if not. Such a call
// is constant when its arguments are.
ASTNode* goo_minmax_args(TypeChecker* checker, const ASTNode* n);

// Checker-aware sibling of goo_fold_const_int: additionally resolves
// AST_IDENTIFIER by looking the name up in checker's scope chain and using
// its cached Variable->const_int_value (set by type_check_const_decl), and
// recurses through unary/binary operators WITH that same context so a
// const-expression built on a const-identifier (`[N+1]int`) folds too. Falls
// back to goo_fold_const_int for literals and anything else it doesn't
// special-case. Introduced for fix/const-array-length (array-length
// resolution); the original context-free goo_fold_const_int above is
// unchanged and keeps its existing (non-identifier) call sites.
int goo_fold_const_int_ctx(TypeChecker* checker, ASTNode* expr, uint64_t* out);

// Does the folded value need uint64 as its default type (a value above
// INT64_MAX)? When the sign is UNKNOWN, falls back to the old rule that a
// negative-rooted expression stays int64.
int goo_const_int_needs_uint64(const GooConstInt* c, ASTNode* expr);

// Float sibling of goo_fold_const_int_ctx. Returns 1 and sets *out for a float
// or integer literal, an identifier or `pkg.K` selector bound to a const (a
// `comptime const` too) whose initializer folded, unary + and -, and binary
// + - * /. Returns 0 for anything else, for a division by zero and for a
// non-finite result, so a caller never sees a value that the source did not
// give.
int goo_fold_const_float_ctx(TypeChecker* checker, ASTNode* expr, double* out);

// Folds an untyped constant expression with the rules of Go: `7 / 2` is the
// integer 3, `7 / 2.0` is 3.5. Returns the kind of the constant and sets *out to
// its value as float64. GOO_UNTYPED_NONE when a part has a type (a variable, a
// call, `const k int = 3`), or when the value has no finite float64 form.
typedef enum { GOO_UNTYPED_NONE, GOO_UNTYPED_INT, GOO_UNTYPED_FLOAT } GooUntypedKind;
GooUntypedKind goo_fold_untyped_const(TypeChecker* checker, ASTNode* expr, double* out);

// Fold a compile-time string constant — string literals joined by `+` — into a
// freshly malloc'd byte buffer. On success returns 1, writes *out (the buffer,
// which the caller must free) and *out_len (the byte length, embedded NULs
// preserved). Returns 0 for anything that is not a pure string-literal
// concatenation. Enables package/local `const` string tables built by `+`
// (e.g. the math/bits len8tab), which otherwise lower to a runtime
// goo_string_concat call that is not a compile-time constant.
// An identifier or a `pkg.K` selector that names a string const folds to its
// cached bytes (Variable.const_string_value). With a NULL checker only literals
// fold.
int goo_fold_const_string_ctx(TypeChecker* checker, ASTNode* expr, char** out, size_t* out_len);

// Arc 12 (p): resolve a `pkg.K` selector expression to the imported
// package's exported Variable, or NULL when the shape doesn't match
// (not a selector, base not an identifier, base not an imported-package
// marker, or no such export). The returned Variable is owned by the
// package's exports scope — callers read, never free. Single resolution
// point for cross-package const machinery: the checker-aware folder's
// selector arm, the shared representability core's shape reconstruction,
// and codegen's package-const materialization all route through it.
Variable* goo_lookup_pkg_const(TypeChecker* checker, ASTNode* expr);

// Comptime value params (fix round 3/4): does `expr` contain any identifier
// that resolves, in checker's CURRENT scope, to a comptime PARAMETER
// (Variable whose decl_node is a VarDeclNode with is_comptime_param)?
// Recurses through the same expression shapes goo_fold_const_int_ctx folds.
// Three consumers: the comptime-argument capture site (expression_checker.c
// — keeps the const folder away from the enclosing param's placeholder),
// the array-literal checker (defer count-vs-length validation to instance
// time), and type_from_ast's AST_ARRAY_TYPE case (stamp
// Type.data.array.comptime_length so const-index validation defers too).
int goo_expr_references_comptime_param(TypeChecker* checker, ASTNode* expr);

// 1 and *out set when name is a float constant of Go's math package (Pi, E, Sqrt2, Phi, Ln2).
int goo_math_const(const char* name, double* out);

// A new literal of `value`, below a minus if it is negative, with the type `type`.
ASTNode* goo_int_literal_of(const GooConstInt* value, Type* type, Position pos);

// A new float literal that parses to exactly `value`. Its text is the short form
// where possible, because a diagnostic shows it: 1e+39, not 9.9999999999999994e+38.
ASTNode* goo_float_literal_of(double value, Position pos);

// A new literal with the exact value of the constant expression `expr` as a value of `type`: an
// integer, a float or a string type. NULL when `expr` is not constant, or when the folds do not
// know its value: a bool, and a float that has a type.
ASTNode* goo_constant_literal_of(TypeChecker* checker, ASTNode* expr, Type* type);

#endif // GOO_TYPES_CONST_FOLD_H
