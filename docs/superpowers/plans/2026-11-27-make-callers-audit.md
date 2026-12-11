# Audit: the scripts that call `make` (plan Task 8, Step 1)

Date: 2026-11-28. Branch `build/bazel-flip`. Spec fact F14, section 5.3.

## Why

After Task 8, `make lexer` builds through Bazel, and `bin/goo` and
`lib/libgoo_runtime.a` are copies of the Bazel outputs. A script that calls
`make` could then start to test a different compile than before. This file
records, for each script, what it calls and the choice made. No script may
change what it compiles without a row here.

## How the list was made

The plan's loop, over the non-comment lines of `scripts/*.sh tools/*.sh`:

```
for f in scripts/*.sh tools/*.sh; do
  grep -v -E '^\s*#' "$f" | grep -q -E '(^|[;&|(\x60 ]|\$\()make( |$)' && echo "$f"
done
```

Positive control first: the same loop for `set -uo pipefail`, a string known
to be in `tools/bazel_local.sh`, found 26 files including
`tools/bazel_local.sh` and `tools/bazel_local_test.sh`. The instrument works.

Results:

- The plan's loop finds **26** scripts, not the 23 of F14. In an ERE bracket,
  `\x60` is four literal characters, not a backtick, so the loop misses a
  `make` that follows a backtick or a quote.
- A loop with a real backtick and a single quote in the bracket finds **27**.
  The extra one is `scripts/archive_determinism_probe.sh` (`'make runtime-lib'`
  in a message).
- 13 of the 27 have no `make` command at all: the hit is the English word
  "make" in a message, or a package or tool name. They are listed anyway,
  because most of them name or read an artefact that the flip changes.
- Two scripts call make through a variable (`"$MAKE"`), which the loop cannot
  see as a command: `escape_teeth.sh` and `release_decision_teeth.sh`. The
  loop lists them only because of an English "make" in a message. A search
  for `\$\{?MAKE|"\$MAKE` over the same files found no others.
- Outside `scripts/` and `tools/`: `.githooks/pre-commit` and
  `.githooks/pre-push` call `make test` and `make verify-core`. They now need
  Bazel; the pre-push hook comment says so. No `tests/`, `bench/` or
  `examples/` script calls `make`.
- No Makefile recipe calls `make` or `$(MAKE)` (searched for both).

## Terms

- **Tests the shipped binary**: the script uses `bin/goo` or
  `lib/libgoo_runtime.a`. After the flip these are the Bazel outputs. No
  change to the script.
- **Builds its own**: the script compiles on purpose with changed sources or
  flags. It switches to the `lexer-legacy` rules (or already uses a rule that
  is not `lexer`), and its header says that it measures A build, not THE
  build. It never writes `bin/goo` or `lib/libgoo_runtime.a`.
- **Not the compiler**: the `make` call builds a unit-test binary, a
  simulator binary, or a program in another repository. The flip does not
  touch those rules.

## The table

