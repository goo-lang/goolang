# Goo-0 stage 1: the emitter, and the fixpoint

Date: 2026-12-14. Status: proposed, for review before any emitter code.
Follows ADR 0008 (docs/adr/0008-goo0-smallest-subset-that-compiles-itself.md) and the Stage 1 section
of docs/superpowers/specs/2026-12-12-goo0-language.md.

## Where we are

Stage 1 (`stage1/`, written in Goo-0) lexes, parses and type-checks itself.
Each stage is measured against Go's own front end, line for line:
go/scanner, go/parser and go/types. The emitter is the first stage that has
no Go oracle. This plan says what measures it instead, and in what order to
build it.

## What the emitter produces

`stage1 emit FILE...` checks the package as `types` does, then writes
textual LLVM IR to stdout. Stage 1 does not link: Goo-0 has no way to run a
process. The gate links the IR with clang against `lib/libgoo_runtime.a`,
which is the link line `bin/goo` uses (src/codegen/codegen.c:2186-2236).

The IR is unoptimised. The gate builds each program at both -O0 and -O2.
IR that only works unoptimised, such as IR with undefined behaviour or a
wrong `nsw`/`inbounds` flag, then shows up as a behaviour difference at
-O2.

The IR must be byte-for-byte deterministic. The fixpoint compares it.

## The check: three verdicts on every program

Go has no reference for this stage. Each program in the corpus is instead
held to three verdicts, and all three must agree:

1. **Expected output.** Each program carries a committed expected stdout and
   exit code. That is what keeps "two wrong compilers agree" (ADR 0008's
   named risk) from passing.
2. **`bin/goo`'s build.** The C compiler builds the same program with
   `GOO_ARC_RELEASE=0`. Its stdout, stderr and exit code must equal stage 1's
   build at -O0 and at -O2. Stderr is compared too, because panics print
   positions (`bounds check failed at F:L: ...`). Stage 1 therefore passes
   the same file name and line as `bin/goo` does.
3. **Refusal.** A program outside Goo-0 is refused by `types` already, so
   the emitter adds no reject set of its own.

The corpus is `tests/goo0/run/*.goo`, each paired with a
`.stdout`/`.exit`. Each one is small and aimed at one construct. It also
includes `examples/goo0_conformance.goo`, the walking skeleton and, at
the end, stage 1 itself.

## The runtime ABI stage 1 must match

These facts come from reading the C compiler. Each one becomes a run fixture
in the increment that first needs it, so a mismatch fails a named test.

| value or call | what `bin/goo` emits |
|---|---|
| `string` | `{ i8*, i64 }` by value |
| string literal | private constant `{ [2 x i64], [n+1 x i8] }`. The header is `{ -1, 0 }` (immortal), the bytes are NUL-terminated, and the value points past the header (expression_codegen.c:777-831) |
| slice | `{ T*, i64, i64 }`. Passed to the runtime as a pointer to a stack copy |
| `int` / `byte` / `rune` / `bool` | `i64` / `i8` / `i32` / `i1` |
| `error` | `{ i1, i8* }`, where the flag is "has a value" and all-zero is nil. The pointer is a `goo_error_t*` |
| several results | an anonymous struct returned by value |
| `main` | `i32 @main(i32, i8**)`, whose first call is `goo_os_args_init(argc, argv)` |
| `&S{...}` | `goo_alloc(sizeof S)`. **It does not zero memory**, so every field is stored, including the omitted ones |
| `append` | `goo_slice_append(&s, &x, size)` or `goo_slice_append_bulk` |
| `make([]T, n)` | inline length/capacity checks, then `goo_slice_alloc(cap, size)` |
| `+` on strings, `==`, `<` | `goo_string_concat`, `goo_string_eq`, `goo_string_cmp` |
| index, slice | inline bounds checks that call `goo_bounds_fail` / `goo_slice_bounds_fail` (noreturn) |
| `/`, `%` | a zero divisor calls `goo_panic("integer divide by zero")`; `x / -1` takes its own branch |
| `[]byte(s)`, `string(b)`, `string(r)` | `goo_bytes_from_string`, `goo_cstr_from_bytes`, `goo_string_from_rune` |
| `os.Args`, `os.Exit` | `goo_os_args(&out)`, `goo_exit(i32)` |
| `os.ReadFile` | `goo_os_read_file(path, &out)`, then `goo_error_from_string` on failure |
| `os.WriteFile` | `goo_os_write_file(path, &data, perm)`. The path is the string's raw pointer, so it relies on NUL termination |
| `os.Stdout.Write(b)` | `goo_os_file_write(&goo_os_stdout_file, ptr, len)` |

