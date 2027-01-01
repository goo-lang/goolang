# This file holds the recipe of each gate that stays in Make.

# (P5.7: test-pipeline retired — tests/test_runner.c's assertions were
# near-vacuous (`tokens_found || exit==0` style escape hatches). The golden
# suites + tests/cli/cli_test.sh assert the same pipeline end-to-end with
# real expected-output and exit-code checks.)

# Default-thread-count resolver: GOMAXPROCS/NCPU policy, clamped to [1,16].
# M8d: goo_yield correctness under real multi-threading.
yield-stress: $(RUNTIME_LIB)
	@mkdir -p build
	@echo "=== yield-stress: goo_yield safe under num_threads=4 ==="
	$(CC) -std=c23 -D_GNU_SOURCE -Iinclude -I. tests/concurrency/yield_stress.c $(RUNTIME_LIB) -lpthread -lm -o build/yield_stress
	@timeout 60 ./build/yield_stress; rc=$$?; \
	if [ $$rc -eq 0 ]; then echo "yield-stress: PASS"; else echo "yield-stress: FAIL (exit $$rc)"; exit 1; fi

# iface-parse-probe: the gate is the Bazel test //tests/probes:iface_parse_probe
# now (its Make recipe is deleted).

# asi-hardening-probe: the gate is the Bazel test //tests/probes:asi_hardening_probe
# now (its Make recipe is deleted).

# composite-literal-reject-probe, embed-iface-probe, globalcall-init-probe,
# outoftree-probe, rawstring-cr-probe and reldir-import-probe: each gate is the
# Bazel test //tests/probes:<name with underscores> now (their Make recipes are
# deleted). Their comments are kept above the targets in tests/probes/*.bzl.

# readline-probe: the gate is the Bazel test //tests/probes:readline_probe now
# (its Make recipe is deleted). Its comment is at the head of scripts/env_probes.sh.

# P4.11: stdlib e2e smoke suite + shim-table drift catch. Runs
# scripts/check_stdlib_coverage.sh, which mechanically extracts every
# SHIM_TABLE row (shim_signatures.c), seeded sync/time export, package value
# member (os.Args, math.Pi, time.* Duration constants), and goostd exported
# func (strings/strconv/utf8/bits) and requires each to appear in at least
# one golden-wired examples/*.goo fixture. A stdlib symbol added without
# smoke coverage fails THIS target — the drift catch
# docs/2026-07-08-v1-roadmap.md:159 asks for. Pure source/text scan, no
# compiler build needed (unlike most probes above). Supersedes the narrower
# `smoke-stdlib` (4 symbols, M7-era) as the authoritative stdlib coverage
# gate. `smoke-stdlib` is the Bazel test //tests/probes:smoke_stdlib now (its
# Make recipe is deleted). The coord milestone M7-stdlib-expansion names no
# command (.coord/seed.json); `coord milestone-status` reads task status and
# lessons only, so the deletion breaks no milestone.
# `stdlib-smoke-coverage` is the Bazel test //tests/probes:stdlib_smoke_coverage
# now (its Make recipe is deleted).

# stdlib-coverage drift gate: docs/stdlib-coverage.json is the number this
# project quotes, and `make stdlib-coverage` regenerated it by hand. Nothing
# ran that target, so the file sat at 77 symbols / 8 packages from 2026-07-06
# until the 2026-08-17 audit, while the tree had moved to 112 / 12. Compares
# the per-package SUPPORTED-SYMBOL NAMES only (a property of this repo), never
# the totals or percentages (those follow the developer's Go release). Skips
# with exit 0 when `go` is absent, so verify-core stays green on a clean box.
stdlib-coverage-drift:
	@bash scripts/stdlib_coverage_drift.sh

# The Goo-0 stage-1 goldens (tests/goo0/tokens/, tests/goo0/ast/) are
# go/scanner's and go/parser's output, so //tests/probes:goo0_lexer_probe and
# goo0_parser_probe compare stage 1 with Go itself. A Make gate because it
# needs go (tools/parity-allowlist.txt). Its self-test runs first: it proves a
# stale golden fails.
goo0-goldens-fresh:
	@bash scripts/goo0_goldens_fresh.sh --self-test
	@bash scripts/goo0_goldens_fresh.sh

