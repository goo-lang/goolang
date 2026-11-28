# Union Constraints and Type Sets — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Go-style type-set constraints (`~T`, `A | B`, type elements in interfaces, `comparable`) for Goo's function generics, checked at the declaration, lowered per instance, usable across packages, proven by shipping `goostd/cmp`.

**Architecture:** One new module, `src/types/type_sets.{c,h}`, owns the term set of a constraint and every question asked of it (membership, "every type in the set", subset, comparability). The parser produces constraint and type-element nodes; the checker builds term sets from them, checks call sites against them, and asks the module whether each operation on a `T` value is legal. Codegen gets concrete types for `T` values at one choke point, `value_info_new`, so the existing lowering needs no change.

**Tech Stack:** C23, bison (`src/parser/parser.y`), LLVM C API, GNU Make and Bazel (both build `goo`), go1.27.4 at `/usr/local/go/bin/go` as the oracle for expected output and diagnostics.

**Spec:** `docs/superpowers/specs/2026-11-28-union-constraints-design.md` ("the spec"). Section numbers below are the spec's.

## Global Constraints

- Branch per task from the latest `main`, or stack on the previous task's branch; never push to `main`. The controller pushes; implementers do not.
- Commit with `git -c commit.gpgsign=false commit`. Conventional commits. Add files by name, never `git add -A`.
- TDD: every fixture or unit check is written first and seen to FAIL for the stated reason before the code changes.
- `make lexer`, `make test-golden`, `make test-golden-o2`, `make test-golden-reject` pass after each task; `make verify-core` before each push (the pre-push hook runs it too). Read real exit statuses, never through a pipe.
- C23, `-Werror -Wpedantic`. A different local compiler may warn where CI does not; `make WERROR=` only to read the warning, never to commit past it.
- Any edit to `src/parser/parser.y`, `src/parser/lexer_bridge.c` or lexer token emission: load the `goo-grammar` skill first. `./scripts/grammar-tripwire.sh` passes before and after (baseline `EXPECTED_SR=27`, `EXPECTED_RR=0`); any delta follows the skill's justified-delta procedure.
- Accept goldens are never hand-written: every `examples/*.expected.txt` comes from `scripts/go_expected.sh` (Task 1) on go1.27.4.
- Diagnostic text is Go's, verbatim, taken from `go build` on go1.27.4. Every new message goes through `diag_emit` and into `catalogue/diagnostics.tsv` (`LC_ALL=C python3 scripts/extract_diagnostics.py > catalogue/diagnostics.tsv`).
- Type identity stays as it is (spec §5.8). Do not write a reject fixture whose verdict depends on name-aware identity (for example `[T int]` refusing `MyInt`); add such a case to the spec's §5.8 list instead.
- A new gate needs, in the same commit: a self-test (a `goo_check_expect(n)` row count for a unit binary), its place in verify-core, the parity update (a line in `tools/parity-gates.txt`, or a bump of `tools/parity-gate-count.txt` if the list has not merged yet), and a regenerated census (`LC_ALL=C ./tools/probe_census.sh > tests/probes/census.txt`, then `python3 tools/gen_probe_targets.py tests/probes/census.txt > tests/probes/generated.bzl`).
- A new `.c` file goes into BOTH builds: `GOO_TYPES_SRCS` (Makefile:129) and the `frontend` target in `src/types/BUILD`.
- Kill only PIDs you started; never `pkill -f` or `killall` (shared machine). No downloads.

## Review Focus