| Script | What it calls | Needs a rebuilt compiler | Choice |
|---|---|---|---|
| `scripts/analyzer_lanes_probe.sh` | no `make` call (the hits are English). It analyses `build/compile_commands.json` from `tools/gen_compile_commands.sh` | no | **Builds its own (analysis input)**. The compile commands now come from the `lexer-legacy` dry run (see `gen_compile_commands.sh`). `flag-parity-probe` proves that every one of those commands has the same flags as the Bazel compile. No change to the script. |
| `scripts/archive_determinism_probe.sh` | no `make` call. Reads `lib/libgoo_runtime.a` | no | **Tests the shipped binary**. It now reads the Bazel archive, which `ar rcsD`-style merging (`src/runtime/BUILD`) makes with zero mtime/uid/gid. That is the archive that ships, so this is the right target. No change. |
| `scripts/arc_reason_census.sh` | no `make` call. Uses `bin/goo` | no | **Tests the shipped binary**. No change. |
| `scripts/assert_corpus.sh` | `make clean`, `make debug` | yes, a GOO_DEBUG compiler | **Builds its own**. `make clean` is gone. `make debug` now builds a legacy GOO_DEBUG compiler under `build/debug/`, never `bin/goo`. The sweep uses `build/debug/legacy/bin/goo`. Header updated. Not in verify-core; `assert-corpus-selftest` is, and it uses a stub. |
| `scripts/coverage_corpus.sh` | no `make` call. Uses `bin/goo-cov` | yes, a coverage build | **Builds its own** through the `$(GOO_COV)` rule, which was never `lexer` and is not changed by the flip, except that it now passes `-DGOO_VERSION` (goo.c has no fallback). No change to the script. |
| `scripts/daemon_alloc_attribution.sh` | no `make` call. Uses `bin/goo` | no | **Tests the shipped binary**. No change. |
| `scripts/deadlock_poll_probe.sh` | no `make` call. Links a C test against `lib/libgoo_runtime.a` | no | **Tests the shipped binary** (the Bazel archive). No change. |
| `scripts/escape_arm_coverage.sh` | `make param_core_teeth_test block_core_teeth_test local_core_teeth_test CORE_ESCAPE_SRC=… WERROR=` | no | **Not the compiler**. Unit-test teeth binaries from the Make object rules, which stay. No change. |
| `scripts/escape_teeth.sh` | `"$MAKE" <m>_escape_teeth_test …_ESCAPE_SRC=… WERROR=`, `"$MAKE" local_core_teeth_test …` | no | **Not the compiler**. Same as above. No change. |
| `scripts/false_deadlock_probe.sh` | no `make` call. Links against `lib/libgoo_runtime.a` | no | **Tests the shipped binary** (the Bazel archive). No change. |
| `scripts/no_skip_probe.sh` | `make -o bin/goo -o lib/libgoo_runtime.a <gate>` for 15 gates, under a scrubbed PATH | no | **Tests the shipped binary**. `-o` stops make from remaking the two files, so the phony `lexer` prerequisite does not run and the scrubbed PATH needs no `bazel`. No change. |
| `scripts/package_toolchain.sh` | no `make` call. Copies `bin/goo` and `lib/libgoo_runtime.a` | no | **Tests the shipped binary**: a release now packages the Bazel outputs. No change. |
| `scripts/podman_build.sh` | `make CCACHE= CC=gcc-14 bin/goo lib/libgoo_runtime.a` in the pinned image (gate mode); `make $MAKEVARS "$@"` (dev mode) | yes | **Builds its own**. The image has no Bazel, so gate mode now runs `make … lexer-legacy` and copies `build/legacy/{bin/goo,lib/libgoo_runtime.a}`. `repro-build-probe` therefore proves that the LEGACY build is reproducible. Both headers (this script and `repro_build_probe.sh`) say so. Dev mode passes the caller's targets; the header says that `lexer` fails there. |
| `scripts/podman_image_probe.sh` | no `make` call (`make` is a tool name the image must hold) | no | **No change**. |
| `scripts/record_toolchain.sh` | no `make` call (`make` is an apt package name) | no | **No change**. |
| `scripts/release_decision_teeth.sh` | `"$MAKE" release_decision_teeth_test RELEASE_DECISION_SRC=… WERROR=` | no | **Not the compiler**. Unit-test teeth binary. No change. |
| `scripts/safety-scan.sh` | `make build` in `$SNARE_DIR` | no | **Not the compiler** (another repository). No change. |
| `scripts/sim_probe.sh` | `make -s build/sim/<name>` | no | **Not the compiler**. Simulator binaries from `RUNTIME_OBJS` and the sim objects, which stay Make rules. No change. |
| `scripts/spin_bootstrap.sh` | `make` in the SPIN source tree | no | **Not the compiler**. No change. |
| `scripts/stdlib_coverage_drift.sh` | no `make` call (prints `make stdlib-coverage`) | no | **No change**. |
| `scripts/warning_count_probe.sh` | `make BUILDDIR=… BINDIR=… LIBDIR=… WERROR= CC=… lexer` | yes, a full rebuild that shows its warnings | **Builds its own**. Now `lexer-legacy`, with `LEGACY_DIR` in its sandbox. A Bazel build cannot serve here: a cached action does not print its warnings again, so the count would depend on the cache. Header updated. Its sha256 guard on `bin/goo` and the archive stays. |
| `scripts/workflow_targets_probe.sh` | no `make` call. Checks that each `make <target>` in a workflow exists | no | **No change**. It covers the workflow edits of Step 7. |
| `tools/compiler_differential.sh` | no `make` call (message only). Compares `bin/goo` with the Bazel `goo` | yes, both builds | **Builds its own**. `bin/goo` IS the Bazel binary now, so the Make side moves to `build/legacy/bin/goo` (`make lexer-legacy`). It now also refuses two byte-identical binaries (exit 2), which is what `MAKE_GOO=bin/goo` gives after the flip. Header updated. |
| `tools/flag_parity.sh` | `make -n -B bin/goo lib/libgoo_runtime.a` | no (dry run) | **Builds its own (dry run)**. Now `make -n -B lexer-legacy`, because the `bin/goo` rule prints a Bazel call and no compile line. Header updated. |
| `tools/gate_times.sh` | `make lexer`, then `make <gate>` | no | **Tests the shipped binary**. `make lexer` is the Bazel build now. No change. |
| `tools/gen_compile_commands.sh` | `make -Bn lexer` | no (dry run) | **Builds its own (dry run)**. Now `make -Bn lexer-legacy`, and the link line is found at `$(LEGACY_COMPILER)`. Header updated. |
| `tools/probe_source_drift.sh` | `make <gate>` for the printf-category probes | no | **Tests the shipped binary**. No change. |

