// An untyped constant gets a type: the type of its context, if its value fits that type.
// A function that adapts or checks a constant stamps the type on its nodes, so that codegen
// computes it in that type, and reports its own diagnostic. The `is_` questions change nothing.
#ifndef GOO_TYPES_UNTYPED_CONST_H
#define GOO_TYPES_UNTYPED_CONST_H

#include "types.h"

// Is `n` an operand that can take the integer type of its context? The definition gives the
// shapes. A float context refuses a shift, / and %.
int untyped_const_is_int_rooted(TypeChecker* checker, ASTNode* n, int for_float_context);
// The same question for an untyped float constant.
int untyped_const_is_float_rooted(ASTNode* n);
// Is `n` an integer constant with no type of its own? Named constants and bitwise operators
// count, which untyped_const_is_int_rooted leaves out. `const k int = 1` has a type.
bool untyped_const_is_int(TypeChecker* checker, ASTNode* n);
// Give the untyped integer constant `n` the integer type of its context, also when it has a
// name or is the result of min or max. Returns 1, 0 if `n` is no such constant, or -1 after a
// message, because the value does not fit.
int untyped_const_take_int(TypeChecker* checker, ASTNode* n, Type* target);
// The type that untyped integer constants have together when no context gives them one, as
// in `a + b` and `min(a, b)`. For one constant it is the default type. The result is `rune`
// if a character literal is in one of them, uint64 if a value is above the range of int64,
// and `int` if not. The count of a shift has no part in this. If a value does not fit a
// rune, the result is `int`, so that codegen can compute with it.
Type* untyped_const_common_int(TypeChecker* checker, ASTNode* const* nodes, size_t count);
// The same for the two operands of an operation. Each operand takes the common type, because
// codegen computes in the type of the operands.
Type* untyped_const_pair_int(TypeChecker* checker, ASTNode* left, ASTNode* right);
// The type of the operation `n`, which codegen computes in the type `type`. The result of a
// rune constant can be above 32 bits with parts that are not, as in `var x int64 = L * L * L`,
// or the opposite, as in `L * M / M`. Such a node gets the literal of its result, and the
// type of that result.
Type* untyped_const_settle_rune(TypeChecker* checker, ASTNode* n, Type* type);
// The same for the constant that `decl` declares.
bool untyped_const_declares_int(TypeChecker* checker, ConstDeclNode* decl);

// Go untyped-int-constant representability machinery (untyped_const.c): an
// untyped integer constant (a bare literal, a unary-minus over one, or
// constant arithmetic recursively built from those) unifies with a
// DIFFERENTLY-KINDED integer target iff its folded value is representable
// there — the rule `return 300` (int8 fn), `case 300:` (int8 tag), and
// `ch <- 300` (chan int8) all share. Originally `static` to type_checker.c
// (return_stmt's and switch_stmt's own gates live in that TU); promoted
// here, unchanged, for Task 1 (chan-send representability, correctness-
// followups arc 3) so expression_checker.c's type_check_channel_send_op can
// reuse the identical gate instead of forking a copy — see that function's
// call site and type_check_switch_stmt's doc comment (type_checker.c) for
// the full case tables and the negated/bare_literal conjunction rationale.
// The range test and its two shape tests are in src/types/const_range.h.
int untyped_const_is_int_expr(ASTNode* node);

// Give each part of a rooted operand the type `target`. `negated` is true under an odd number
// of unary minus operators, and `checkable` is false under `^`. 0 after a diagnostic.
int untyped_const_adapt_int(TypeChecker* checker, ASTNode* n, Type* target, int negated, int checkable);
int untyped_const_adapt_float(TypeChecker* checker, ASTNode* n, Type* target, int negated);

// The float type that a context of type `t` gives to a constant, or NULL.
Type* untyped_const_float_of_context(Type* t);
// Does `n`, of type `type`, take its type from an operand of the float type `other`?
bool untyped_const_is_for_float(TypeChecker* checker, ASTNode* n, const Type* type, const Type* other);
// Give an untyped constant the float type of its context. Returns the type of the value after
// that, or NULL after a diagnostic.
Type* untyped_const_to_float(TypeChecker* checker, ASTNode* value, Type* type, Type* context);

// Adapt a constant initializer to the declared type. 0 after a diagnostic.
int untyped_const_adapt_initializer(TypeChecker* checker, ASTNode* value, Type* declared);

// An untyped integer constant in the variable part of a C call has 32 bits. 0: `value`
// is no untyped integer constant. 1: it has 32 bits now. -1: too large, reported.
int untyped_const_adapt_to_word(TypeChecker* checker, ASTNode* value);

// A float constant as the case of an integer switch tag. 0: not a float constant. 1: done.
// -1: rejected, reported.
int untyped_const_adapt_float_case(TypeChecker* checker, ASTNode* case_expr, Type* tag_type);

// Gives an untyped constant that a variable shifts (`1 << n`) the integer type
// `expected` of its context. Returns 1 when it did so, 0 when `value` has no
// such form, and -1 after a diagnostic.
int untyped_const_adapt_shift(TypeChecker* checker, ASTNode* value, Type* expected);

// untyped_const_adapt_shift for `k << n`, with the same results.
int untyped_const_adapt_named_shift(TypeChecker* checker, ASTNode* value, Type* expected);

// Stamp an untyped-int-constant-rooted expression subtree (is_untyped_int_
// const_expr's exact shape) to `target` at every level, so codegen emits the
// constant at the unified target's width. Only call AFTER int_const_fits_
// expected has confirmed representability — see type_check_switch_stmt
// (type_checker.c) for the full rationale; promoted alongside the
// predicates above for the same cross-TU reuse (Task 1).
void untyped_const_stamp_int(TypeChecker* checker, ASTNode* node, Type* target);

// Give an integer constant that fits `target` the literal of its result (see
// ast_constant_slot), so that no part of it is computed in the width of `target`.
// False if `value` is no such constant or if its exact value is unknown. Each path that
// makes a constant narrow calls this one, also an argument of a C function.
bool untyped_const_store_int(TypeChecker* checker, ASTNode* value, Type* target);

// Correctness arc 4 (j): the shared chan-send representability gate — the
// arc-3 literal gate deduped from its two send-sink copies and extended to
// const-IDENTIFIER-bearing constant expressions (admission = "the checker-
// aware folder folds it", closing the `const k = 300; ch <- k` fail-open).
// Returns 0 = not applicable (caller falls through to its type_compatible
// check), 1 = representable and handled (literal-only shapes stamped),
// -1 = rejected (diagnostic already reported). See the definition
// (untyped_const.c) for the negated/bare_literal reconstruction rules.
int untyped_const_gate_send(TypeChecker* checker, ASTNode* value_expr,
                             const Type* value_type, Type* elem_type);

// Arc 5 (h): the shared screen->fold->reconstruct->fit core behind every
// ident-aware constant sink (the chan-send gate above; the typed-const and
// var decl gates). Returns 0 = not applicable (not a foldable constant /
// non-integer target / comptime-param-tainted — caller falls back to its
// ordinary path), 1 = folded value fits `target`, -1 = overflow (the
// "constant %lld overflows %s" diagnostic already emitted at expr's
// position). See the definition (untyped_const.c) for the negated/
// bare_literal reconstruction rules per shape class.
int untyped_const_check_int_fits(TypeChecker* checker, ASTNode* expr,
                              const Type* target);

// Is `node` a constant zero?
int untyped_const_is_zero(TypeChecker* checker, ASTNode* node);

#endif // GOO_TYPES_UNTYPED_CONST_H