1. **A generic function that nothing calls** must still be refused when its body is illegal for its type set (Go checks the declaration). Pinned in Task 6, Step 1 (`generic_union_uncalled_reject`).
2. **An untyped constant mixed with a `T` operand** (`x + 1` under a set that holds `string`): Go refuses it; a type-set check that looks only at the operator would accept it. Pinned in Task 6, Step 1 (`generic_union_const_mix_reject`).
3. **An operator on `T` reached through a pointer or a slice element** (`*p < *q`, `xs[0] + xs[1]`): the operand's type is `T` after a dereference, not at a variable load. Pinned in Task 6, Step 1 and Task 7, Step 1 (`generic_union_deref_ops`).
4. **A constraint built from other constraints** (`type Number interface{ Integer | Float }`, where `Integer` and `Float` are method-free constraint interfaces): Go allows them as union terms; a rule that refuses every interface term breaks this. Pinned in Task 4, Step 1 (`generic_union_nested_constraint`).
5. **The same instance at -O0 and -O2, and in the program dump**: an instance body re-checked during codegen must give the declaration's verdict, and the new interface data must dump deterministically. Pinned by `test-golden-o2` and `program-dump-probe`, which run every new `examples/` fixture; Task 7, Step 5 reads both explicitly.

---

### Task 1: `uintptr`, and the Go-oracle helper (spec §5.10, M0)

**Files:**
- Create: `scripts/go_expected.sh`, `examples/uintptr_probe.goo`, `examples/uintptr_probe.expected.txt`
- Modify: `src/types/type_checker.c` (predeclared type table ~5749-5766), the conformance row file that lists predeclared types (find it with `grep -rln 'uint64' tests/spec | head` after a positive control on `int64`)

**Interfaces:**
- Produces: `scripts/go_expected.sh <fixture.goo> [<dir>...]`. Copies the fixture into a fresh `mktemp -d` directory as `main.go` with a `go.mod` (`module x`, `go 1.27`), copies each `<dir>` beside it (for local packages), runs `go run .`, and writes stdout to `<fixture>.expected.txt`. Exits non-zero, and writes nothing, when `go` is missing or the program fails. `--reject` mode runs `go build` and prints the error lines instead. Not a gate (CI may lack Go); every later task uses it.
- Produces: `uintptr` resolves to an unsigned 64-bit integer type, with the conversions every other unsigned integer has.

- [ ] **Step 1: Write `examples/uintptr_probe.goo`:** declare `var p uintptr = 3`, convert to and from `uint64` and `int`, do `+`, `<<`, `%`, compare, and print each result with `fmt.Println`.
- [ ] **Step 2: Write `scripts/go_expected.sh`; run it on the fixture.** Expected: the `.expected.txt` file is written from Go's output.
- [ ] **Step 3: Run `./bin/goo run examples/uintptr_probe.goo`.** Expected: FAIL, `Unknown type 'uintptr'`.
- [ ] **Step 4: Add `uintptr` to the predeclared table** with the same kind as `uint64` (identity stays per §5.8). Add its conformance row.
- [ ] **Step 5: Run `make test-golden` and `make test-golden-o2`.** Expected: PASS with the new fixture counted.
- [ ] **Step 6: Commit** `feat(types): predeclare uintptr`.

### Task 2: Parse constraints and interface type elements (spec §5.1, M1)

**Files:**
- Modify: `src/parser/parser.y` (function type-parameter rules ~455-515, `interface_member` ~2458), `include/ast.h` (`FuncDeclNode.type_params` ~322-340, `InterfaceTypeNode` ~787-792), `src/ast/ast_constructors.c` (~1175), `src/ast/ast.c` (free), the AST JSON emitter (find with `grep -rn 'emit-ast-json' src/compiler/goo.c`), `docs/superpowers/specs/2026-09-04-program-dump-format.md`
- Test: `tests/golden/reject/generic_union_parse_only.{goo,err.txt}`

**Interfaces:**
- Produces: AST node kind `AST_TYPE_TERM` with `bool tilde; ASTNode* type;` and kind `AST_TYPE_UNION` with `ASTNode* terms` (a `next`-chained list of `AST_TYPE_TERM`). A one-term constraint without `~` stays the plain type node it is today, so `[T any]` and `[T Stringer]` keep their current AST.
- Produces: `InterfaceTypeNode.type_elems`, a `next`-chained list of `AST_TYPE_UNION` / `AST_TYPE_TERM` nodes, beside `methods`. A lone identifier in an interface body stays an embedded-interface member at parse time (the checker decides, Task 4).
- Produces: a `type_param_group` rule (identifier list, then a constraint) used only by the four `FUNC identifier LBRACKET ... RBRACKET` rules. Ordinary parameter lists do not accept `|` or `~`.
- Produces: `--emit-ast-json` prints both node kinds (`"kind":"type_term"`, `"tilde"`, `"type"`; `"kind":"type_union"`, `"terms"`) and the interface's `"type_elems"` array.