# The self-test of the stdlib-api-ratchet gate (//tests/probes:stdlib_api_ratchet,
# in //:verify_core). It is a `manual` Bazel target, because it takes about 225 s
# and a one-line script edit would rerun it, past the 180 s rerun budget (Task 12
# budget (b)). It runs here, in verify-nightly and verify. The PASS line is what nightly.yml
# reads. The Bazel exit status is read directly, never through a pipe.
stdlib-api-ratchet-selftest:
	@tools/bazel_local.sh test //tests/probes:stdlib_api_ratchet_selftest --test_output=errors
	@echo "stdlib-api-ratchet-selftest: PASS"

# M2-B1: far transport C unit test — shim ABI, FIFO, buffering envelope,
# "far: closed" split. The ASan variant compiles the runtime objects it
# needs directly (an archive built without ASan can't be reused). Beyond
# runtime.c/platform.c, goo_init/goo_exit pull in deadlock.c, which pulls
# in concurrency.c's g_scheduler, which pulls in sync.c's goo_mutex_* —
# same transitive chain RUNTIME_OBJS's header comment describes. sync.c's
# goo_mutex_*/goo_cond_* and platform.c's thread/clock functions are now
# seam calls defined in goo_os_posix.c (deterministic-simulation task 1),
# so that file joins the same by-name compile list below.
# Pinned to clang, not $(CC): clang is already a hard project dependency
# (the LLVM toolchain builds the compiler itself), and its ASan runtime
# ships bundled with it. gcc's ASan needs the separate libasan runtime
# package, which is optional and often absent (it is on this machine) —
# pinning to clang keeps this target's default invocation portable across
# any machine that can already build goo, instead of depending on a gcc
# extra that may or may not be installed.
#
# detect_leaks=0: the test's goo_string_t out-params (recv error strings)
# are never freed, matching the documented v1 memory model (malloc, no
# systematic reclamation — see CLAUDE.md). LeakSanitizer would flag that
# expected-unfreed heap growth on every run; ASan's memory-corruption
# checks (overflow/UAF/double-free), which this target exists to run,
# stay fully active.
far-transport-asan: $(NNG_LIB)
	@mkdir -p $(BINDIR)
	clang $(CFLAGS) -g -fsanitize=address -Iinclude -I$(NNG_BUILD)/include \
	  tests/runtime/far_transport_test.c src/runtime/far_transport.c src/runtime/defer.c src/runtime/runtime.c src/runtime/float_format.c src/runtime/platform.c src/runtime/goo_os_posix.c src/runtime/deadlock.c src/runtime/concurrency.c src/runtime/sync.c \
	  $(NNG_LIB) -Wl,--wrap=nng_close -Wl,--wrap=nng_recv_aio -Wl,--wrap=nng_sleep_aio -o $(BINDIR)/far_transport_asan -lm -lpthread
	@ASAN_OPTIONS=detect_leaks=0 $(BINDIR)/far_transport_asan && echo "far-transport-asan: PASS"
.PHONY: far-transport-asan

# M2-B1 capstone: distributed Jacobi convergence — final field AND
# iteration count bit-identical to the serial tiled reference, run TWICE
# (schedule-independence repeat).
far-jacobi-probe: $(COMPILER) $(RUNTIME_LIB)
	@mkdir -p build
	$(COMPILER) -o build/far_jacobi examples/far_jacobi_probe.goo
	@bash scripts/far-probe.sh build/far_jacobi 2
	@bash scripts/far-probe.sh build/far_jacobi 2
	@echo "far-jacobi-probe: PASS (distributed convergence, twice, bit-identical)"
.PHONY: far-jacobi-probe


# Arena leg Task 7a: interprocedural param-escape summaries (table-driven,
# 15-row test matrix — see docs/superpowers/specs/2026-07-07-arena-7a-param-
# escape-summaries-design.md). Modeled on runtime_optimization_test above.
# ARC step 1: the object header. Pins goo_alloc/goo_realloc/goo_free plus the
# retain/release primitives BEFORE codegen emits any of them, so the allocator
# change can be proven invisible on its own. Links the runtime only — no LLVM.
# Phase 0 (program dump): the writer is byte-exact by contract. Rows compare
# whole strings, so a key reorder or an indent change is a red row, not a
# style nit.
# The frontend_diff harness itself has teeth: identical producers report 0,
# one rewritten fixture reports 1 and is named. Without this a broken harness
# could report "0 differ" between a real front end and an empty one.

# The type checker's diagnostic strings, as a table the Haskell front end
# reads. Reject fixtures match stderr substrings, so verbatim text is the
# parity contract; //tests/probes:diagnostics_drift_probe keeps the table equal
# to the source (its Make recipe is deleted).


# vendor-drift-probe is the Bazel test //tests/probes:vendor_drift_probe now
# (its Make recipe is deleted). The selftest is //tests/probes:vendor_drift_selftest.

