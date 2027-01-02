#ifndef NONRETAINING_H
#define NONRETAINING_H

// Arena leg — Task 7a': non-retaining external-call whitelist.
//
// The escape analyses (param_escape.c / block_escape.c) treat a call to any
// function they cannot resolve to a user body as conservatively RETAINING every
// argument (pure-conservative, so an escaping arg is heap-promoted). That is
// sound but imprecise: a handful of well-known externals provably do NOT retain
// their pointer arguments past the call, so passing an arena value to one of
// them should not force it out of the arena. This predicate is the single
// source of truth for that curated set — all THREE analyses consult it
// (through escape_core.c's shared call_taint) so the list can never drift.
//
// The set has two halves. Plain-identifier builtins (len/cap/print/println)
// live in nonretaining.c. Package selector calls are answered from the shim
// table's `non_retaining` column (src/types/shim_signatures.c), which is the
// declarative home for every other shim fact and carries the per-symbol proof
// beside the row. The six `fmt` entries used to be a second hardcoded list
// here and were moved there so the two can no longer disagree.
//
// SOUNDNESS: every entry is a TRUST assertion — if a listed function actually
// retained an argument, an arena value passed to it would be freed while still
// referenced, a use-after-free. Each entry is justified individually beside
// itself (builtins in nonretaining.c, shims in the shim table) and must stay
// true. Adding an entry needs the same per-function proof. The whitelist only
// ever REDUCES escaping, so a wrong entry is the one direction that can dangle
// a pointer.
//
// The assertion has TWO halves, and both are required, because escape_core.c's
// `whitelisted` branch reads this one predicate for both: the callee must not
// keep a pointer argument past the call, AND its result must not alias one.
// `errors.Unwrap` fails the second half alone — it returns `e->cause`, a
// pointer into its argument — which is why it is excluded and why a
// "does it retain" flag on its own would have been the wrong shape.
//
// Applies ONLY to calls that do not resolve to a user function: a user who
// shadows a builtin name (e.g. their own `len`) is analysed by its real body,
// never this list (the callers check the registry first).
//
// STATUS, by consumer, because it differs:
//
//   - ARENAS (block_escape): live for fmt, which takes a pointer or a struct of
//     the program. fmt keeps nothing itself. But it calls the methods String and
//     Error of an argument, and those can keep it: see goo_callee_formats. No
//     other shim takes a user pointer.
//
//   - LOCALS (local_escape): LIVE, and it is the difference between an ARC
//     release consumer reclaiming something and reclaiming nothing. Measured
//     on bench/daemon: before the shim rows every local passed to any stdlib
//     call was marked escaping for no reason but the missing summary, and
//     adding them made 30.2% of the retained bytes provably non-escaping. See
//     docs/superpowers/specs/2026-07-28-daemon-alloc-attribution-findings.md.

#include "ast.h"
#include "types.h"
#include <stdbool.h>

// True iff `call_function` (a CallExprNode.function) names a whitelisted
// non-retaining external: a plain-identifier builtin (len/cap/print/println),
// or a package selector whose shim row sets `non_retaining`. False for
// everything else, including a NULL node. Pure, and does not mutate the AST.
//
// A builtin is found by its NAME alone, so a caller must first rule out a
// declaration of that name. A package call is found by the package that the
// type checker recorded (SelectorExprNode.package_path), so a program that was
// not type-checked gets false for each package call.
bool goo_callee_is_non_retaining(const ASTNode* call_function);

// Does the call give its arguments to fmt? fmt keeps nothing, but it calls the methods String
// and Error of an argument, and the program declares those. The caller must ask for them too.
bool goo_callee_formats(const ASTNode* call_function);

// Can fmt find a method String or Error in a value of type `t`? False only for a predeclared
// type and for a list or a map of such values. True for NULL.
bool goo_type_can_have_text_method(const Type* t);

// Is `call` the conversion `string(b)` of a []byte, or `string(r)` of an integer? Each makes
// new memory (goo_cstr_from_bytes, goo_string_from_rune), so it keeps nothing of its operand
// and its result belongs to the caller.
//
// The operand must have its type from the checker. A conversion of a string would copy no
// bytes, and a release of its result would free the string of the operand. The checker
// refuses that form today, and this answer does not depend on it.
bool goo_call_makes_string(const CallExprNode* call);

// Is `name` a builtin that the answer above knows by its name?
bool goo_name_is_nonretaining_builtin(const char* name);

#endif // NONRETAINING_H