- [ ] **Step 1: Load the `goo-grammar` skill. Run `./scripts/grammar-tripwire.sh`.** Expected: PASS at 27/0. Record the output.
- [ ] **Step 2: Write `tests/golden/reject/generic_union_parse_only.goo`:** `type Number interface { ~int | ~float64 }`, `func double[T int | float64](x T) T { return x + x }`, `func id[T ~string](x T) T { return x }` and a `main` that calls none of them. `.err.txt`: the checker diagnostic you add in Step 5 (it names the constraint). Run `make test-golden-reject`. Expected: FAIL, the stderr is `syntax error, unexpected '|'`.
- [ ] **Step 3: Add the AST nodes, constructors, frees and JSON emission.**
- [ ] **Step 4: Add the grammar rules.** Run the tripwire. Expected: PASS, or a delta justified per the skill and recorded in the commit message.
- [ ] **Step 5: In the checker, refuse a constraint or interface that holds a term or union** with `type sets are not supported yet` at the term's position (a temporary message that Task 4 removes). Regenerate `catalogue/diagnostics.tsv` so `diagnostics-drift-probe` stays green; Task 4 regenerates it again after the removal. Run Step 2 again. Expected: PASS.
- [ ] **Step 6: Check the dump:** `./bin/goo --emit-ast-json tests/golden/reject/generic_union_parse_only.goo` shows each term with its `tilde` flag; run it twice and `cmp` the outputs. Update the dump-format spec with the two node kinds and `type_elems`.
- [ ] **Step 7: Run `make test-golden`, `make test-golden-o2`, `make program-dump-probe`, `make diag-format-probe`.** Expected: PASS, no existing fixture changes.
- [ ] **Step 8: Commit** `feat(parser): parse type-set constraints and interface type elements`.

### Task 3: The type-set module (spec §5.2, the representation)

**Files:**
- Create: `include/type_sets.h`, `src/types/type_sets.c`, `tests/unit/types/type_sets_test.c`
- Modify: `include/types.h` (interface struct ~188-196), `Makefile` (`GOO_TYPES_SRCS` :129, a `type_sets_test` / `type-sets-test` pair modelled on `release_decision_test` :5303-5308, the verify-core list ~3464), `src/types/BUILD` (`frontend` srcs), `tests/unit/types/BUILD` (`goo_cc_test` modelled on `release_decision_test`), the parity list and census

**Interfaces:**
- Produces, in `include/types.h`, inside the interface struct:
  ```c
  struct TypeTerm* terms;   // NULL with term_count 0 when the set is "all types"
  size_t term_count;
  bool has_type_elems;      // false: the set is every type that has the methods
  bool is_comparable;       // embeds `comparable`, or is `comparable`
  ```
- Produces, in `include/type_sets.h`:
  ```c
  typedef struct TypeTerm { bool tilde; Type* type; } TypeTerm;
  typedef bool (*TypeSetPred)(const Type* t);

  // Builds `interface{ terms... }` with no methods; normalises (drops exact
  // duplicates, keeps written order otherwise).
  Type* type_set_union(const TypeTerm* terms, size_t n);
  // The intersection of two constraints' term sets (embedding, §5.2).
  Type* type_set_intersect(const Type* a, const Type* b);
  // Membership of a concrete type: exact term -> type_equals; ~term -> type_equals
  // on t or on t's underlying type. Methods are NOT checked here.
  bool type_set_contains(const Type* constraint, const Type* t);
  // "For every type in the set, pred holds." An all-types set answers false.
  bool type_set_all(const Type* constraint, TypeSetPred pred);
  // Every type in sub's set is in super's set (generic-calls-generic, §5.3).
  bool type_set_is_subset(const Type* sub, const Type* super);
  // `==` is legal on a T with this constraint.
  bool type_set_comparable(const Type* constraint);
  // The predeclared `comparable` constraint (one shared instance).
  Type* type_set_comparable_iface(void);
  ```