## Totals

- Tests the shipped binary, no change: 9.
- Not the compiler, no change: 6.
- No `make` call and no artefact use, no change: 4.
- Builds its own, changed: 6 (`assert_corpus.sh`, `podman_build.sh`,
  `warning_count_probe.sh`, `compiler_differential.sh`, `flag_parity.sh`,
  `gen_compile_commands.sh`).
- Builds its own, unchanged: `analyzer_lanes_probe.sh` (reads the changed
  `gen_compile_commands.sh`) and `coverage_corpus.sh` (its own rule).
- Sum: 9 + 6 + 4 + 6 + 2 = 27.

## Step 12a: the same LLVM on both sides (2026-11-28)

After step 12a, Bazel compiles with the downloaded clang 23.1.5 and links the
LLVM C API of the same download. The Makefile's default `LLVM_CONFIG` is now
`build/hermetic/llvm-config`, a link to that download's `llvm-config`
(`tools/hermetic_llvm_config.sh`). So every row above that "builds its own"
links LLVM 23.1.5, as `bin/goo` does, and CC still picks the Make compiler:

| Script | LLVM | C compiler | Note |
|---|---|---|---|
| `tools/compiler_differential.sh` | download | must be `build/hermetic/clang`, in a build directory with no gcc objects | With gcc, 5 of 543 fixtures differ in instruction order (unsequenced arguments). The CI job (a fresh checkout) builds `make CC=build/hermetic/clang lexer-legacy`. |
| `tools/flag_parity.sh` | download (dry run) | gcc | Compares Make with `--config=host_cc` (gcc and gcc), then host_cc with the default toolchain. |
| `warning_count_probe.sh`, `gen_compile_commands.sh` (analyser lanes), `assert_corpus.sh` (`make debug`), `coverage_corpus.sh` | download | Make's CC (gcc) | No change to the scripts. |
| `scripts/podman_build.sh` | the image's newest `/usr/bin/llvm-config-*`, passed explicitly | gcc-14 | The image has no Bazel. Without the explicit value the Makefile would build with LLVM_AVAILABLE=0. Both builds of `repro-build-probe` use the same image. |

