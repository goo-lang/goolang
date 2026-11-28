# Union Constraints and Type Sets for Function Generics — Design

**Status:** design approved in principle 2026-11-28 (owner: "add union constraints to
generics too", then "start the union-constraints design"). Builder check done; owner
decisions of 2026-11-28 are in §5.8 (accept the type-identity gap) and §5.9 (cross-package
generics in scope). This document awaits the owner's review.
**Builds on:** Tier A (`2026-07-06-function-generics-tier-a-design.md`, inference and
monomorphization) and Tier B (`2026-07-06-function-generics-tier-b-design.md`, interface
bounds and method calls on `T`). Tier B listed this work as its first deferred item:
"operators on `T` (needs constraint type-sets — a new subsystem)".

## 1. Intent

Goo follows the superset rule (vision decisions, 2026-11-25): a valid Go program is a
valid Goo program with the same meaning. Go generics have had type sets since Go 1.18,
and Goo has none. Today:

- `func double[T int | float64](x T) T` does not parse (`tests/spec/generic_constraint_union.goo`
  has no `.expected.txt` for this reason).
- `interface { ~int | ~string }` does not parse; an interface body holds methods and
  embedded interfaces only (`parser.y` `interface_member`, ~2458).
- `comparable` is not predeclared.
- An operator on a `T` value is **not refused by the type checker**. Measured on main
  `7726ed9f`, 2026-11-28: `func Less[T any](a, b T) bool { return a < b }` and the same with
  `==` type-check clean and then die in codegen with `error: Failed to generate binary
  operation` — for `T = int` as well as for a struct. Go refuses both at the declaration.
  This is the checker-accepts/codegen-dies split that `expression_helpers.c` already names
  twice (~415, ~537) for other operator families.

The concrete driver is the trusted stdlib. `goostd/cmp` (vendored by S0.4, held unshipped in
`goostd/VENDOR.tsv` until "the S1 cmp task ships it") is the first package that needs this:

```go
type Ordered interface {
	~int | ~int8 | ~int16 | ~int32 | ~int64 |
		~uint | ~uint8 | ~uint16 | ~uint32 | ~uint64 | ~uintptr |
		~float32 | ~float64 |
		~string
}
func Less[T Ordered](x, y T) bool { return (isNaN(x) && !isNaN(y)) || x < y }
func isNaN[T Ordered](x T) bool  { return x != x }
func Or[T comparable](vals ...T) T { var zero T; for _, val := range vals { if val != zero { return val } }; return zero }
```

`slices`, `maps` and `sort`'s generic helpers come after `cmp` and need the same subsystem.

## 2. Goals, non-goals, anti-goals

**Goals**
1. Parse type-set constraints with Go's syntax: `~T` terms, `A | B` unions, both inline in a
   type-parameter list (`[T int | float64]`, `[T ~string]`) and as type elements of an
   `interface` declaration, mixed with methods and embedded interfaces.
2. Predeclare `comparable`.
3. Compute the type set of every constraint, and check each type argument against it at
   every call site, inferred or explicit (`F[int](x)` already works).
4. Check every operation on a `T`-typed value in the generic body **once, at the
   declaration**, by Go's rule: the operation is legal only if it is legal for every type in
   `T`'s type set. Operators, conversions `T(x)` and `U(t)`, and untyped constants assigned to
   or combined with a `T` value.
5. Lower those operations in each monomorphized instance with the concrete type.
6. Accept a variadic type-parameter parameter (`vals ...T`).
7. Ship `goostd/cmp` with this, as the proof of done (§7, M6).

**Non-goals (this cut)** — each is refused with a Go-shaped checker diagnostic, never by a
codegen error:
- Generic **types** (`type Box[T any] struct{...}`) and methods on them. Today `type Box[T any]`
  is a syntax error; it stays one.
- Core-type operations on `T`: `range` over a `T`, indexing, slicing, `len`/`cap`/`make` on a
  `T`, composite literals of type `T`, field selectors through a struct-typed type set.
- Constraint type inference (`[S ~[]E, E any]` inferring `E` from `S`). This is what `slices`
  needs, and it is the next tier.
- A type switch on a `T` value, and `any(t).(int)` style assertions on type parameters.
- Type parameters on method declarations (Go has none either).

**Anti-goals** — the work fails if any of these hold, even with every new fixture green:
- Goo accepts a generic body that Go rejects (the instance body is then lowered for types it
  was never checked for). The one recorded exception is the type-identity gap of §5.8, which
  cannot make a body lower for a type outside its set, because the merged types share one
  lowering.
- Goo rejects a Go program in the goal set, or gives it a different meaning.
- Any program that type-checks then fails in codegen. Each new rule ends in a checker
  verdict.
- The monomorphizer grows per-operator special cases that duplicate the checker's rules.

## 3. Constraints

- **Grammar.** Every change to `parser.y` goes through the `goo-grammar` skill;
  `./scripts/grammar-tripwire.sh` must pass before and after, and any change in
  `EXPECTED_SR`/`EXPECTED_RR` follows the skill's justified-delta procedure. Interface bodies
  carry known ASI hazards (comment at `parser.y` ~2440-2457).
- **Diagnostics.** Message text is Go's, verbatim, taken from `go1.27.4` (installed at
  `/usr/local/go/bin/go`). Every new string goes into `catalogue/diagnostics.tsv`
  (`diagnostics-drift-probe`) and goes through `diag_emit` (`diag-format-probe`).