- Membership follows §5.8: identity is today's `type_equals`. The underlying type of a named type is the type it wraps; for a basic kind it is the type itself.

- [ ] **Step 1: Write `tests/unit/types/type_sets_test.c`** with `goo_check_expect(n)` rows, each a `goo_check` on one fact:
  - `type_set_contains(~int|~string, MyInt)` true; `(~int|~string, float64)` false; `(int, int)` true.
  - `type_set_all(~int|~float64, type_is_numeric)` true; `(~int|~string, type_is_numeric)` false; all-types set with any pred false.
  - `type_set_union` of `int, int, string` has `term_count == 2`.
  - `type_set_intersect(~int|~string, ~string|~float64)` contains `string` and not `int`.
  - `type_set_is_subset(~int, ~int|~string)` true; reversed false.
  - `type_set_comparable(comparable)` true; `(any)` false; `(~int|~string)` true; `(~[]int)` false.
- [ ] **Step 2: Wire the test in both builds; run `make type-sets-test`.** Expected: FAIL to link (functions not defined).
- [ ] **Step 3: Implement the module.** Run `make type-sets-test` and `bazel test //tests/unit/types:type_sets_test -- -//.claude/...`. Expected: PASS, the row count equal to `goo_check_expect`.
- [ ] **Step 4: Teeth:** in a scratch copy, make `type_set_contains` ignore `tilde`; run the test. Expected: at least one row FAILS. Discard the copy.
- [ ] **Step 5: Add the gate to verify-core, the parity list and the census; run `make verify-core`.** Commit `feat(types): add the type-set module`.

### Task 4: Constraint resolution and declaration rules (spec §5.2, M2 part 1)

**Files:**
- Modify: `src/types/type_checker.c` (constraint resolution ~1654-1672, predeclared `any` ~5589 and ~5710), `src/codegen/monomorphize.c` (bound re-resolution ~150-170 must use the same function), `tests/probes/src/generics-bound-reject-probe/genb_noniface.goo` and its Makefile row (~3759)
- Test: `examples/generic_union_constraints.goo`, `examples/generic_union_nested_constraint.goo`, reject fixtures `generic_union_outside_constraint`, `generic_union_tilde_named`, `generic_union_method_term`, `generic_union_dup_term`

**Interfaces:**
- Consumes: the AST of Task 2, `type_set_union`, `type_set_intersect`, `type_set_comparable_iface` (Task 3).
- Produces: `Type* resolve_constraint(TypeChecker* checker, ASTNode* constraint)` in `type_checker.c`, the ONE function both `declare_function_signature` and `codegen_generate_function_instance` call to turn a constraint node into a constraint `Type*`. A non-interface constraint (`int`, `int | float64`, `~string`) becomes a method-free interface with terms. An interface's type elements become its term set; embedded interfaces intersect.
- Produces: `comparable` resolves to `type_set_comparable_iface()` wherever `any` resolves today.

