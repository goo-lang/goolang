# Build and verification reference

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## Build System

`make` is the entry point, and Bazel is the build of record (spec D5,
docs/superpowers/specs/2026-11-27-bazel-verify-core-design.md):

- `make lexer` - Build the main compiler. It is a WRAPPER over Bazel:
  `tools/bazel_lexer.sh` runs `tools/bazel_local.sh build
  //src/compiler:goo //src/runtime:goo_runtime_archive` (`--config=local`:
  the host fingerprint and the shared disk cache), then copies each output to
  `bin/goo` and `lib/libgoo_runtime.a` only when `cmp -s` reports a
  difference, so a second `make lexer` keeps both mtimes. Every gate that
  uses `bin/goo` therefore tests the Bazel binary. Gated by `flip-probe`.
- **Bazel, through bazelisk, is REQUIRED** for `make lexer`, `make test` and
  `make verify-core`, on every machine, CI and the git hooks included. Without
  `bazel` on PATH, `make lexer` fails with one line:
  `bazel_local: bazel not found; install bazelisk`.
- **The toolchain is downloaded and pinned (plan step 12a).** Bazel compiles
  and links with clang and lld from LLVM 23.1.5 (`toolchains_llvm` 1.13.0,
  the archive pinned by sha256 in `MODULE.bazel` and registered there), and
  `bin/goo` links the LLVM C API of the SAME download
  (`//third_party/llvm:llvm_c` selects `@llvm_hermetic`, whose 67 static
  archives come from the downloaded `llvm-config --link-static --libs` over
  `third_party/llvm/components.txt`). The default build never runs the host
  `llvm-config`.
