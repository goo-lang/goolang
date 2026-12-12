# ADR 0008 — Goo-0: the smallest Goo subset that compiles itself

Date: 2026-12-12
Status: **accepted** (2026-12-12), with the kill date and memory budget
below. Design only, no code.

## Context

Self-hosting (docs/SELF_HOSTING_ASSESSMENT.md, M5 and M6) is unstarted. The
draft Haskell/Zig plan's merged Phase 0 (`--emit-ast-json`, `--emit-program`,
`scripts/frontend_diff.sh`) can check any replacement front end against the C
one. We want the smallest language a compiler can be written in and still
compile itself.

## Decision

**Goo-0 restricts the self-hosted compiler's own source. It is not a new
language:** every Goo-0 program is a Go program.

- **The language** is defined in
  docs/superpowers/specs/2026-12-12-goo0-language.md. It is closed under
  self-compilation: anything the compiler's source uses, the compiler must
  implement, so it has no library that is not itself Goo-0, neither `fmt`
  nor any `goostd` package.
- **In:** `int`, `byte`, `bool`, `string`, `[]T`, named structs, pointers to
  them made only by `&S{...}`; `if`, `for`, expression `switch`; top-level
  functions with multiple results; `len`, `append`, `make`. I/O is five
  primitive forms of `os` (`ReadFile`, `WriteFile`, `Args`, `Exit`, and
  `Stdout`/`Stderr.Write`), and `error` is only compared with `nil`.
- **Out:** maps (a symbol table is an `[]int` hash array over a slice of
  structs, since `GooMapSV` is a linked list searched linearly,
  src/runtime/runtime.c:1199-1300), methods, interfaces, closures, enums and
  `match`, `range`, `&x` on a variable, package-level `var`, and every other
  Go or Goo feature.
- **Bootstrap:** the C compiler is stage 0 and the oracle. Stage 1 emits
  textual LLVM IR, linked by `clang` against `lib/libgoo_runtime.a`.
- **Memory:** stage 1 runs once and never frees (`GOO_ARC_RELEASE=0`). Its
  self-compile must stay under 200 MB peak RSS, checked by a gate.
- **Coexistence:** Goo-0 runs beside the Haskell/Zig plan as one more
  producer for its Phase 0 gates. Neither retires C code before a fixpoint.

## Alternatives considered

| Option | Pros | Cons |
|---|---|---|
| Goo-0 with maps, methods and enums | Shorter compiler source | Linear-time maps; method-set locals that ARC never releases; more of the checker to self-host |
| Haskell/Zig plan only | Mature host languages | Goo never builds Goo |
| Full stage-1 compiler, gated only at the end | One big step | No gate until the end; nothing localizes a failure |

## Consequences

### Positive
- The C compiler already compiles and gates the whole subset.
- Every stage is diffed against the C compiler before C code is retired.

### Negative
- More verbose compiler source: hand-written hash tables, and `switch` on
  int tags.

### Risks
- **Scope creep:** a reject gate refuses every construct outside the subset,
  and every import other than `"os"`.
- **Two wrong compilers agreeing:** stage 1's output is diffed against stage
  0's over all fixtures at -O0 and -O2, not only `cmp s2 s3`.
- **Kill date:** if the walking skeleton and the lexer gate are not green by
  2027-02-28, stop and revisit this ADR.

## Plan

A walking skeleton (a Goo-0 program writes a `.ll` that `clang` links and
runs), then lexer, parser, checker, emitter and the fixpoint, each gated by a
differential against the C compiler.

## References
- docs/SELF_HOSTING_ASSESSMENT.md
- docs/superpowers/plans/2026-09-04-haskell-zig-strangler-plan.md
- ADR 0002 (ARC)