- [ ] **Step 1: Write the fixtures.** `generic_union_constraints.goo`: one function per constraint shape (inline union, inline `~string`, named interface with terms, a named interface with terms AND a method, `comparable`), each called once and printing its result. `generic_union_nested_constraint.goo`: `type Integer interface{ ~int | ~int64 }`, `type Float interface{ ~float64 }`, `type Number interface{ Integer | Float }`, a function on `Number`. Expected output from `scripts/go_expected.sh`. Reject fixture `generic_union_nullable_term` (spec §5.7, Goo-only, so no Go oracle): `interface{ ?int | string }` refused with `nullable and error-union types cannot be union terms` at the term. Reject fixtures with Go's text: `var v Ordered` (`cannot use type Ordered outside a type constraint: interface contains type constraints`); `~MyInt` (Go's text for a `~` on a named type); `Stringer | int` with `Stringer` holding a method (Go's text); `int | int` (Go's overlap text). Take each `.err.txt` from `scripts/go_expected.sh --reject`.
- [ ] **Step 2: Run the golden and reject suites.** Expected: the new fixtures FAIL with `type sets are not supported yet`.
- [ ] **Step 3: Implement `resolve_constraint`, `comparable`, the four rules, and remove the Task 2 temporary message and Tier B's `type constraint must be an interface`.** The overlap rule compares terms as written (§5.2), so `cmp.Ordered`'s `~int | ~int64` is legal.
- [ ] **Step 4: Flip `genb_noniface`:** it compiles now. Move it from the reject probe to a positive row (or replace its row with the inline-union case Go accepts) and say why in the Makefile comment.
- [ ] **Step 5: Run the suites, `make generics-bound-reject-probe`, `make generics-reject-probe`, `make diagnostics-drift-probe` after regenerating the catalogue.** Expected: PASS. A positive fixture whose body uses an operator still fails in codegen; that is Task 7. Keep this task's positive fixtures to calls and returns only.
- [ ] **Step 6: Commit** `feat(types): resolve type-set constraints and comparable`.

### Task 5: Call-site satisfaction (spec §5.3, M2 part 2)

**Files:**
- Modify: `src/types/expression_checker.c` (bound check ~3080-3130, `generic_param_constraint` ~2641, `interface_covers` ~2693)
- Test: reject fixtures `generic_union_not_in_set`, `generic_union_not_comparable_struct`, `generic_union_not_comparable_slice`; positive `examples/generic_union_satisfy.goo`

**Interfaces:**
- Consumes: `type_set_contains`, `type_set_is_subset`, `type_set_comparable` (Task 3), `resolve_constraint` (Task 4).
- Produces: the bound check runs for every constraint that is not the all-types, method-free `any`. A concrete argument needs set membership AND the methods. A type-parameter argument needs `type_set_is_subset` AND method coverage. `comparable` uses Go's "satisfies" rule: an interface type argument satisfies it. A `?T` argument is in a set only through an exact term or the all-types set, and satisfies `comparable` when its base does (spec §5.7, `type_nullable_bases_comparable`, `expression_helpers.c` ~469).

- [ ] **Step 1: Write the fixtures.** Reject (Go's text, measured in the spec): `ok("s")` under `Number` → `string does not satisfy Number (string missing in ~int | ~float64)`; `cmpok(S{}, S{})` with `S` holding a slice field → `S does not satisfy comparable`; `cmpok([]int{}, []int{})` → `[]int does not satisfy comparable`. Positive (spec §5.7, Goo-only; expected output written from the rule, not from Go, and the fixture's header comment says so): `?int` passed to `[T comparable]`, and `?int` refused by `[T ~int]` as a reject fixture `generic_union_nullable_tilde` with the Step 3 not-in-set text. Positive: `ok(MyInt(3))` under `~int | ~float64`, an explicit `F[int](3)`, a generic calling a generic under a narrower constraint, `cmpok(a, a)` with `a any`.
- [ ] **Step 2: Run the suites.** Expected: the rejects FAIL (accepted today); the positives pass or fail per today's codegen limits (record which).
- [ ] **Step 3: Implement the check for both the inferred and the explicit path** (`type_check_generic_call` :3183 and `type_check_generic_call_explicit` :3210 share the core :2864; put the check there once).
- [ ] **Step 4: Run the suites and both generics probes.** Expected: PASS.
- [ ] **Step 5: Commit** `feat(types): check type arguments against type sets`.

### Task 6: Operations on a `T` value, checked at the declaration (spec §5.4, M3)

**Files:**
- Modify: `src/types/expression_helpers.c` (`type_check_arithmetic_op` ~375, `type_check_comparison_op` ~475 and its `type_compatible` fallback ~674, `type_check_assignment_op` ~714, unary operators), `src/types/expression_checker.c` (conversion arms ~3540-3710; the unary-op checker)
- Test: reject fixtures `generic_union_lt_any`, `generic_union_eq_any`, `generic_union_mul_ordered`, `generic_union_plus_any`, `generic_union_conv`, `generic_union_const`, `generic_union_uncalled_reject`, `generic_union_const_mix_reject`