- **The sysroot is downloaded and pinned (plan step 12b).** Compiles and links
  read no host header or library. `@llvm_sysroot`
  (`third_party/llvm/sysroot.bzl`) extracts 13 Ubuntu 24.04 (noble) `.deb`
  files from `https://snapshot.ubuntu.com/ubuntu/20261101T000000Z/` (14 MiB,
  81 MB extracted): glibc 2.39, the gcc 13 C++ headers and `libstdc++.a`,
  zlib, zstd. Each file is pinned by sha256 in
  `third_party/llvm/sysroot_lock.bzl`, which only `tools/sysroot_lock.py`
  writes. **The signature check:** before that tool writes a pin, `gpgv`
  verifies each suite's `InRelease` (noble, noble-updates, noble-security)
  against the committed `third_party/llvm/ubuntu-archive-keyring.gpg`
  (the Ubuntu archive keys 790B C727 7767 219C 42C8 6F93 3B4F E6AC C0B2 1F32
  and F6EC B376 2474 EDA9 D21B 7022 8719 20D1 991B C93C, equal to
  https://wiki.ubuntu.com/SecurityTeam/FAQ), and each `Packages.xz` must match
  the signed sha256. A missing `gpgv` is an error, never a skip.
  `bazel test //tools:sysroot_lock_selftest` checks the check (good fixture,
  hash mismatch, bad signature, no gpgv). To move the pin: `python3 -I
  tools/sysroot_lock.py fetch TS DIR`, then `lock TS KEYRING DIR`. libstdc++,
  libgcc, zlib and zstd are linked STATICALLY (linkopts of
  `@llvm_hermetic//:llvm_c`); libc, libm and the loader stay dynamic.
  `bin/goo` is 66 MB, NEEDS only libm, libc and ld-linux, and
  **requires glibc 2.38 or later at run time**.
  `--config=host_cc` does not use the sysroot. The Make legacy build and the
  C-fixture probes still use the host gcc and its libraries.
- **The first fetch is 2 GB.** `LLVM-23.1.5-Linux-X64.tar.xz` is
  2,014,093,084 bytes and extracts to about 12 GB in Bazel's shared
  repository contents cache (`~/.cache/bazel/_bazel_$USER/cache/repos`), one
  copy for each machine. CI keeps it with setup-bazel `repository-cache: true`.
- `--config=host_cc` is the ONE opt-out, for comparison runs only: the host
  gcc toolchain and the host `llvm-config` (`@llvm_host`, which reads
  `GOO_LLVM_CONFIG` or PATH), with its own output directory
  (`bazel-out/k8-dbg-host_cc`). `BAZEL_CC=host make lexer` selects it.
- **`CC` does not reach Bazel.** `CC` is the compiler of the Make rules
  (`lexer-legacy`, `debug`, the coverage build, the unit tests). When a person
  sets `CC` for make, `tools/bazel_local.sh` adds no flag and prints one note
  line. Under `BAZEL_CC=host`, `CC=gcc-14` becomes
  `--repo_env=CC=/usr/bin/gcc-14` (a closed map: `gcc`, `gcc-14`, `clang`;
  any other `CC` is an error that names it). Other Make variables that reach
  Bazel: `WERROR=` becomes `--config=nowerror`. `GOO_VERSION=x` becomes
  `--//src/compiler:version=x`. `NOCACHE=1` adds `--nocache_test_results`.
  CCACHE is not used by Bazel.
- **Remove a worktree's Bazel output base with the worktree.** Each
  worktree has its own output base under `~/.cache/bazel` (several GB, and a
  server that holds memory). Run `bazel clean --expunge` in the worktree
  BEFORE `git worktree remove`, because the command needs the worktree to find
  its base. Then run `bazel shutdown` if the server still runs. A worktree
  removed first leaves the base behind, and Bazel never collects it.
  `tools/cache_hit_proof.sh` shows that two worktrees share test results
  through the disk cache: it runs the whole suite in two scratch worktrees and
  requires every test in the second run to be a cache hit. It is run by hand
  and in CI, and it is not a `verify-core` gate.
- **The Make rules use the same LLVM.** The Makefile's default `LLVM_CONFIG`
  is `build/hermetic/llvm-config`, a link to the downloaded `llvm-config`
  that `tools/hermetic_llvm_config.sh` makes (with `build/hermetic/clang`)
  when the link is missing or reports a version that is not `MODULE.bazel`'s
  `llvm_version`. `make LLVM_CONFIG=<path>` keeps another LLVM for a
  comparison run; the podman build and the CodeQL job pass their own.
- The C-fixture probes under Bazel (`needs_cc` in `tools/goo_probe.bzl`)
  compile with the HOST gcc of `--test_env=CC_PROBE` (`.bazelrc`:
  `/usr/bin/gcc`; CI: `/usr/bin/gcc-14`), as the Makefile does.
- The version has ONE source: `src/compiler/version.bzl`. The Makefile reads
  it, Bazel takes it as the default of `//src/compiler:version`, and
  `src/compiler/options.c` has no fallback literal. `make GOO_VERSION=0.2.0 lexer`
  stamps 0.2.0.
- `make lexer-legacy` - the previous Make compile rules. It writes
  `build/legacy/bin/goo` and `build/legacy/lib/libgoo_runtime.a`
  (`$(LEGACY_DIR)`, which follows BUILDDIR), NEVER `bin/` or `lib/`. It stays
  until the gate-family migration ends. The gates that build their own
  compiler on purpose use it, and each one says that it measures A build, not
  THE build: `warning-count-probe`, `make debug` (for
  `scripts/assert_corpus.sh`), the podman build of `repro-build-probe`,
  `tools/gen_compile_commands.sh` (so the analyser lanes), `tools/flag_parity.sh`
  and `tools/compiler_differential.sh`. The audit of every script that calls
  `make` is docs/superpowers/plans/2026-11-27-make-callers-audit.md. It is
  also the rollback path. For a legacy build that matches the shipped one in
  the compiler too, use `make CC=build/hermetic/clang
  BUILDDIR=build/diffclang lexer-legacy` (a build directory with no gcc
  objects: Make does not rebuild an object when only CC changes), then
  `MAKE_GOO=build/diffclang/legacy/bin/goo tools/compiler_differential.sh`.
  The differential needs it: with gcc, 5 of 543 fixtures differ in
  instruction order.
- `tools/flag_parity.sh` (`flag-parity-probe`) compares within one compiler
  family: the legacy Make rules against `--config=host_cc` (gcc and gcc), then
  host_cc against the default clang toolchain (one build system, the flags
  each toolchain adds by itself in `tools/flag-parity-toolchain-allow.txt`).
- `make debug` - a GOO_DEBUG compiler in `build/debug/legacy/bin/goo`; it
  does not touch `bin/goo`.
- `make test` - `test-cli`, the CLI discipline suite (`tests/cli/cli_test.sh`). The in-process
  `bin/test_runner` unit suite was REMOVED on 2026-08-17: its 77 tests all
  exercised frameworks that never linked into `bin/goo` (constraint inference,
  concept generics, HKT, concept declaration), and it never invoked the
  compiler. `make test-reference` and `make test-flow` went the same way. The
  real unit suites (param/block/local escape, release decision, obj header,
  arena routing, diagnostic, JSON writer, default thread count, far transport,
  goostd resolver, sim scheduler, sim entry) are Bazel `cc_test` targets, all in
  `//:verify_core` (`bazel test //:verify_core`), and their Make recipes are
  gone. The AST free-leak probe is a Bazel target too.
- `make clean` - Clean build artifacts
- `WERROR` - CFLAGS carries `-Werror` through `WERROR ?= -Werror`, so a C
  warning stops the build. `make WERROR=` drops it in both builds: the
  legacy rules lose `-Werror` from CFLAGS, and `make lexer` passes
  `--config=nowerror` to Bazel. CFLAGS also carries `-Wpedantic`. CI and
  `verify-core` use the default. A different compiler version may warn where
  CI's does not (a newer gcc adds warnings; a clang warns where gcc does not,
  for example `-Wnewline-eof`): build with `make WERROR=` to drop the flag. Three gates build with `WERROR=` inside them because they
  count or tolerate warnings: `warning-count-probe`, the mutation-teeth
  scripts (`release_decision_teeth.sh`, `escape_teeth.sh`,
  `escape_arm_coverage.sh`) and the gcc analyser lane
  (`analyzer_lanes_probe.sh`). `FUZZ_CFLAGS` is its own flag set and does not
  use CFLAGS, so it has no `-Werror`.
