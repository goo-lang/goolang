# Large-function refactor roadmap (after the open branches merge)

**Date:** 2026-11-25
**Status:** Draft roadmap. Each step gets its own task-level plan when it starts.

## 1. Intent

The problem is the size of single functions, not of files. A function that a
reviewer cannot hold in mind gets worse with each change, causes merge
conflicts, and collects analyser findings. Measured on 2026-11-25 (`src/`,
76 C files, 78,674 lines):

| Function | File | Lines |
|---|---|---|
| `codegen_generate_call_expr` | `src/codegen/call_codegen.c` | 2,606 |
| `type_check_call_expr` | `src/types/expression_checker.c` | 1,418 |
| `type_from_ast` | `src/types/type_checker.c` | 840 |
| `fmt_emit_segments` | `src/codegen/call_codegen.c` | 505 |
| `type_check_return_stmt` | `src/types/type_checker.c` | 397 |

`src/parser/parser.tab.c` (7,801 lines) is Bison output and is not a target.

Goal: split each large function by responsibility into deep parts behind one
dispatch, with no change in behaviour. Use a Bazel target for a part only
where it cuts a dependency (the `src/types` cycle, `comptime` <-> `types`), so
that unit tests can link narrowly.

Non-goals: splitting files only to make them smaller; many small helper
functions; any behaviour change, bug fix or rename inside a refactor step (a
bug found during a step goes into its own commit before or after the step).

## 2. Entry conditions

Start step 1 only when all of these are merged to `main` and `main` is green:

- `fix/main-green-after-325` (the PR that restores CI),
- the security-audit fix tracks T1 to T6 (`.claude/worktrees/audit-t1` .. `audit-t6`),
- `feat/compiler-diagnostics` (changes `types.c`, `type_checker.c`, `codegen_context.c`),
- `test/far-world-probe`, `test/superset-probe`, `fix/runtime-lib-path`,
- the simulation branch (`worktree-sim-scheduler`), or a recorded decision to rebase it later.

Reason: these branches change the same files. A split before they merge
causes conflicts in each one.

## 3. Step 0: a findings gate that knows a move

`tools/findings_gate.py` counts distinct results per (tool, rule, file). Code
that moves to a new file shows as new findings there, under both toolchain
baselines, so each split would need a hand-edited baseline, and a reviewer
could not tell moved code from new code.

Change: a result counts as MOVED, not new, when a baseline row with the same
(tool, rule, message, fingerprint) exists in another file AND that other
file's group fell by at least the same count in the same run (conservation).
The verdict line reports moved results as their own number. Without the
conservation rule, a new finding with a common fingerprint could pass as a
move.

Self-test: a moved finding is green; a new finding with the same fingerprint
and no fall in the source file is red; a finding that moved and grew is red.

Also check `scripts/extract_diagnostics.py`: a catalogue id is
`sha1(file basename, format)`, so a diagnostic that moves to a new file gets a
new id. Decide in step 0 whether the id drops the file name (stable across
moves) and what that costs the reject fixtures and the Haskell front end.

## 4. The oracle for every step

A pure refactor must give byte-identical LLVM IR. Before the step, record
`bin/goo --emit-llvm` for every golden fixture (`examples/*.goo` with an
`.expected.txt`) at `-O0` and `-O2`. After each commit of the step, compare.
Any difference stops the step. Also required: golden `-O0`/`-O2`,
`test-golden-reject`, `superset-probe` (no ratchet line lost),
`diagnostics-drift-probe`, the findings gate on both toolchains (host and the
`ci` container), and `bazel test` over the real packages.

## 5. Steps

1. **`codegen_generate_call_expr` (2,606 lines).** Split by callee kind:
   builtins (`len`, `append`, `make`, ...), `fmt` calls (with
   `fmt_emit_segments`), shim-package calls, method calls (direct and through
   an interface), function values and closures, and `go`/`defer` call
   forms if they pass through here. One dispatch function stays in
   `call_codegen.c`. The task plan first maps each branch of the current
   function to a kind; that map decides the file split.
2. **`type_check_call_expr` (1,418 lines).** The same kinds as step 1, on the
   checker side. Keep the two splits parallel, so a reader finds the checker
   and codegen halves of one call kind by the same name.
3. **`type_from_ast` (840 lines).** Split by type-expression kind.
4. **The `src/types` cycle.** Use the `tc_context.c` rule (lookups only) to cut
   the remaining edges into `type_checker.c`, and give each freed file its own
   Bazel target and a narrow unit test.
5. **Then re-measure.** Take the next largest functions from a fresh
   measurement, not from this list.

## 6. Size of each step

One step is one PR. Inside a step, one commit moves one kind, so a reviewer
can compare each commit with the IR oracle on its own.