**`goo_alloc` does not zero memory.** If stage 1 left an omitted field
unset, that field would hold garbage, and the -O0 and -O2 runs would differ
only some of the time. The emitter therefore stores every field. A fixture
pins it: a struct literal with omitted fields is read after enough
allocation that the heap is dirty.

**Two places where `bin/goo` differs from Go.** Stage 1 matches `bin/goo`
in both, and each gets a fixture that records the behaviour:

- `File.Write`'s adapter returns a nil error even when the write fails
  (interface_codegen.c:127-134).
- `os.WriteFile`'s path relies on a NUL after the string's bytes. A
  substring has none.

Fixing either is a separate PR to the C compiler, not part of this plan.

`bin/goo --emit-llvm` prints the C compiler's IR, which answers any ABI
question that comes up later by experiment rather than by reading.

## Increments, each one PR with its own gate

Each increment adds run fixtures and grows the `emit` corpus. The gate
`goo0-emitter-probe` (a `goo_script_probe`, with a self-test and a control
patch) runs the three verdicts over everything listed so far.

1. **E1: integers, booleans, control flow, calls.** `main`, `os.Exit`,
   `if`/`for`/`switch`, `return`, arithmetic with the division checks. Exit
   codes are the only output.
2. **E2: strings.** Literals with the immortal header, `+`, comparison,
   `len`, indexing and slicing with bounds failures, `string(rune)`. Adds
   `os.Stdout.Write([]byte(s))`, so programs can print.
3. **E3: slices.** `make`, `append` (one element and bulk), indexing,
   slicing, `[]byte`/`string` conversions, slices of strings.
4. **E4: structs and pointers.** Named structs in LLVM's natural layout,
   `&S{...}` with every field stored, field access through a pointer with
   the nil check, linked lists.
5. **E5: errors and os.** Multiple results, `error` values and `!= nil`,
   `os.Args`, `os.ReadFile`, `os.WriteFile`. After E5 the conformance
   program and the walking skeleton pass all three verdicts.
6. **E6: the fixpoint.**
   - stage 1, built by `bin/goo`, emits its own IR: `s1.ll`;
   - clang links `s1.ll` into stage 2, which emits `s2.ll`;
   - stage 2's binary emits `s3.ll`;
   - the gate requires `s2.ll == s3.ll` byte for byte, and `s1.ll == s2.ll`
     (both run the same emitter source).

   Every goo0 gate (tokens, ast, types, emit, RSS) then also runs against
   stage 2. The RSS gate gains an `emit` run over stage 1's own source.

## Decisions this plan asks for

1. **Where clang comes from in the Bazel test.** The goo0 probes have
   `COMPILER` and `GOO_RUNTIME` and no IR linker. The C-fixture probes use
   the host gcc (`CC_PROBE`), and gcc cannot read `.ll`.

   **Recommendation:** pass the downloaded clang that `bin/goo` is built with
   (`@llvm_hermetic`, LLVM 23.1.5) as data of the target. That clang matches
   the LLVM version of `bin/goo`'s IR, and it is already in the cache.

   E1 settles this before it writes any emitter code.
2. **Whether stage 1 compares against `bin/goo` with ARC on as well.** Stage
   1's own build never frees, but a user program built by `bin/goo` does.

   **Recommendation:** compare against `GOO_ARC_RELEASE=0` only. Stage 1
   frees nothing, so ARC-on behaviour belongs to the ARC gates.
3. **The size of E1.** E1 is the PR that fixes the IR printer's shape (value
   numbering, block labels, declarations). The later increments only add
   cases to it, so it will be the largest emitter PR. If that is too big to
   review, it splits into "the printer, with `main` returning a constant"
   and "control flow".

## Risks

- **ABI drift.** If the C runtime changes a signature, stage 1 breaks
  without a type error. Mitigation: every runtime call has a run fixture,
  and verdict 2 compares the two builds' behaviour on each one.
- **Memory.** The emitter keeps everything until exit. The RSS gate (#494)
  already measures the checker, and E6 adds an `emit` run. If stage 1
  crosses 200 MB, the gate fails before any merge.
- **Determinism.** Iterating in hash order or using addresses would break
  the fixpoint. Goo-0 has no maps, so the only order is source order and
  the checker's sorted facts.