- The golden fixture suites run on Bazel, on the compile/run split
  (`tools/goo_fixture.bzl`): `bazel test //examples:test_golden` (-O0),
  `//examples:test_golden_o2` (-O2), `//examples:test_golden_poison` (-O0 with
  `GOO_ARC_POISON=1`) and `//tests/golden/reject:test_golden_reject`. There is
  one test for each fixture (`//examples:golden__<stem>`), and Bazel runs them
  in parallel, so there is no `GOLDEN_JOBS`. The `make test-golden*` recipes
  are gone. `scripts/run_golden.sh` stays as a local runner for any compiler
  (`COMPILER=`, `GOLDEN_JOBS=<n>`), and the `golden-selftest` gate runs its
  `--self-test`. A fixture that fails
  under one sanitizer carries `noasan`, `noubsan` or `notsan`, and `nosan` if it
  fails under all three, with a reason in `examples/BUILD` or
  `tests/golden/reject/BUILD`. `docs/SANITIZERS.md` says how the sanitizers reach
  the runtime of a compiled program.
- `examples/random_*.goo` are generated programs whose expected output Go printed.
  They pin the order in which operands are read in assignments and prints.
  `python3 tools/go_compare.py search` compares new random programs with Go and
  names the seeds that differ (it needs `go` and `bin/goo`). For the first three
  programs that differ, it also writes a smaller program that differs in the same
  way, `<grammar>_<seed>.small.goo`. `--grammar slices` makes programs whose slices
  share elements, which find memory that is freed too early. After the repair of a
  defect, `python3 tools/go_compare.py add <seed>` stores its program.
  `python3 tools/go_compare.py releases <program>` names the release of an object that
  makes a program fail (`docs/reference/memory-model.md`).