- **Program dump.** `--emit-ast-json` and `--emit-program` must serialise the new nodes and the
  new interface data, deterministically. Update
  `docs/superpowers/specs/2026-09-04-program-dump-format.md`; `program-dump-probe` runs every
  golden fixture through both stages.
- **Gates.** A new probe needs a `--self-test` and a parity-count bump in the same commit.
  The parity count, census and generated targets are derived files; regenerate them.
- **Representation.** The bound already lives in `TYPE_PARAM.constraint` (`types.c` ~500), set
  per group in `declare_function_signature` (`type_checker.c` ~1654-1672) and re-resolved, the
  same way, when an instance is generated (`monomorphize.c` ~129-180). Extend that, do not add
  a parallel channel.

## 4. Approaches considered

### 4.1 What to support

| Approach | Trade-off | Verdict |
|---|---|---|
| Inline unions only (`[T int \| float64]`) | Smallest grammar change. Cannot express `cmp.Ordered`, which needs `~` and a named constraint interface, so it ships nothing in the stdlib. | Rejected |
| A Goo-specific constraint syntax | Free to design. Breaks the superset rule: Go sources would not compile. | Rejected |
| **Go's type sets in full** (terms, unions, `~`, type elements in interfaces, `comparable`) | Largest change; it is what Go programs and the vendored stdlib use. | **Chosen** (owner, 2026-11-28) |

### 4.2 When to check the generic body