**Interfaces:**
- Consumes: `type_set_all`, `type_set_comparable` (Task 3).
- Produces: `bool type_param_allows_op(const Type* tp, TokenType op, bool unary)` in `expression_helpers.c`: the §5.4 table as one function. Each operator check calls it first when an operand is `TYPE_PARAM`, and returns the operand type `T` (or untyped bool for a comparison) when it allows the operator.
- Produces: `bool type_param_allows_conversion(const Type* from, const Type* to)` for `T(x)` and `U(t)`, and `bool type_param_const_representable(const Type* tp, const ConstValue* c)` (use the checker's existing constant type; find it with `grep -n 'representable' src/types/*.c`) for untyped constants.

- [ ] **Step 1: Write the reject fixtures with Go's text** (spec §5.4 table, measured): `a < b` under `any` → `invalid operation: a < b (type parameter T cannot use operator <)`; `a == b` under `any` → `invalid operation: a == b (incomparable types in type set)`; `a * b` under `~int | ~string` → `invalid operation: operator * not defined on a (variable of type T constrained by Ordered)`; `a + a` under `any` → `... constrained by any)`; `T(s)` under `~int | ~float64` → `cannot convert s (variable of type string) to type T: cannot convert string to type int (in T)`; `var x T = 1` under `~int | ~string` → `cannot use 1 (untyped int constant) as T value in variable declaration`. `generic_union_uncalled_reject`: the `<` case in a function that `main` never calls. `generic_union_const_mix_reject`: `x + 1` under `~int | ~string`, `.err.txt` from `scripts/go_expected.sh --reject`.
- [ ] **Step 2: Run `make test-golden-reject`.** Expected: each FAILS; the `<` and `==` cases die with `Failed to generate binary operation` (a codegen error), the rest with today's concrete-type messages.
- [ ] **Step 3: Implement the three functions and their call sites.**
- [ ] **Step 4: Run all suites and `make generics-reject-probe` (its `gen_opaque_op` case must still be refused, now with Go's text; update its expected substring if the Makefile row names the old text).** Expected: PASS.
- [ ] **Step 5: Teeth:** in a scratch copy, make `type_param_allows_op` return true for `TOKEN_LT`; run `make test-golden-reject`. Expected: `generic_union_lt_any` FAILS. Discard the copy.
- [ ] **Step 6: Regenerate the catalogue; run `make diagnostics-drift-probe` and `make diag-format-probe`.** Commit `feat(types): check operations on type parameters against the type set`.

### Task 7: Lower operations in each instance (spec §4.3 approach B, §5.5, M4)

**Files:**
- Modify: `src/codegen/codegen.c` (`value_info_new` :611), `src/codegen/monomorphize.c` (`codegen_generate_function_instance` ~129-200, where `active_subst` is installed), `include/codegen.h`, the direct `xmalloc(sizeof(ValueInfo))` sites (`src/codegen/lowlevel_codegen.c` :120 :195 :243 :280 :317 :384 :445, `src/codegen/call_codegen.c` :3726 :4924)
- Test: `examples/generic_union_ops.goo`, `examples/generic_union_deref_ops.goo`, `examples/generic_union_named_arg.goo`, `tests/spec/generic_constraint_union.expected.txt`

**Interfaces:**
- Consumes: `codegen_resolve_type` (`src/codegen/type_mapping.c` ~9-20).
- Produces: `void codegen_install_subst(CodeGenerator* cg, Type** args, size_t n)`, the only writer of `cg->active_subst` / `active_subst_n`. It also records the substitution that `value_info_new` reads.
- Produces: `value_info_new` replaces a `goo_type` of kind `TYPE_PARAM` with its concrete argument whenever a substitution is installed. The nine direct allocations become `value_info_new` calls, so no `ValueInfo` escapes the rule. `value_info_new` has no `CodeGenerator*` parameter; the recorded substitution is a file-static in `codegen.c` that only `codegen_install_subst` writes, documented at both sites, because adding a parameter would touch 152 call sites.

- [ ] **Step 1: Write the fixtures** (expected output from `scripts/go_expected.sh`). `generic_union_ops.goo`: under `Ordered`, `Less`, `Max`, `isNaN` (`x != x`) on `int`, `float64` including a NaN, and `string`; under `~int | ~float64`, `+ - * /` and unary `-`; under `~int`, `% & | ^ << >>`; `T(x)` from `int`; `var zero T`; `T(2) * x`. `generic_union_deref_ops.goo`: `*p < *q` and `xs[0] + xs[1]` with `p, q *T` and `xs []T`. `generic_union_named_arg.goo`: a `~int` function called with `type Celsius int`, printing the result with `%v`. For `tests/spec/generic_constraint_union.goo`, generate its `.expected.txt` the same way.
- [ ] **Step 2: Run `make test-golden`.** Expected: the new fixtures FAIL with `Failed to generate binary operation` (measured on main for `[T any]` with `T = int`).
- [ ] **Step 3: Count the choke point first.** `grep -rn 'xmalloc(sizeof(ValueInfo))' src/codegen` must list exactly the nine sites above plus `value_info_new` itself. If there are more, convert them too and list them in the commit message; if a site cannot use `value_info_new`, stop and report (spec risk 1, fallback approach C).
- [ ] **Step 4: Implement `codegen_install_subst`, the resolution in `value_info_new`, and the nine conversions.** Restore the previous substitution on every return path of `codegen_generate_function_instance`, as `active_subst` is restored today.
- [ ] **Step 5: Run `make test-golden`, `make test-golden-o2`, `make test-golden-reject`, `make program-dump-probe`, `make spec-conformance`, and `make lanes-monomorphize-ir-pin` and `make comptime-generic-compose-ir-pin`.** Expected: PASS; the two IR pins unchanged (no existing generic body changes its IR).
- [ ] **Step 6: Run `GOO_ARC_DEBUG=1 ./bin/goo -o /dev/null examples/generic_union_ops.goo` and `valgrind --error-exitcode=1` on the built binary.** Expected: 0 valgrind errors; record the release verdicts of the instance locals in the commit message (ARC sees concrete types now, so verdicts may change).
- [ ] **Step 7: Commit** `feat(codegen): lower operations on type parameters with the concrete type`.

### Task 8: Variadic `...T` (spec §5.6, M5)

**Files:**
- Modify: `src/types/expression_checker.c` (`type_check_generic_call_core` ~2864), `src/types/types.c` (`unify_types` :766 if the variadic element needs it), the generic-call codegen path in `src/codegen/call_codegen.c`
- Test: `examples/generic_union_variadic.goo`

**Interfaces:**
- Consumes: the non-generic variadic call path (find it with `grep -n 'is_variadic' src/types/expression_checker.c`).
- Produces: a generic call with a variadic `...T` parameter unifies each extra argument with `T`, and a `xs...` spread with `[]T`; zero extra arguments leave `T` to the other parameters (and an uninferable `T` keeps today's `cannot infer` error).

- [ ] **Step 1: Write the fixture:** Go's `cmp.Or` body as `Or[T comparable](vals ...T) T`, called with `Or(0, 3)`, `Or("", "a", "b")`, `Or(xs...)`, and `Or[int]()` (explicit, zero values). Expected output from `scripts/go_expected.sh`.
- [ ] **Step 2: Run it.** Expected: FAIL, `wrong number of arguments to Or: expected 1, got 2`.
- [ ] **Step 3: Implement inference and lowering.**
- [ ] **Step 4: Run all golden suites.** Expected: PASS. Commit `feat(types): infer and lower variadic type-parameter parameters`.

### Task 9: Cross-package generic functions (spec §5.9, M5b)

**Files:**
- Modify: `src/types/expression_checker.c` (qualified callee in the generic-call dispatch ~4304), `src/codegen/monomorphize.c` (`mono_instantiate` ~640, `codegen_mangle_instance` ~85, the package-scope restore of the comptime path ~920-985), `src/codegen/call_codegen.c` (`codegen_call_ident_callee` and its selector-callee counterpart)
- Test: `examples/generic_pkg_probe.goo` with package directory `examples/genpkg/` (two packages: `genpkg/a` and `genpkg/b`)

**Interfaces:**
- Consumes: the package scope switch the comptime path uses (`monomorphize.c` ~920-985).
- Produces: `codegen_mangle_instance` includes the template's package path, so `a.Max[int]` and `b.Max[int]` are distinct symbols. An instance body type-checks and lowers in its own package's scope.

- [ ] **Step 1: Write the fixture.** `genpkg/a`: exported `Max[T Ordered]` that calls the unexported `isNaN[T Ordered]`, and its own `Ordered`. `genpkg/b`: an exported generic `Max` with the same name and a different body, and an exported generic that calls `a.Max`. `main` calls `a.Max(1, 2)`, `b.Max(1, 2)`, `a.Max("x", "y")` and `b`'s caller. Expected output from `scripts/go_expected.sh examples/generic_pkg_probe.goo examples/genpkg`.
- [ ] **Step 2: Run it.** Expected: FAIL, `cannot use int64 as T` (measured on main for a one-package version).
- [ ] **Step 3: Implement the qualified callee, the mangling, and the scope switch.**
- [ ] **Step 4: Run all golden suites, `make program-dump-probe` and `make dead-package-code-probe`.** Expected: PASS; check with `nm` that the binary holds two distinct `Max` instances for `int`.
- [ ] **Step 5: Commit** `feat(generics): call generic functions across packages`.

### Task 10: Ship `goostd/cmp` (spec M6)

**Precondition:** PR #383 (`feat/stdlib-api-ratchet`, gate T-4) is merged, so `goostd/cmp` and its `VENDOR.tsv` rows are on `main`. Read the S1 cmp task in `docs/superpowers/plans/2026-11-27-trusted-stdlib-stages-0-1.md` (branch `docs/trusted-stdlib`, draft PR #374); its acceptance criteria apply in addition to these steps.

**Files:**
- Modify: `goostd/VENDOR.tsv` (remove the `unshipped` row for `cmp`), the ship list read by `scripts/goostd_pkg_dirs.sh`, `tests/stdlib/goostd-packages.txt`, the stdlib ratchet floor, CLAUDE.md "Stdlib model" (one line: `cmp` ships)
- Test: `goostd/cmp/cmp_test.go` (upstream, vendored by the tool) under `goo test`, and `examples/stdlib_cmp_probe.goo`

**Interfaces:**
- Consumes: everything above. `cmp.go` is not edited (spec §5.10).

- [ ] **Step 1: Write `examples/stdlib_cmp_probe.goo`:** `cmp.Compare`, `cmp.Less` on `int`, `float64` (with NaN and -0), `string`, and a named `~int` type; `cmp.Or` on strings. Expected output from `scripts/go_expected.sh`.
- [ ] **Step 2: Run it.** Expected: FAIL (the package is unshipped, or a remaining gap; record which).
- [ ] **Step 3: Ship the package; fix any remaining gap within this plan's scope.** A gap outside the scope (spec §2 non-goals) stops the task with a report.
- [ ] **Step 4: Run `goo test goostd/cmp`.** For each upstream test that fails or does not compile because of a missing package or feature, exclude it in the way the trusted-stdlib plan defines, and list it with the missing package or feature in the commit message. Expected: every remaining test passes.
- [ ] **Step 5: Run the stdlib coverage check and the API ratchet; raise the floor by the `cmp` functions that are now covered.** Run `make verify-core`.
- [ ] **Step 6: Commit** `feat(stdlib): ship cmp`.

---

## After this plan

- Name-aware type identity (spec §5.8), its own design.
- Constraint type inference (`[S ~[]E, E any]`) and core-type operations, which `slices` and `maps` need.
- Generic types (`type Box[T any]`).