- `nightly.yml` runs both searches with new seeds each night, and it runs the tests
  that depend on time 20 times each under the address sanitizer. To run one of these
  jobs on a branch: `gh workflow run nightly.yml --ref <branch> -f jobs=random-programs`
  (or `jobs=timing-tests`).
- `make verify-core` - Full probe net. Authoritative
  gate; safe for pre-push on a Linux machine that has the required
  tools and allows unprivileged user namespaces (the hermetic sandbox).
  It has two halves, run in order. `verify-core-bazel` runs
  `tools/bazel_local.sh test //:verify_core`, the Bazel suite. Then
  `verify-core-make` runs `VERIFY_MAKE_DEPS`, the gates that stay in Make
  (the three mutation harnesses first, `-j3`, then the rest in sequence). A
  gate is in the Bazel half when its row in `tools/families.tsv` has both a
  `bazel_target` and a `red_control`. Every other gate is in the Make half.
  `verify-core-split-probe` proves that each gate is in exactly one half.
  `NOCACHE=1 make verify-core` adds `--nocache_test_results` to the Bazel half,
  for an uncached comparison run. A second run with no change executes 0 Bazel
  tests, because every result is cached.
  **Measured defaults (plan Task 12, 2026-12-10, numbers in the spec section
  "Measured result").** `verify-core-bazel` passes `--config=hermetic`, so a
  test sees only what its target declares. On a host that blocks unprivileged
  user namespaces (Ubuntu 24.04 AppArmor) `linux-sandbox` cannot start and the
  run FAILS rather than falling back: allow them with `sudo sysctl -w
  kernel.apparmor_restrict_unprivileged_userns=0` (CI does this in each job
  that runs the target). `common:local` in `.bazelrc` sets
  `--experimental_disk_cache_gc_max_size=1G`
  (two measured output sets of 390,789,471 bytes, rounded up). A bare
  `bazel test` and a `bazel_local.sh` call that names no `--config=hermetic`
  still use the default sandbox.
  A missing tool FAILS the gate: `verify`, `verify-core` and `verify-nightly`
  export `GOO_PROBE_NO_SKIP=1`, which turns every would-be SKIPPED into a FAIL
  (`no-skip-probe` proves it for the 15 gates that once skipped). Required
  tools: valgrind, clang, go, cmake, bison, python3, cppcheck, clang-tidy.
  The `llvm-config` is the downloaded one (no host LLVM is needed).
- `make verify` - `verify-core` plus the podman reproducible-build gates
  (`repro-build-probe`, `podman-image-probe`) and `stdlib-api-ratchet-selftest`,
  which needs about 225 s. Requires podman.
- `make verify-nightly` - the same as `make verify`. `.github/workflows/nightly.yml`
  runs it each day.

Note: `bin/goo` links only the reachable set (`GOO_OBJS`, P5.6). Since the
2026-08-17 quarantine, `OBJS` and `GOO_OBJS` are nearly the same set — the
unlinked frameworks that `OBJS` used to carry (constraint inference, concept
generics, HKT, flow analysis, reference manager, resource manager, proof
generation, the macro system, the whole `src/ide` tree) are in `attic/src/`.

**The invariant to hold: `src/` contains what SHIPS, or what a GATE
exercises — nothing else.** Seven files sit in `src/` under the second half of
that rule and link into no binary: `types/proof_smt.c`,
`types/proof_obligations.c`, `types/proof_reporting.c`, `types/contracts.c`,
`types/dependent_types.c`, `types/symbolic_expression.c` (compiled by name in
`scripts/proof_cache_shell_probe.sh`) and `errors/ergonomic_errors.c`
(`scripts/ast_free_leak_probe.sh`). Both probes are in `verify-core`. Do not
remove those seven without moving the probes first.