# ARC step 1, race gate. The ordinary build CANNOT see a data race on the
# reference count: rows 12-14 of obj_header_test caught the non-atomic version
# only because a lost update happened to be large enough to change a total. A
# race is not guaranteed to show itself on any given run, so the count needs a
# tool that reasons about the happens-before graph rather than about one
# schedule.
#
# clang is pinned for the same reason the ASan target above pins it (this box's
# gcc sanitizer runtime is unusable). Skips LOUDLY if clang is absent, in the
# manner of scripts/arena_valgrind_probe.sh — a silent skip reads as a pass in a log.
#
# goo_os_posix.c (deterministic-simulation task 1): platform.c and sync.c no
# longer define goo_mutex_*/goo_cond_*/goo_thread_*/goo_platform_time_ns —
# those moved to the seam's production implementation, so this narrow,
# by-name compile needs the new file too, same as $(RUNTIME_OBJS) does.
obj-header-tsan:
	@mkdir -p $(BINDIR)
	@if ! which clang > /dev/null 2>&1; then \
	  if [ "$${GOO_PROBE_NO_SKIP:-0}" = 1 ]; then \
	    echo "obj-header-tsan: FAIL (clang not found, and GOO_PROBE_NO_SKIP forbids a skip)"; \
	    exit 1; \
	  fi; \
	  echo "obj-header-tsan: SKIPPED (clang not found)"; \
	  exit 0; \
	fi
	@echo "=== obj-header-tsan: ARC refcount race gate (ThreadSanitizer) ==="
	@clang $(CFLAGS) -g -fsanitize=thread -Iinclude \
	  $(TEST_UNIT_DIR)/runtime/obj_header_test.c src/runtime/runtime.c src/runtime/defer.c src/runtime/float_format.c \
	  src/runtime/platform.c src/runtime/goo_os_posix.c src/runtime/deadlock.c \
	  src/runtime/concurrency.c src/runtime/sync.c \
	  -o $(BINDIR)/obj_header_tsan -lm -lpthread
	@if $(BINDIR)/obj_header_tsan > $(BINDIR)/obj_header_tsan.out 2>&1; then \
	  echo "obj-header-tsan: PASS (no race reported)"; \
	else \
	  echo "obj-header-tsan: FAIL"; \
	  tail -40 $(BINDIR)/obj_header_tsan.out; \
	  exit 1; \
	fi

# The warning-count gate (Holzmann's Power of Ten, rule 10: compile with all
# warnings on, stop the build on one). Today's build is warning-heavy, so
# this does not yet stop on ONE warning -- task 22 removes them and adds
# -Werror. Until then this refuses an INCREASE: it rebuilds bin/goo from
# clean in its own sandboxed build directory (never bin/goo or
# lib/libgoo_runtime.a themselves -- proved every run, not assumed) and
# holds the C warning count to scripts/warning-count-baseline.txt, one row
# per compiler since CC differs here (gcc-16) and on CI (gcc-14). The bison
# warning count is printed but not gated -- scripts/grammar-tripwire.sh
# already owns that number. Self-test runs in the same invocation: it
# injects one unused variable into a copy of a small file and requires that
# to go red against the real build log, and the unmodified log to stay
# green.
.PHONY: warning-count-probe
warning-count-probe: $(NNG_LIB)
	@CC_PROBE="$(CC)" CFLAGS_PROBE="$(filter-out -Werror,$(CFLAGS))" bash scripts/warning_count_probe.sh
	@CC_PROBE="$(CC)" CFLAGS_PROBE="$(filter-out -Werror,$(CFLAGS))" bash scripts/warning_count_probe.sh --self-test

# The sweep's negative control, and it IS in verify-core even though the sweep
# is not. It runs against a stub compiler in seconds, so it costs nothing, and
# it is what stops assert-corpus from becoming a target that reports a clean
# number forever. Same split as ast-free-leak-selftest and alloc-doors-selftest.
# The golden runner's negative control. It guards 495 fixtures and had never
# been shown able to fail; it also had no empty-corpus guard, so a run that
# compared NOTHING printed "0 passed, 0 failed" and exited 0. Six rows against
# six tiny real fixtures and the real compiler, about two seconds.


# A script that a Bazel test runs must not resolve a symlink back into the real
# tree (spec I2): the sandbox hands it symlinks, and realpath, readlink -f,
# pwd -P and git rev-parse follow them out to files nobody declared. A RATCHET
# on scripts/symlink-escape-baseline.txt: a count may fall, never rise. It runs
# a nested `bazel query`, so a missing bazel FAILS the gate (exit 2).
.PHONY: symlink-escape-lint
symlink-escape-lint:
	@bash scripts/symlink_escape_lint.sh --self-test
	@bash scripts/symlink_escape_lint.sh

