# Security audit, 2026-11-24

Target: `origin/main` at d2aa8864. Five reviewers audited separate areas. The
main session reproduced each finding that is marked **V**. **R** means that only
the reviewer reproduced the finding, or that the finding comes from a code read.

Threat model:

- **Emitted programs.** Goo claims Go compatibility. A Go program without
  `unsafe` cannot read or write freed or out-of-bounds memory. A Goo program
  that can do this has a memory-safety defect.
- **The compiler.** A developer can build source from somebody else (a cloned
  repository). That source must not run commands, touch files outside the
  project, or corrupt the memory of the compiler. A crash or a hang is a
  denial-of-service defect.
- **Trusted input.** Command-line arguments and the environment come from the
  developer.

The SAST baseline (`scripts/safety-baseline.txt`, 387 findings) found none of
the critical items below. Each critical item needs a program that runs.

## Critical: memory corruption in emitted programs

| ID | Defect | Location | Ev. |
|---|---|---|---|
| C1 | `&x` promotes `x` to the heap only in a function that contains a `go` statement. `return &x` gives a dangling stack pointer. A promoted local is allocated in the entry block, so `&n` in a loop body shares one slot across iterations. | `src/codegen/function_codegen.c:159` (the `if (!g_escape_has_go)` line), `:439-452` (entry hoist) | V |
| C2 | ARC frees a callee result that came from a global, or that the callee also stored into a container. `call_result_is_owned` takes "no parameter taint" as proof of ownership. | `src/types/release_decision.c:1029-1042`, `src/types/param_escape.c:165-167` | V |
| C3 | With a named result and a bare `return`, `return_escapes` does not see the flow from a parameter. The caller frees a live argument. | `src/types/escape_core.c:952-967` | V |
| C4 | The loop-scoped release frees a local while a view of it (`x[1:]`, `parts[i]`) is held in an outer variable through an intermediate local. | `src/types/release_decision.c` condition 6, `mark_mentions` at :259 | V |
| C5 | `make([]T, n)` with `n < 0` gives `len == -1`, which passes every bounds check. `make([]T, l, c)` with `l > c` allocates `c` elements and stores `l` as the length. | `src/codegen/call_codegen.c:1157-1190`, `src/runtime/runtime.c:1353` | V |
| C6 | A map held in a struct field goes to the map runtime by address, not by value. Reads give 0, writes are lost or crash, and a nil-map write does not panic. | `src/codegen/expression_codegen.c:154, :214, :1810`, `src/codegen/composite_codegen.c:200` | V |
| C7 | `make(chan T, n)`: `elem_size * buffer_size` wraps to 0 for a large `n`. Sends then write into the 1-byte `goo_zerobase`. | `src/runtime/channels.c:28` | V |
| C8 | `delete` during a map `range` frees the node that the iterator cursor holds. | `src/runtime/runtime.c:1252-1296` | V |

## High

| ID | Defect | Location | Ev. |
|---|---|---|---|
| H1 | A goroutine stack is a 64 KiB heap block with no guard page. Recursion that is safe on the main thread corrupts the heap in a goroutine. | `src/runtime/concurrency.c:18, :215, :248` | V |
| H2 | A string map key is stored as a bare `char*` and compared with `strcmp`. Keys that contain a NUL byte collide. A substring `s[0:5]` collides with `s`. | `src/runtime/runtime.c:1077-1083`, `src/codegen/codegen.c:835` | V |
| H3 | `MinInt64 / -1` gives SIGFPE at -O0 and `1` at -O2. `MinInt64 % -1` has the same defect. Go gives `MinInt64` and `0`. | `src/codegen/expression_codegen.c:2627, :2640` | V |

## Medium

| ID | Defect | Location | Ev. |
|---|---|---|---|
| M1 | Comptime has no total step budget. `fib(40)` at comptime hangs the build. | `src/comptime/comptime.c:530, :695` | V |
| M2 | `read_file` uses `ftell`. For a pipe, `ftell` gives -1, so the code calls `malloc(0)` and `fread` overflows the buffer. | `src/compiler/goo.c:521-535` | V |
| M3 | The type checker and codegen recurse once for each link of a chain, with no limit. About 8,000 `f()()` links or 5,000 `+1` terms overflow the stack. | `src/types/expression_checker.c:2010, :4168, :4870, :5006, :5190, :645`, `src/codegen/expression_codegen.c:2400` | V |
| M4 | `ast_add_child` walks the whole list on each append, so a list of n items costs O(n²). A call with 200,000 arguments takes more than 10 s. | `src/ast/ast.c:761` | R |
| M5 | One malformed message from a remote peer stops the program, because `far` calls `goo_panic`. | `src/runtime/far_transport.c:160` | R |
| M6 | Each map operation is a linear scan of a list. N inserts cost O(N²). | `src/runtime/runtime.c:1142-1216` | R |
| M7 | An integer literal that overflows becomes `-1`, with no error. Bad escapes (`\U00110000`, `\uD800`, `\8`, `\400`) are kept as literal text. | `src/parser/lexer_bridge.c:434, :439` | V (overflow) |

## Low

| ID | Defect | Location | Ev. |
|---|---|---|---|
| L1 | `const x = 1/0` crashes codegen (SIGSEGV). | `src/codegen/expression_codegen.c:1547` | V |
| L2 | `x := func(){ return }()` crashes codegen (SIGILL). | `src/codegen/codegen.c:1520` | V |
| L3 | A value-receiver method call through a nil pointer gives SIGSEGV, not a panic. | `src/codegen/call_codegen.c:~406` | R |
| L4 | `--emit-ast-json` aborts the process on deep nesting. | `src/ast/json_writer.c:32` | R |
| L5 | A FIFO named `*.go` blocks the build. An import follows a symlink out of the project. | `src/package/import_resolver.c:111, :259` | R |
| L6 | Code that source cannot reach today: PUB/SUB dangling subscriber pointer and `&push_chan` stack pointer (`channels.c:217, :819`), `@generate` overflow (`comptime_intrinsics.c:~223`), `goo_arena_alloc` size wrap (`arena.c:266`), `t.Fatal` from a goroutine (`testing.c:79`). | various | R |

## Checked and clean

- **Linker and exec:** the argv has no source-controlled flags.
- **`_testmain.goo`:** identifiers are ASCII only from the lexer, so a test name cannot inject code.
- **Imports:** `..` segments and absolute imports are refused.
- **Temp files:** `mkstemp`, mode 0600.
- **`getenv`:** no value reaches an exec argument.
- **Comptime:** no file, process, or environment access.
- **Runtime checks:** slice and string bounds, shifts, nil pointers, type assertions, and divide by zero are correct.
- **Arena:** 23 escape shapes are correct.
- **Fuzzing:** about 3,000 mutants and 1,500 hand-written inputs gave no lexer crash.

## Probe programs

The probes that the reviewers ran are not in the repository. The implementation
plan (`docs/superpowers/plans/2026-11-24-security-audit-fixes.md`) copies each
probe that it needs as a regression fixture.