**Program dump (Phase 0 front-end migration).** `bin/goo --emit-ast-json
<file>` emits the parsed program as JSON (parse stage, no type ids).
`bin/goo --emit-program <file>` emits the same tree after type checking,
with type ids and a release plan (typed stage). Format:
docs/superpowers/specs/2026-09-04-program-dump-format.md. Gated in
`verify-core` by `program-dump-probe` (every golden fixture, both stages,
determinism plus structure) and `program-dump-selftest` (teeth: a per-run
nonce must break the determinism check, a dropped `pos` and a dropped
typed-stage `type` id must both be refused). `scripts/frontend_diff.sh`
diffs two producers of the dump over the same fixtures — the gate every
later front-end swap is measured by — and is itself gated by
`frontend-diff-selftest` until a second producer exists. The type
checker's diagnostic strings live in `catalogue/diagnostics.tsv`, kept
equal to the source by `//tests/probes:diagnostics_drift_probe`, because the Haskell
front end matches reject fixtures on verbatim stderr text.

**Release package.** `make GOO_VERSION=0.2.0 dist` writes
`build/dist/goo-0.2.0-x86_64-unknown-linux-gnu.tar.gz` and its `.sha256`
(`scripts/package_toolchain.sh`). `make install` writes the same files below
`PREFIX`. Without `GOO_VERSION` the name holds the version of
`src/compiler/version.bzl`, so two builds of different commits have the same name.
The package holds the compiler, both runtime archives, `goostd` and
`share/doc/goo`: the README for users (`tools/release/README.md`), `LICENSE` and
the licence text of each library (`third_party/licenses/`). No script publishes it.
Gated by `//tests/probes:release_package_probe`. That gate runs on the build
machine, so try a new package on a clean system before you publish it. This image
has `gcc` and nothing of Goo:

    podman run --rm --network=none --security-opt label=disable \
        -v "$PWD/build/dist:/dist:ro" docker.io/library/golang:1.26 bash -c '
        cd /tmp && tar xzf /dist/goo-*.tar.gz && cd goo-* &&
        printf "package main\n\nfunc main() { println(\"hello\") }\n" > hello.goo &&
        bin/goo run hello.goo'

## Optimisation of the runtime

The build mode is `dbg`: `-g` and no `-O`. That is correct for the compiler, whose own code takes a
few per cent of a compile. The runtime library is in each compiled program, so its targets add `-O2`
(`RUNTIME_COPTS` in `tools/san/goo_san.bzl`). `//tests/probes:runtime_optimized_probe` reads the
debug data of both archives and refuses an object with no optimisation.

## Module borders

One Bazel target of `//src` is one module, and its `deps` name the modules that it calls. Three
checks hold this:

- Bazel refuses a cycle in `deps`.
- `layering_check` (`--config=layering`, a CI job) refuses the header of a target that `deps` does
  not name. It reads `#include` lines, so it does not see a call to a function that a shared header
  declares. `include/codegen.h` declares functions of many targets.
- `//tools:module_borders_test` reads the symbols of the object files. A target that uses a symbol
  of another target must reach that target through `deps`. When it is red, add the target to `deps`.
  If Bazel then reports a cycle, move the code or pass the function in as a parameter.

`tools/module_borders_known.tsv` lists the pairs that broke the rule when the gate arrived and that
`deps` cannot name, because each one is a cycle of calls. The gate also fails on a row that is not
necessary or that is not a cycle. The simulator archive is not in the gate, because its targets get
one of two OS layers when the archive is made.

## Length of functions

`//tools:function_length_test` refuses a C function of `src/` with more than 100 lines of code. A
line with only a comment does not count. `tools/function_length_known.tsv` lists the functions that
were longer when the gate arrived, each with a ceiling that can only go down. When the gate is red:

- **A new long function**: give each step its own function. Do not add a row.
- **A function above its ceiling**: move one step of it to its own function.
- **A ceiling that is too high, or a row that is not necessary**: print the new list with
  `python3 -I tools/function_length.py --known tools/function_length_known.tsv --tighten $(git ls-files 'src/*.c')`.
