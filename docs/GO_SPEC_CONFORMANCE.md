# Go Spec Conformance Matrix

<!-- spec-conformance:headline:begin -->
**Snapshot:** 2026-12-21, post-v1.0.0 — **90% construct coverage** (54 works / 60 tested constructs, excluding 3 deliberate rejections).
<!-- spec-conformance:headline:end -->

**Method.** One tiny fixture per Go-spec construct under `tests/spec/`,
statuses determined **empirically** (compiled and run against `bin/goo`,
outputs checked against Go semantics), recorded in
`tests/spec/manifest.tsv`, and enforced by the Bazel test `//tests/probes:spec_conformance`
(in `//:verify_core`). The runner is a drift gate: a `works` row that
stops working, a `divergent` row that changes behavior, or an
`absent`/`rejected` row that starts compiling **fails the build** until
this matrix is updated. `bazel test //tests/probes:spec_conformance` checks the headline and the
chapter table against the manifest, and `scripts/run_spec_conformance.sh --write-doc`
regenerates them.

**Reading the number honestly.** This measures *construct coverage*, not
"fraction of real Go programs that compile": real code hits stdlib-surface
walls (see `scripts/check_stdlib_coverage.sh` for the audited stdlib) and
the divergences below before it hits spec walls. The suite covers the
constructs ordinary gofmt-formatted Go uses; it does not (yet) test every
sentence of the spec — rows are added as gaps are found, and the
percentage moves only with evidence.

## Status vocabulary

| Status | Meaning |
|---|---|
| **works** | Go-parity behavior, verified output |
| **divergent** | compiles and runs, behavior differs from Go — pinned, listed below |
| **rejected** | deliberately not in v1 (a decision, with a clean diagnostic where noted) |
| **absent** | a gap: construct missing; failure is incidental, not designed |

## Matrix by chapter (from manifest.tsv — regenerate, don't hand-edit)

<!-- spec-conformance:table:begin -->
| Chapter | works | divergent | rejected | absent | Constructs |
|---|---|---|---|---|---|
| Lexical | 4 | – | – | – | ASI/newlines, raw strings, rune literals, hex escapes |
| Declarations | 7 | – | – | – | grouped var, const+iota, short var, named types, tuple assign, assign and short var with three or more names, blank ident |
| Types | 9 | – | – | 1 | arrays, slices, maps, struct embedding, pointers, closures, interfaces, channels, an interface embedded in a struct (dynamic promotion); **absent:** complex |
| Expressions | 7 | – | – | 1 | keyed/elided composites, type assertions, method values, conversions, conversion to a named non-struct type, shift/div/mod, user variadics; **absent:** method expressions |
| Statements | 15 | 2 | – | – | if-init, for (3 forms), for with init/condition/post OMITTED (all seven combinations), range (slices, string→**runes**, channels), range that assigns with `=`, switch-init + type switch, case lists (`case a, b:`), fallthrough, labels/goto, defer-in-loop, go+select, empty case/default bodies (switch/type-switch/select); **divergent:** named-result defer |
| Builtins | 5 | – | 1 | – | len/cap/make/new/append/delete, copy, panic (exit 2), min/max (Go 1.21, NaN-propagating), clear (Go 1.21, map+slice); **rejected:** recover (clean v1 diagnostic) |
| Generics | 2 | – | – | 2 | `[T any]` inference-only funcs; explicit instantiation `f[T](...)` (single type param — Task C); **absent:** union constraints (P2.10), generic types |
| Packages | 4 | – | 1 | – | shim-package alias imports (`import f "fmt"`, Task B); `io.Writer` with two implementations (`*os.File`, `bytes.Buffer`); multi-file packages (a package is the union of its files); `goo test` (discovers `TestXxx` in `_test` files, synthesizes the entry point, runs them); **rejected:** `init()` — clean diagnostic since the post-v1.0.0 fix (previously compiled but silently never ran) |
| Errors | 1 | – | – | – | (T, error) ↔ !T bridging, e.Error() |
| System | – | – | 1 | – | **rejected:** unsafe (v1 Non-goal) |
<!-- spec-conformance:table:end -->

## Known divergences (pinned by fixtures — changing them fails the gate)

1. **Named-result defer mutation** (`div_named_result_defer`) — a deferred
   function's write to a named result is not reflected in the returned
   value (Go: 6, Goo: 5). Documented in `docs/02-LANGUAGE-SPECIFICATION.md`.
2. **Deferred calls and a panic** (`stmt_defer_on_panic` works,
   `div_panic_in_defer` diverges) — a panic runs the deferred calls of the
   panicking goroutine, innermost first, then the process exits with code 2,
   as in Go. The differences: there is no `recover()`. A panic inside a
   deferred call, during a panic, prints its message and ends the process at
   once, so the remaining deferred calls (an outer `wg.Done()` or
   `mu.Unlock()` included) do not run. `os.Exit`, the deadlock abort, a stack
   overflow and a failed runtime assertion run no deferred call, and
   `GOO_PANIC_ABORT=1` aborts with none. Documented in
   `docs/02-LANGUAGE-SPECIFICATION.md`.

(Resolved: `init()` previously compiled but silently never ran — the matrix
caught it at v1.0.0; it is now a clean compile reject with a positioned
diagnostic, pinned by `pkg_init_func`. Methods named `init` remain legal,
as in Go. Real init support is post-v1.)

## Corrections this matrix has already produced

- **Range over string is RUNE-correct** (`str_range_runes`): yields decoded
  runes with byte-offset indices, exact Go parity. The long-standing
  "string range yields bytes" note (P4-era) was stale — empirical testing
  beats remembered state.
- `copy()` works (an old reject-probe name suggested otherwise); user
  variadic functions (`...int`) work; `const`+`iota` groups work.

## Not measured here

Deliberate v1 rejections are excluded from the denominator (recover,
unsafe — see the roadmap's **v1 Non-goals**). GPU syntax is gated
separately (`gpu-kernel-reject-probe`). The stdlib surface has its own
coverage gate (`check_stdlib_coverage.sh`).