# Each verify-core gate is in exactly ONE half (Bazel or Make), and
# //:verify_core is not empty. A text merge of two family PRs can drop a line of
# VERIFY_MAKE_DEPS or of the suite; this gate reads the lists, not the diff. It
# runs a nested `bazel query`, so it cannot run inside a Bazel sandbox.
.PHONY: verify-core-split-probe
verify-core-split-probe:
	@bash tools/verify_core_split_probe.sh --self-test
	@bash tools/verify_core_split_probe.sh

# run-fixture-test-selftest is //tests/probes:run_fixture_test_selftest, a Bazel
# test in //:verify_core. Its Make recipe is deleted.

# The Bazel analyser lanes give one gcc and one clang-tidy output for each C
# source file of the shipped compiler and runtime, and one cppcheck.sarif. The
# expected count comes from `bazel query`, not from the aspect, and each file
# is named, so an aspect that skips a file turns this gate red by that file's
# name. It runs `bazel query` and `bazel build`, so it cannot run inside a Bazel
# sandbox. The Bazel CI job runs it too (.github/workflows/bazel.yml).
.PHONY: lane-count-probe
lane-count-probe:
	@bash tools/analysis/lane_count_test.sh --self-test
	@bash tools/analysis/lane_count_test.sh

# A MISSING TOOL FAILS THE GATE. Runs the --self-test (teeth: a gate that exits
# 0 without its tool must be reported), then each of the 13 Make gates that once
# skipped, with its tool removed from a scrubbed PATH and GOO_PROBE_NO_SKIP=1.
.PHONY: no-skip-probe
no-skip-probe:
	@bash scripts/no_skip_probe.sh --self-test
	@bash scripts/no_skip_probe.sh

# FLAG PARITY BETWEEN MAKE AND BAZEL, on every C file, in two comparisons of
# one compiler family each: the legacy Make rules against
# `bazel aquery --config=host_cc` (gcc and gcc, tools/flag-parity-allow.txt),
# then host_cc against the default clang toolchain (one build system,
# tools/flag-parity-toolchain-allow.txt). The normalised flag sets must match,
# except what those files name with a reason. It needs bazel (aquery), so a missing bazel fails it
# (exit 2) and never skips. The self-test half has a Bazel target,
# //tools:flag_parity_selftest. The main half runs `bazel aquery` and `make -n`,
# which cannot run a nested bazel inside a sandbox, so this gate stays in Make
# (and in tools/parity-allowlist.txt).
.PHONY: flag-parity-probe
flag-parity-probe:
	@tools/flag_parity.sh --self-test
	@FLAG_PARITY_CC='$(CC)' tools/flag_parity.sh

# THE HOST FINGERPRINT AND THE BAZEL WRAPPER. host_fingerprint.sh hashes the
# versions of the host tools that Bazel does not hash, and bazel_local.sh puts
# that hash into every action and test, so a tool upgraded in place re-runs
# the gates. Both tests scrub PATH: a tool that appears on the machine must
# not decide the verdict. Bazel counterparts: //tools:host_fingerprint_selftest
# and //tools:bazel_local_test.

# THE FLIP (plan Task 8). `make lexer` must install the Bazel outputs: bin/goo
# and lib/libgoo_runtime.a have the sha256 of the bazel-bin files, a second
# `make lexer` keeps both mtimes, `bin/goo version` prints the Makefile's
# GOO_VERSION, and `make GOO_VERSION=9.9.9-rc1 lexer` into a temporary BINDIR
# stamps 9.9.9-rc1 without touching bin/goo. It needs bazel, so a missing
# bazel fails it and never skips. The self-test runs stub makes under a
# scrubbed PATH. Bazel counterpart: //tools:flip_selftest (the self-test only; a
# nested bazel cannot run in the sandbox, so this gate is in
# tools/parity-allowlist.txt).
.PHONY: flip-probe
flip-probe:
	@tools/flip_probe.sh --self-test
	@tools/flip_probe.sh

podman-image-probe:
	@bash scripts/podman_image_probe.sh
.PHONY: podman-image-probe

# Two full builds in two containers. Costs minutes and needs podman, so it is
# NOT in verify-core — CLAUDE.md records that target as safe for pre-push, and
# a podman dependency would break that promise.
repro-build-probe:
	@bash scripts/repro_build_probe.sh
.PHONY: repro-build-probe