| Approach | Trade-off | Verdict |
|---|---|---|
| **Check once at the declaration, against the type set** (Go's model) | Errors appear at the declaration whether or not the function is called; an uncalled bad body is still refused, as in Go. Needs an operator-legality query over a type set. | **Chosen** |
| Check each instance with concrete types (C++-template model) | Reuses the concrete operator checks. Accepts bodies Go rejects until someone calls them, errors point at instances, and the result depends on which instances exist — every anti-goal at once. | Rejected |

### 4.3 How an instance body lowers operators on `T`

Today codegen re-runs `type_check_*` on template expressions during instance generation, with
the checker's type parameters pushed as `TYPE_PARAM` (bound attached) and the concrete binding
held only in `codegen->active_subst`. So each `ValueInfo.goo_type` for a `T` value is a
`TYPE_PARAM`, and `codegen_generate_binary_expr` (`expression_codegen.c` ~1670) dispatches on
its kind and fails. Only four call sites resolve through `active_subst` today
(`codegen_resolve_type`).

| Approach | Trade-off | Verdict |
|---|---|---|
| A. Resolve at each point of use (binary op, conversion, constant, compare) | Local edits. Every new operation site must remember to resolve; a missed site is the codegen-dies bug again. | Rejected |
| **B. Resolve where the `ValueInfo` gets its type** — any `goo_type` that is a `TYPE_PARAM` while `active_subst` is set is replaced by the concrete argument at construction | One choke point; downstream codegen only ever sees concrete types and needs no change. Depends on there being one (or a few) construction points. | **Chosen**, subject to the builder confirming the choke point |
| C. Push concrete types into the checker for instance generation | Instance bodies would type-check as concrete code. Conflicts with Tier B's requirement that the checker sees a bounded `TYPE_PARAM` during instance codegen (method resolution, `monomorphize.c` comment ~150), and mixes concrete and parameter types between a signature and its body. | Fallback only, if B has no choke point |

## 5. Design

### 5.1 Syntax

A **constraint** in a type-parameter list, and a **type element** in an interface body, are:

```
constraint   = type_elem
type_elem    = type_term { "|" type_term }
type_term    = [ "~" ] type
```

- Function type parameters get their own rule (`type_param_group: identifier_list constraint`)
  instead of reusing `func_params`, so `|` and `~` never become legal in ordinary parameter
  lists. The four `FUNC identifier LBRACKET func_params RBRACKET ...` rules (`parser.y`
  ~455-515) switch to it.
- `interface_member` (~2458) gains a type-element alternative. A lone identifier stays the
  embedded-interface form at parse time; whether it names an interface (embedding) or a
  non-interface type (a single-term type element) is the checker's decision, as in Go.
  A term may be any type the grammar accepts in type position: named, qualified (`pkg.T`),
  pointer, slice, map, array, func, chan, struct.
- The lexer already emits `TOKEN_BIT_NOT` for `~` (`lexer.c` ~308) and `BIT_OR` for `|`; no new
  token.
- AST: a constraint node holds a list of terms `{ bool tilde; ASTNode* type; }`.
  `InterfaceTypeNode` (`ast.h` ~787) gains a list of type elements beside `methods`. Both are
  freed in `ast.c` and appear in the AST dump.

### 5.2 Type sets

- `TYPE_INTERFACE` gains a **term set**: a normalised list of `{ bool tilde; Type* type; }`,
  plus a flag for "all types" (no type element) and a flag for "comparable". An interface's
  type set is the intersection of its elements' sets, intersected with the set of types that
  have its methods; a union element's set is the union of its terms' sets (Go spec, "Interface
  types").
- A non-interface constraint `[T int | float64]` or `[T ~string]` is shorthand for
  `interface{ int | float64 }`. Tier B's "type constraint must be an interface" rejection is
  removed; `genb_noniface` in `generics-bound-reject-probe` flips to a positive fixture.
- `comparable` is a predeclared interface whose set is the strictly comparable types.
- Go's restrictions, each with Go's diagnostic:
  - An interface with type elements, or `comparable`, is usable only as a constraint
    (`cannot use type Ordered outside a type constraint: interface contains type constraints`).
  - `~T` requires `T`'s underlying type to be `T` itself.
  - A union cannot contain an interface with methods, nor `comparable`, as a term.
  - Overlapping terms in one union are an error **only when the two terms are textually the
    same type** (see §5.8: today's identity would make `~int | ~int64` overlap and refuse
    `cmp.Ordered` itself).
  The builder takes the exact text for each from `go build` on go1.27.4.

### 5.3 Satisfaction at the call site

`generic_param_constraint` / the bound check (`expression_checker.c` ~3080-3130) runs today
only for bounds with methods. It runs for every non-`any` bound now:

- A concrete type argument `A` satisfies `C` when `A` is in `C`'s type set (a `~T` term
  matches any type whose underlying type is `T`) and has `C`'s methods.
- `comparable`: Go 1.20 "satisfies" rule — a comparable type satisfies it, and so does an
  interface type argument (`cmpok(a, a)` with `a any` compiles in Go 1.27.4).
- A type-parameter argument (a generic calling a generic, which works today) satisfies `C` when
  its own type set is a subset of `C`'s.
- Diagnostics, measured on go1.27.4:
  - `string does not satisfy Number (string missing in ~int | ~float64)`
  - `S does not satisfy comparable` / `[]int does not satisfy comparable`

### 5.4 Operations on a `T` value (checked at the declaration)

One query answers every case: *is operation `op` legal for every type in `T`'s type set?*
An "all types" set (`any`, or methods only) answers no for every operator. Placement: one
function beside the existing operator checks in `expression_helpers.c`, called from
`type_check_arithmetic_op` (~375), `type_check_comparison_op` (~475), unary operators, the
conversion arms in `type_check_call_expr` (~3540-3710) and `type_check_assignment_op` (~714).
Each of those today falls through to a concrete-type rule that does not know `TYPE_PARAM`; the
comparison fallback to `type_compatible` (~674) is what lets `a < b` through now.

| Operation | Legal on `x T` when, for every type in the set | Go diagnostic (go1.27.4) |
|---|---|---|
| `== !=` | strictly comparable, or `T` embeds `comparable` | `invalid operation: a == b (incomparable types in type set)` |
| `< <= > >=` | ordered | `invalid operation: a < b (type parameter T cannot use operator <)` |
| `+` | numeric or string | `invalid operation: operator + not defined on a (variable of type T constrained by C)` |
| `- * /`, unary `-` | numeric | same shape, `operator * not defined on a (...)` |
| `% & \| ^ &^ << >>`, unary `^` | integer | same shape |
| `T(x)` | `x`'s type converts to it | `cannot convert s (variable of type string) to type T: cannot convert string to type int (in T)` |
| `U(t)` | it converts to `U` | Go's `cannot convert` text |
| untyped constant as `T` | the constant is representable in it | `cannot use 1 (untyped int constant) as T value in variable declaration` |

Mixed operands follow Go: both operands must have the same type `T` (or one is an untyped
constant that passes the representability rule). The result type of `a + b` is `T`; of
`a < b`, untyped bool. These rules make `isNaN`'s `x != x` and `Less`'s `x < y` legal under
`Ordered`, and refuse both under `any`.

### 5.5 Codegen (approach B)

- Wherever a `ValueInfo` is constructed with a `goo_type` of kind `TYPE_PARAM` while
  `codegen->active_subst` is set, the concrete argument replaces it (through
  `codegen_resolve_type`, `type_mapping.c` ~9-20). The existing operator, conversion and
  constant lowering then sees `int`, `float64`, `string` or a named type with that underlying
  type, and needs no change.
- A `~T` term means a named type can be the argument (`ok(MyInt(3))`): the instance is
  mangled per concrete named type (`F__MyInt`), as today, and lowering uses its underlying
  type exactly as non-generic code on a `MyInt` does.
- The monomorphizer's worklist and mangling are unchanged.

### 5.6 Variadic `...T`

`Or(0, 3)` fails today with `wrong number of arguments to Or: expected 1, got 2`: the generic
call path does not expand a variadic parameter. Inference unifies each extra argument with `T`
(and a `xs...` spread with `[]T`), then the call lowers like a non-generic variadic call.

### 5.7 Goo-specific types

- `?T` and `!T` may be type arguments. They are in a type set only by an exact (non-`~`) term
  or the "all types" set; their underlying type is not their base, so `?int` does not match
  `~int`. *(Builder's note: my call, from Go's underlying-type rule.)*
- `?T` and `!T` as union **terms** are refused in this cut with a diagnostic. No Go program
  writes them, and their operator sets differ from their bases. *(My call.)*
- `?T` satisfies `comparable` when its base does, matching `type_nullable_bases_comparable`
  (`expression_helpers.c` ~469). *(My call.)*

### 5.8 Type identity: the accepted gap (owner decision, 2026-11-28)

Goo's checker does not keep Go's type identity. `type_equals` (`types.c` ~637-720) returns
true for any two basic types of the same kind and does not compare names, and `type_from_ast`
maps `int` to `TYPE_INT64` and `uint` to `TYPE_UINT64` (`type_checker.c` ~5755-5761).
Measured on main `7726ed9f`: `var b int = a` with `a MyInt`, and `var b int64 = a` with
`a int`, both compile and run; Go refuses both.

**Decision: type sets use today's identity, and the gap is recorded, not fixed here.**
Consequences, all in the accept direction (Goo accepts some programs Go refuses; it never
refuses a valid Go program, and a valid program keeps its meaning):
- An exact term `[T int]` accepts `MyInt` and `int64`. Go accepts only `int`.
- `F[int]` and `F[int64]` may share one instance. The lowering is the same, so behaviour is
  the same; a `%T` print of such a value is a known divergence where it already exists today.
- The overlap rule compares terms as written (§5.2), so `cmp.Ordered` is legal.
- Reject fixtures that depend on name-aware identity are not written. Each such Go-rejected
  case found during the work goes into the design's divergence list, not into a fixture.

Name-aware type identity is a later, separate project. Its scope is wider than generics.

### 5.9 Cross-package generic functions (owner decision: in scope)

No non-main package defines a generic function today, and calling one fails: a package `gen`
with `func Id[T any](x T) T`, called as `gen.Id(4)`, gives `cannot use int64 as T` (measured
on main `7726ed9f`). `goostd/cmp` needs this. The work:
- Type checking: a qualified callee `pkg.F` that is generic goes through the same inference
  and satisfaction path as an unqualified one (`type_check_generic_call_core`,
  `expression_checker.c` ~2864).
- Instantiation: `mono_instantiate` (`monomorphize.c` ~640) mangles with the bare template
  name. Mangle with the package, so `a.F[int]` and `b.F[int]` are distinct symbols.
- Scope: an instance body resolves names in its **own** package's scope, so `cmp.Less` can call
  the unexported `isNaN`. The comptime path (`monomorphize.c` ~920-985) already restores a
  package scope for a package template; reuse that mechanism.
- An exported generic calling an unexported generic of its own package, and a generic from
  one package calling a generic from another, each get a fixture.

### 5.10 `uintptr` (my call)

`cmp.Ordered` names `~uintptr`, and Goo has no `uintptr` (`Unknown type 'uintptr'`). The work
adds it as a predeclared unsigned integer type with the width of a pointer (64 bits on every
target Goo ships), with its conversions and its conformance row. The vendored `cmp.go` is not
edited; that would break the vendoring model.

## 6. What changes, by file

| Area | File(s) | Change |
|---|---|---|
| Grammar | `src/parser/parser.y` | `type_param_group`, `constraint`, `type_elem`, `type_term`; interface type element |
| AST | `include/ast.h`, `src/ast/ast_constructors.c`, `src/ast/ast.c` | constraint/term nodes; `InterfaceTypeNode` type elements; free; dump |
| Types | `include/types.h`, `src/types/types.c` | term set on `TYPE_INTERFACE`; set operations; `comparable` |
| Checker | `src/types/type_checker.c` | constraint resolution (~1654), predeclare `comparable` (~5589, ~5710), outside-constraint rule |
| Checker | `src/types/expression_checker.c` | satisfaction (~3080), variadic generic call (~2864), conversion arms (~3540) |
| Checker | `src/types/expression_helpers.c` | the one type-set legality query and its call sites |
| Codegen | `src/codegen/` (ValueInfo construction) | resolve `TYPE_PARAM` at construction |
| Dump | program-dump spec and emitter | new nodes and interface data |
| Catalogue | `catalogue/diagnostics.tsv` | every new message |
| Cross-package | `src/types/expression_checker.c`, `src/codegen/monomorphize.c` | qualified generic callee; package-qualified mangling; instance body in its own package scope |
| `uintptr` | `src/types/type_checker.c` (~5749-5766), `src/types/types.c`, codegen type mapping | predeclared type |

## 7. Milestones and proof

Each milestone is TDD: its fixtures fail first, then pass. Expected output for every positive
fixture is generated by `go run` on go1.27.4, so each one is a differential check against Go.
Reject fixtures are `tests/golden/reject/*.{goo,err.txt}` with Go's message text.

0. **M0 — `uintptr`** (§5.10). Independent of the rest; may land first.
1. **M1 — Parse.** Grammar and AST; `--emit-ast-json` shows terms and type elements; the
   tripwire passes. Programs with union constraints parse and then fail in the checker with
   a clean diagnostic.
2. **M2 — Type sets and satisfaction.** Term sets, `comparable`, the shorthand, the
   outside-a-constraint rule, call-site satisfaction (inferred and explicit). `genb_noniface`
   flips.
3. **M3 — Body checks.** The legality query and its call sites. `a < b` and `a == b` under
   `any` become checker errors with Go's text (they are codegen errors today). The current
   `generics-reject-probe` cases keep passing.
4. **M4 — Instance lowering.** Approach B. `tests/spec/generic_constraint_union.goo` gets its
   `.expected.txt`; positive fixtures for each operator family, conversions, constants, a `~`
   term with a named type, and a generic calling a generic under `Ordered`.
5. **M5 — Variadic `...T`.**
5b. **M5b — Cross-package generics** (§5.9).
6. **M6 — Ship `cmp`.** Depends on two branches that are not on main on 2026-11-28: gate T-4,
   the stdlib API ratchet (PR #383, `feat/stdlib-api-ratchet`, in the merge queue), and the
   trusted-stdlib plan (draft PR #374, `docs/trusted-stdlib`). M6 starts after #383 merges; if
   the S1 cmp task in that plan has acceptance criteria beyond this section, they apply too.
   The S1 cmp task of `docs/superpowers/plans/2026-11-27-trusted-stdlib-stages-0-1.md`:
   remove the unshipped row from `goostd/VENDOR.tsv`, ship it, and run its upstream tests that
   use only packages Goo has. Each excluded upstream test names the missing package or
   feature. The stdlib API ratchet (gate T-4) floor rises by the `cmp` functions.

Gates touched: `grammar-tripwire`, `generics-reject-probe`, `generics-bound-reject-probe`,
`spec-conformance`, `program-dump-probe`, `diagnostics-drift-probe`, `diag-format-probe`, the
golden suites at -O0 and -O2, the superset ratchet (new L-level passes are recorded), and the
stdlib ratchet at M6. If the type-set code needs a unit suite, it joins `verify-core` with a
self-test.

## 8. Risks

1. **The choke point for approach B may not exist.** If `ValueInfo`s are built in many places,
   B degrades into A. The builder measures this first (count the constructors) and reports
   before M4; C is the fallback.
2. **Checker code re-runs during instance codegen.** Any new checker rule sees `TYPE_PARAM`s
   there too, so it must give the same verdict it gave at the declaration, or an instance fails
   to generate. A test: every positive fixture is compiled at -O0 and -O2.
3. **Grammar conflicts.** A union after an identifier inside `interface {}` and inside `[...]`
   adds states. The tripwire is the stop line.
4. **Untyped constant rules** are the subtlest part of Go's spec here (`T(1<<40)` under a set
   with `int8`). Fixtures take every verdict from go1.27.4, not from reading the spec.
5. **`cmp`'s upstream tests** may import packages Goo lacks (`math`, `slices`, `sort`). M6
   reports the subset that runs; it does not claim the whole file.

## 9. Left to the builder

- The exact AST shape and names, the set-normalisation algorithm, and where the legality query
  lives within `expression_helpers.c`.
- Whether `type_param_list`/`type_param` (used only by `concept`, ~1021) can share the new rule.
- The order of fixtures within a milestone, and whether M5 lands before M4.
