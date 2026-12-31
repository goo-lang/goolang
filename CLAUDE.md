# Goo compiler

Goo is a Go-compatible language with error unions (`!T`), nullable types (`?T`),
comptime, and opt-in `arena` regions. The compiler is C23 and emits LLVM IR.

This file holds what the code does not show. Details are in `docs/reference/`:

| Before you work on | Read |
|---|---|
| the build, toolchain pins, LLVM, sysroot, Make and Bazel | `docs/reference/build.md` |
| ARC, escape analysis, release decisions, arenas | `docs/reference/memory-model.md` |
| goroutines, channels, parking, a runtime call that can block | `docs/reference/scheduler.md` |
| the scheduler simulator, `--sim`, `goostd/quantum` | `docs/reference/simulation.md` |
| `goo test`, `testing.T` | `docs/reference/goo-test.md` |
| shim packages, `goostd/`, `math`, `os` | `docs/reference/stdlib-model.md` |
| `--target-cpu`, linking, diagnostics | `docs/reference/compiler-output.md` |
| what is shipped, defer on panic, interface assertions | `docs/reference/language-features.md` |
| a gate, probe or Bazel test target | the `goo-gates` skill |
| the parser, the lexer or token emission | the `goo-grammar` skill |

## Commands

- `make lexer` builds `bin/goo` and `lib/libgoo_runtime.a`. It is a wrapper over
  Bazel, so it needs `bazelisk`.
- `tools/bazel_local.sh test //tests/probes:<gate_name>` runs one gate, and
  `tools/bazel_local.sh test //examples:golden__<stem>` runs one golden fixture.
  Use the wrapper and not bare `bazel`: it adds the local config and the shared cache.
- `make verify-core` is the authoritative gate, safe for pre-push. The
  pre-push hook runs it and `make test`.
- `make test` is the CLI suite. It is not part of `make verify-core`.
- `./scripts/grammar-tripwire.sh` must pass before and after a grammar change. If a
  conflict count changes, stop and follow the `goo-grammar` skill, because a new
  conflict can change how existing programs parse with no error.

## Build and gate traps

- `bazel test //:verify_core` is only the Bazel half of `make verify-core`. The Make
  half has more gates.
- A local pass does not cover CI. CI has an older cppcheck, and it also runs the
  sanitizer configs. Read the CI result of the PR. `tsan` and `ubsan` run only in the
  merge queue, and a PR shows them as skipped: a red one takes the PR out of the queue.
- `CC` does not reach Bazel. `BAZEL_CC=host make lexer` selects the host gcc for a
  comparison run.
- On a host that blocks unprivileged user namespaces, `verify-core` fails until
  `sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0`.
- A missing tool fails a gate, and it never skips it.
- Run `bazel clean --expunge` in a worktree before `git worktree remove`. Otherwise
  several GB stay in `~/.cache/bazel`, and nothing collects them.
- `GOOROOT` is the repository root, not `goostd/`.

## Rules for the source

- `src/` contains what ships, or what a gate exercises, and nothing else. Some files
  there link into no binary and only a probe compiles them. `docs/reference/build.md`
  names them. Move the probe before you remove one.
- A runtime function releases its lock before it calls `goo_panic`. The panic runs
  deferred calls, and a deferred call that takes the same lock hangs.
- User-facing diagnostics go through `diag_emit`. Keep `catalogue/diagnostics.tsv`
  equal to the source, because a second front end matches the text exactly. A `help:`
  line is a fix that compiles when pasted, or it is absent.
- A shim package that exports a type with methods needs its own
  `seed_<pkg>_package_exports`, and `imported_package` (`type_checker.c`) must call
  it. The signature table cannot spell a receiver.
- A claim about a feature counts only if a gate in `make verify-core` passes on it.
  `.taskmaster/` statuses are history, and some tasks marked `done` do not work.
- Constraint inference, concept generics, HKT and type-level programming are not in
  `bin/goo`. Do not describe them as features.

## Memory model

ARC is on by default. `GOO_ARC_RELEASE=0` turns it off for a control run. The
measurements and the argument for each rule are in `docs/reference/memory-model.md`.
Read it before you change `release_decision.c`, `returns_fresh.c`, `local_escape` or
`param_escape`, because earlier wrong versions passed every gate that existed.

- To find the release that makes a program fail, run
  `python3 tools/go_compare.py releases PROGRAM`.
- Known leaks, all sound: reference cycles, locals with a method set, every local of a
  method, closure environments, unbound temporaries, arguments to a callee that
  the analysis cannot see, and the elements of a slice that a goroutine can read.
- Latent hazard: `&p.f` through a pointer `p` does not count as an address of `p`.
  That is correct for the release of the object, and wrong for a release of its
  fields. Count these addresses before or with a change that frees the fields of `*p`.
- `arena {}` reclaims only allocations that codegen emits directly in the block
  (`new`, `&T{}`). It does not reach `append`, literals, strings or a stdlib call.
- To compare memory use, measure all builds in one sitting and read the valgrind block
  count first. The byte total moves with the length of the output path.

## Deliberate differences from Go

These are decisions, not defects:

- `os.ReadLine()` strips `\r\n` as well as `\n`.
- `math` calls the C `libm`, so the last bit can differ from Go's. Compare with a
  tolerance (#552).
- `math/rand` gives a different sequence from Go's for the same seed.
- There is no `recover()`.
- `goo test` prints a bare `ok` or `FAIL`, with no package path and no time.
- A `package foo_test` file compiles as part of `foo`, so it sees unexported names.
