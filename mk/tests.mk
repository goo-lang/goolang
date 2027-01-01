# This file holds the tests and benchmarks that a developer starts by hand.

# The Make recipes of the 8 concurrency gates (mt-scheduler-stress, chan-mt-stress,
# fanin-stress, false-deadlock-probe, deadlock-poll-probe, sim-false-deadlock-probe,
# parallel-soak-probe, parallel-select-soak-probe) are gone: they run as Bazel
# targets in //tests/concurrency and //tests/sim.

# deadlock-probe and deadlock-goroutine-probe: the gates are the Bazel tests
# //tests/probes:deadlock_probe and //tests/probes:deadlock_goroutine_probe now
# (their Make recipes are deleted). Their comments are kept above the targets in
# tests/probes/scheduler.bzl and at the head of scripts/env_probes.sh.

# The gates link-cleanup, opt-differs, link-spaces, link-libs, run-exit,
# emit-llvm, subcommand and gpu-kernel-reject are the Bazel tests of the same
# names in //tests/probes now (their Make recipes are deleted).

# Wired into VERIFY_ALL_DEPS, unlike some siblings. probe-teeth-probe checks
# only that a --self-test EXISTS; running it is a separate claim, and
# repro_build_probe.sh --self-test was found unable to execute on CI at all
# while reading as present. Four extra hello-world compiles.



# lexer-keyword probe: the 25 words removed from token.c's keyword table on
# 2026-08-17 must stay ordinary identifiers, and none may return to being
# silently dropped by lexer_bridge.c's unmapped arm. Two-sided: it also asserts
# an undeclared name is still rejected, so the identifier half cannot pass
# vacuously. gpu-kernel-reject-probe does NOT cover this — its fixture omits
# `func`, so `gpu_kernel func f() {}` compiled silently until this landed.
# workflow-targets probe: every `make <target>` a GitHub Actions workflow runs
# must exist in the Makefile. Added after a quarantine pass removed four demo
# targets that .github/workflows/demos.yml invoked directly — verify-core stayed
# green locally and the PR's `demos` job died on "No rule to make target". The
# Makefile is not the only consumer of its own targets. Needs no compiler, so it
# does not depend on $(COMPILER).
# The gate is the Bazel test //tests/probes:workflow_targets_probe now (its
# Make recipe is deleted).



# blank-lines-probe and comment-lines-probe: the gates are the Bazel tests
# //tests/probes:blank_lines_probe and //tests/probes:comment_lines_probe now
# (their Make recipes are deleted; the source is a genrule).


# stencil-race-runbook-probe: the gate is the Bazel test
# //tests/probes:stencil_race_runbook_probe now (its Make recipe is deleted).
# Its comment is kept above the target in tests/probes/scheduler.bzl.

# stencil-kernel-bench (M2-B2 Task 5): a sibling of //tests/probes:stencil_parallel_probe for
# the comptime-specialized numeric kernel API (goostd/lanes.StencilStep)
# rather than a hand-written BSP body -- same shape (parallel binary vs
# serial reference, timed and diffed, opt-in speedup gate) but exercising
# the M2 kernel API's real wall-clock payoff instead of M1's raw
# goroutine-parallelism payoff. The parallel half is the checked-in
# examples/lanes_kernel_bench.goo (8 lanes, 1<<20 cells, 100 BSP rounds via
# lanes.StencilStep, radius 1); the serial half is generated inline into
# build/ below, like the serial variant of //tests/probes:stencil_parallel_probe,
# because it exists only to be timed/diffed against, not as a golden.
#
# The serial reference is a plain full-array double-buffered sequential
# stencil (own-cell + immediate neighbors, Dirichlet 0.0 at the true array
# ends, scratch-then-copy each round) -- NOT a per-lane-tiled mimic. This
# is deliberate and already-proven-equivalent: examples/lanes_stencilstep_r2_probe.goo
# established that a naive whole-array sequential sweep with 0.0 edge
# padding is bit-identical to the lane-tiled StencilStep computation,
# because each lane's halo exchange carries exactly the true neighbor
# cell's previous-round value -- there is no approximation at a tile
# seam, so a full-array reference needs no tiling awareness at all. Same
# per-tap accumulation order as StencilStep's own loop body (`acc := 0.0`,
# then k-ascending `acc = acc + coeffs[k]*v`) to keep that equivalence
# bit-exact rather than merely close.
#
# Correctness (compile + run + bit-identical output) is asserted
# unconditionally, same as //tests/probes:stencil_parallel_probe. Wall-clock and CPU
# utilization are REPORTED only; LANES_BENCH_ASSERT_SPEEDUP is the same
# opt-in gate as that target, off by default, never set by
# verify-core. NOT wired into verify-core (deliberately -- see that
# target's rationale, which applies identically here): a manual/local
# target only, run with e.g.:
#   make stencil-kernel-bench LANES_BENCH_ASSERT_SPEEDUP=2
stencil-kernel-bench: $(COMPILER) $(RUNTIME_LIB)
	@mkdir -p build
	@echo "=== stencil-kernel-bench: goostd/lanes.StencilStep CPU-bound kernel proof (8-lane vs serial) ==="
	@printf '%s\n' \
		'package main' \
		'' \
		'import "fmt"' \
		'' \
		'func main() {' \
		'n := 1 << 20' \
		'data := make([]float64, n)' \
		'i := 0' \
		'for i < n {' \
		'data[i] = 0.0' \
		'i = i + 1' \
		'}' \
		'data[n/2] = 1.0' \
		'coeffs := []float64{0.25, 0.5, 0.25}' \
		'scratch := make([]float64, n)' \
		'round := 0' \
		'for round < 100 {' \
		'i = 0' \
		'for i < n {' \
		'left := 0.0' \
		'if i > 0 {' \
		'left = data[i-1]' \
		'}' \
		'right := 0.0' \
		'if i < n-1 {' \
		'right = data[i+1]' \
		'}' \
		'acc := 0.0' \
		'acc = acc + coeffs[0]*left' \
		'acc = acc + coeffs[1]*data[i]' \
		'acc = acc + coeffs[2]*right' \
		'scratch[i] = acc' \
		'i = i + 1' \
		'}' \
		'i = 0' \
		'for i < n {' \
		'data[i] = scratch[i]' \
		'i = i + 1' \
		'}' \
		'round = round + 1' \
		'}' \
		'total := 0.0' \
		'i = 0' \
		'for i < n {' \
		'total = total + data[i]' \
		'i = i + 1' \
		'}' \
		'fmt.Println(total)' \
		'}' \
		> build/stencil_kernel_bench_serial.goo
	@$(COMPILER) -o build/stencil_kernel_bench_8lane examples/lanes_kernel_bench.goo > build/stencil_kernel_bench_8lane.cerr 2>&1; rc=$$?; \
	if [ $$rc -ne 0 ]; then echo "stencil-kernel-bench: FAIL (8-lane compile rc=$$rc)"; cat build/stencil_kernel_bench_8lane.cerr; exit 1; fi
	@$(COMPILER) -o build/stencil_kernel_bench_serial build/stencil_kernel_bench_serial.goo > build/stencil_kernel_bench_serial.cerr 2>&1; rc=$$?; \
	if [ $$rc -ne 0 ]; then echo "stencil-kernel-bench: FAIL (serial compile rc=$$rc)"; cat build/stencil_kernel_bench_serial.cerr; exit 1; fi
	@TIME_MODE=none; \
	if [ -x /usr/bin/time ] && /usr/bin/time -v true >/dev/null 2>&1; then TIME_MODE=gnu; \
	elif [ -x /usr/bin/time ] && /usr/bin/time -l true >/dev/null 2>&1; then TIME_MODE=bsd; \
	fi; \
	echo "stencil-kernel-bench: timing method = $$TIME_MODE (report-only, never a pass/fail threshold)"; \
	t0=$$(date +%s.%N); \
	if [ "$$TIME_MODE" = "gnu" ]; then \
	  /usr/bin/time -v ./build/stencil_kernel_bench_8lane > build/stencil_kernel_bench_8lane.out 2> build/stencil_kernel_bench_8lane.time; rc=$$?; \
	elif [ "$$TIME_MODE" = "bsd" ]; then \
	  /usr/bin/time -l ./build/stencil_kernel_bench_8lane > build/stencil_kernel_bench_8lane.out 2> build/stencil_kernel_bench_8lane.time; rc=$$?; \
	else \
	  { time ./build/stencil_kernel_bench_8lane > build/stencil_kernel_bench_8lane.out; } 2> build/stencil_kernel_bench_8lane.time; rc=$$?; \
	fi; \
	t1=$$(date +%s.%N); \
	if [ $$rc -ne 0 ]; then echo "stencil-kernel-bench: FAIL (8-lane run rc=$$rc)"; cat build/stencil_kernel_bench_8lane.time; exit 1; fi; \
	wall_8lane=$$(awk -v a="$$t0" -v b="$$t1" 'BEGIN{printf "%.3f", b-a}'); \
	t0=$$(date +%s.%N); \
	if [ "$$TIME_MODE" = "gnu" ]; then \
	  /usr/bin/time -v ./build/stencil_kernel_bench_serial > build/stencil_kernel_bench_serial.out 2> build/stencil_kernel_bench_serial.time; rc=$$?; \
	elif [ "$$TIME_MODE" = "bsd" ]; then \
	  /usr/bin/time -l ./build/stencil_kernel_bench_serial > build/stencil_kernel_bench_serial.out 2> build/stencil_kernel_bench_serial.time; rc=$$?; \
	else \
	  { time ./build/stencil_kernel_bench_serial > build/stencil_kernel_bench_serial.out; } 2> build/stencil_kernel_bench_serial.time; rc=$$?; \
	fi; \
	t1=$$(date +%s.%N); \
	if [ $$rc -ne 0 ]; then echo "stencil-kernel-bench: FAIL (serial run rc=$$rc)"; cat build/stencil_kernel_bench_serial.time; exit 1; fi; \
	wall_serial=$$(awk -v a="$$t0" -v b="$$t1" 'BEGIN{printf "%.3f", b-a}'); \
	if ! diff -u build/stencil_kernel_bench_8lane.out build/stencil_kernel_bench_serial.out; then \
	  echo "stencil-kernel-bench: FAIL (8-lane and serial outputs differ -- not deterministic)"; exit 1; \
	fi; \
	cpu_8lane=""; cpu_serial=""; \
	if [ "$$TIME_MODE" = "gnu" ]; then \
	  cpu_8lane=$$(grep -F "Percent of CPU this job got" build/stencil_kernel_bench_8lane.time | grep -oE '[0-9]+%'); \
	  cpu_serial=$$(grep -F "Percent of CPU this job got" build/stencil_kernel_bench_serial.time | grep -oE '[0-9]+%'); \
	elif [ "$$TIME_MODE" = "bsd" ]; then \
	  cpu_8lane=$$(awk '{for(i=1;i<=NF;i++){if($$i=="real")r=$$(i-1); if($$i=="user")u=$$(i-1); if($$i=="sys")s=$$(i-1)}} END{if(r>0) printf "%.0f%%", (u+s)/r*100}' build/stencil_kernel_bench_8lane.time); \
	  cpu_serial=$$(awk '{for(i=1;i<=NF;i++){if($$i=="real")r=$$(i-1); if($$i=="user")u=$$(i-1); if($$i=="sys")s=$$(i-1)}} END{if(r>0) printf "%.0f%%", (u+s)/r*100}' build/stencil_kernel_bench_serial.time); \
	fi; \
	[ -n "$$cpu_8lane" ] || cpu_8lane="n/a"; \
	[ -n "$$cpu_serial" ] || cpu_serial="n/a"; \
	echo "stencil-kernel-bench: REPORT 8-lane  wall=$${wall_8lane}s cpu=$$cpu_8lane"; \
	echo "stencil-kernel-bench: REPORT serial  wall=$${wall_serial}s cpu=$$cpu_serial"; \
	speedup=$$(awk -v s="$$wall_serial" -v p="$$wall_8lane" 'BEGIN{if (p>0) printf "%.2f", s/p; else print "n/a"}'); \
	echo "stencil-kernel-bench: REPORT speedup (serial-wall / 8lane-wall) = $${speedup}x (informational only, never a pass/fail threshold)"; \
	if [ -n "$$LANES_BENCH_ASSERT_SPEEDUP" ]; then \
	  ok=$$(awk -v got="$$speedup" -v want="$$LANES_BENCH_ASSERT_SPEEDUP" 'BEGIN{print (got+0 >= want+0) ? 1 : 0}'); \
	  if [ "$$ok" != "1" ]; then \
	    echo "stencil-kernel-bench: FAIL (LANES_BENCH_ASSERT_SPEEDUP=$$LANES_BENCH_ASSERT_SPEEDUP not met: got $${speedup}x)"; \
	    exit 1; \
	  fi; \
	  echo "stencil-kernel-bench: speedup gate PASS ($${speedup}x >= $${LANES_BENCH_ASSERT_SPEEDUP}x)"; \
	fi; \
	echo "stencil-kernel-bench: PASS (8-lane and serial compiled, ran, and produced bit-identical output)"

# NOTE: the empty-interface type-switch guard that used to live here
# (type_check_type_switch_stmt, src/types/switch_checker.c) was lifted by the
# RTTI concrete-type-switch plan Task 2 — per-type vtable identity
# (post-#132) makes the empty-interface case safe for concrete switch cases
# now, same as the assert-side lift in Task 1 (see the NOTE that used to
# sit above typeassert-emptyiface-reject-probe, now removed). That behavior
# is covered by the rtti_type_switch_any golden, not by a reject-probe here.
# Method-bearing interfaces were always unaffected (distinct thunks ->
# distinct vtables — see type_assert_probe / type_switch_probe /
# type_switch_fmt_probe goldens). The interface-TARGET case (`case S:` where
# S is itself an interface, the per-case loop in type_check_type_switch_stmt
# ~line 2308) used to be rejected pending its own codegen primitive; the
# interface-target RTTI plan's Task 3 lifted that guard and wired
# codegen_interface_target_match into the type switch — see
# examples/iface_target_switch.goo. No reject-probe remains for this shape
# (rtti-iface-target-reject-probe, formerly here, was retired).


# cwd-link-probe: the gate is the Bazel test //tests/probes:cwd_link_probe now
# (its Make recipe is deleted). Its comment is at the head of scripts/env_probes.sh.

# M12 stdlib-breadth probe: compile + run examples/m12_probe.goo and
# diff stdout against expected.txt (m10-probe pattern). Each
# M12-stdlib-* child appends a numbered section + expected lines in
# the same commit as its feature. Joins `verify` as gate 7 when the
# M12 track closes (M12-probe-promotion).
m12-probe: $(COMPILER) $(RUNTIME_LIB)
	@mkdir -p build
	$(COMPILER) -o build/m12_probe examples/m12_probe.goo
	@M12_PROBE_VAR=hello ./build/m12_probe > build/m12_probe.actual.txt
	@if diff -u examples/m12_probe.expected.txt build/m12_probe.actual.txt; then \
	  echo "m12-probe: PASS (stdlib breadth end-to-end)"; \
	else \
	  echo "m12-probe: FAIL (see diff above)"; \
	  exit 1; \
	fi

# P0-5: end-to-end golden tests — compile+run real .goo programs, diff stdout.
# The honest e2e signal (unlike `make test`, which never invokes bin/goo).
.PHONY: stencil-kernel-bench
# The four golden suites (test-golden, test-golden-o2, test-golden-poison,
# test-golden-reject) moved to Bazel on the compile/run split:
#   bazel test //examples:test_golden //examples:test_golden_o2 \
#              //examples:test_golden_poison //tests/golden/reject:test_golden_reject
# One test for each fixture, so a single case runs by its own label, for
# example //examples:golden__hello_world. scripts/run_golden.sh stays as a
# local runner; the golden-selftest gate runs its --self-test.

# Unit tests
# Link against $(SRC_OBJS), NOT $(OBJS): the latter adds the test framework
# object, which no suite here calls. It compiles fine — the older version of
# this comment claiming it fails on a missing header was wrong — but linking
# an unused xUnit runtime into every unit-test binary buys nothing.
#
# The suites report through tests/unit/goo_check.h instead. That header is
# deliberately NOT tests/framework/test_framework.c: constructor-based
# auto-discovery runs tests nobody listed, which is how 77 tests passed on
# 2026-08-17 against frameworks that never linked into bin/goo.
test-lexer: $(SRC_OBJS)
	@mkdir -p tests/unit/lexer
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) tests/unit/lexer/test_lexer_basic.c $(SRC_OBJS) -o tests/test_lexer $(LDFLAGS) $(LLVM_LDFLAGS)
	./tests/test_lexer

test-codegen: $(SRC_OBJS)
	@mkdir -p tests/unit/codegen
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) tests/unit/codegen/test_target_detection.c $(SRC_OBJS) -o tests/test_codegen $(LDFLAGS) $(LLVM_LDFLAGS)
	./tests/test_codegen

test-units: test-lexer test-codegen

# Test main (for running tests).
#
# main_simple.c lives in attic/src/, for the same reason as main_minimal.c
# above: not in GOO_SRCS, and `test-main` is not in VERIFY_ALL_DEPS.
test-main: $(OBJS) attic/src/main_simple.c | $(BINDIR)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) attic/src/main_simple.c $(OBJS) -o $(BINDIR)/test-main $(LDFLAGS) $(LLVM_LDFLAGS)

# Test targets


# Tests
#
# `test` no longer builds bin/test_runner. That binary ran 77 in-process unit
# tests, and all five of its test files exercised frameworks that never linked
# into bin/goo: constraint inference, concept generics, higher-kinded types,
# concept declaration, advanced constraint inference. It never invoked bin/goo,
# so a green run said nothing about the compiler — the 2026-07-08 v1 audit had
# already recorded that the "100% test pass" claim measured exactly this.
#
# The five test files and their 35 modules moved to attic/ on 2026-08-17. The
# visible test count dropped as a result. That is the honest number, not a
# regression: the real unit suites (param/block/local escape, release decision,
# obj header, arena routing, AST free-leak) are Bazel targets in //:verify_core.
test: test-cli

# P5.4: table-driven CLI exit-code and stderr discipline audit. Success=0,
# parse/type error=1, link failure nonzero, run-failure propagation, all
# error text on stderr (usage included), stdout only for requested output.
.PHONY: test-cli
test-cli: $(COMPILER) $(RUNTIME_LIB)
	@bash tests/cli/cli_test.sh "$(COMPILER)"

# Report, not a gate: group the failing programs of one level by their first
# diagnostic, so the largest cause shows first. Not in VERIFY_ALL_DEPS.
# Use: make superset-triage, or ./scripts/superset_probe.sh --triage --level 2 --top 50
superset-triage: $(COMPILER) $(RUNTIME_LIB)
	./scripts/superset_probe.sh --triage
.PHONY: superset-triage

# Distributed Jacobi at world 1, 2, 4 and 8 over the SAME global problem
# (n=32): the world size is a fixture argument, so a rank-count bug that
# the 2-rank probes cannot see (edge ranks, middle ranks, world=1) shows
# up here. The PASS line comes from the script and names the worlds.
far-world-probe: $(COMPILER) $(RUNTIME_LIB)
	@mkdir -p build
	$(COMPILER) -o build/far_world examples/far_world_probe.goo
	@./build/far_world near > build/far_world_near.txt
	@if [ ! -s build/far_world_near.txt ] || grep -vqx "true" build/far_world_near.txt; then \
	  echo "far-world-probe: FAIL (near mode diverged)"; exit 1; fi
	@TMPDIR=/tmp bash scripts/far_world_probe.sh build/far_world
.PHONY: far-world-probe

# Teeth for far-world-probe: a wrong value, a wrong round count and a
# world disagreement must each turn the gate red, and the control green.
# Since Task B8 of the goroutine parking plan, a runtime whose enter and exit
# are no-ops must hang world 2 at GOMAXPROCS=2. TMPDIR=/tmp keeps the ipc://
# socket paths under the 108-byte sun_path limit in a long worktree path.
far-world-selftest: $(COMPILER) $(RUNTIME_LIB)
	@mkdir -p build
	$(COMPILER) -o build/far_world_selftest examples/far_world_probe.goo
	@TMPDIR=/tmp COMPILER_PROBE="$(abspath $(COMPILER))" CC_PROBE="$(CC)" bash scripts/far_world_probe.sh --self-test build/far_world_selftest
.PHONY: far-world-selftest

# Taint Analysis System Test


# Capability Security System Test


# Security Auditing System Test


# Cryptographic Security System Test


# Ergonomic error handling tests
ERGONOMIC_ERROR_TEST = $(BINDIR)/test_ergonomic_errors

test-ergonomic-errors: $(ERGONOMIC_ERROR_TEST)
	./$(ERGONOMIC_ERROR_TEST)

$(ERGONOMIC_ERROR_TEST): $(TEST_UNIT_DIR)/error/ergonomic_errors_test.c $(ERROR_SRCS)
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Async Streams Test
# async_streams.c calls into the structured-concurrency runtime (concurrent_block_*,
# cancellation_token_*), which pulls in its transitive deps (transparent async,
# ergonomic errors, actor system).


# DEFERRED (does not build): error_reporting_test.c predates a split of one unified
# error system into two that now coexist with colliding type names —
# errors/error.h and error_reporting.h both define ErrorSeverity/ErrorCategory/
# ErrorCode, and ErrorCategory DIVERGES (LEXER/PARSER/CODEGEN vs SYNTAX/SEMANTIC/
# OWNERSHIP/...). The 399-line test pulls in BOTH headers (error_reporting.h +
# repl.h -> errors/error.h) -> enum redeclaration, and treats ErrorContext as both
# the reporting config (now struct ErrorReportingContext) and the REPL's opaque
# error context. Repairing it means reconciling/renaming two error subsystems the
# compiler depends on: high risk, low value. See memory/goolang-test-suite-state.md.
# `test-error-reporting` skips cleanly; build it on demand with `make $(TEST_ERROR_REPORTING)`.
test-error-reporting:
	@echo "SKIP: test-error-reporting deferred — two divergent error subsystems share"
	@echo "      type names (see the comment above this rule in the Makefile)."

$(TEST_ERROR_REPORTING): $(TEST_INTEGRATION_DIR)/error_reporting_test.c $(OBJS)
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -o $@ $< $(filter-out $(BUILDDIR)/main.o, $(OBJS)) $(LDFLAGS) $(LLVM_LDFLAGS)

# spin-bootstrap-probe and spin-deadlock-model-probe are the Bazel targets
# //tests/probes:spin_bootstrap_probe and :spin_deadlock_model_probe (in
# //:verify_core). Their Make recipes are deleted. scripts/spin_bootstrap.sh
# stays: the Bazel probe runs it, and the sim gates call it.

# The corpus against an explicitly ASSERT-ENABLED (-DGOO_DEBUG) compiler.
# Deliberately NOT in verify-core: `make debug` and `make lexer` both write
# bin/goo, so this would swap the binary out from under the other gates
# mid-run. Assertions are ON BY DEFAULT since the 2026-09-02 flip (Task 24b),
# so verify-core's own production build already evaluates every GOO_ASSERT in
# the tree -- this target is no longer what makes them evaluated at all, it is
# the pre-release sweep against the DEBUG build specifically, which also
# forces every GOO_ASSERT on regardless of the GOO_ASSERT_OFF kill switch.
assert-corpus:
	@bash scripts/assert_corpus.sh

# arc-daemon-blocks-probe, arena-rss-probe and fpga-equiv-probe are the Bazel
# targets //tests/probes:arc_daemon_blocks_probe, :arena_rss_probe and
# :fpga_equiv_probe (in //:verify_core). Their Make recipes are deleted.

runtime_optimization_test_simple: $(TEST_UNIT_DIR)/runtime/runtime_optimization_test_simple.c $(SRCDIR)/types/runtime_optimization_simple.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)


runtime_optimization_demo_simple: $(TEST_DEMOS_DIR)/runtime_optimization_demo_simple.c $(SRCDIR)/types/runtime_optimization_simple.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)


# All optimization system tests
.PHONY: test-optimization-simple clean-tests

test-optimization-simple: runtime_optimization_test_simple
	@echo "Running simplified runtime optimization tests..."
	./runtime_optimization_test_simple


clean-tests:
	rm -f runtime_optimization_test runtime_optimization_demo contracts_test contract_proof_integration_test proof_generation_test param_escape_test block_escape_test arena_routing_test
	rm -f comptime_test comptime_types_test optimization_test pgo_test advanced_optimization_test advanced_macro_test derive_macro_test template_macro_test


# Work-Stealing Demo


# Dynamic Chunking Test


# Memory Safety Test


# Performance Monitoring Test


# Simple Performance Monitoring Test


# Parallel Capability Security Test


# Simple Capability Security Test


# Minimal Capability Security Test


# Capability-Only Test (no dependencies)
CAPABILITY_ONLY_TEST = $(BINDIR)/capability_only_test

test-capability-only: $(CAPABILITY_ONLY_TEST)
	@echo "Running capability-only security tests..."
	./$(CAPABILITY_ONLY_TEST)

$(CAPABILITY_ONLY_TEST): capability_only_test.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) -lm

# NUMA Scheduling Test


# Task 21.4 Advanced Channels Demo
TASK_21_4_DEMO = $(BINDIR)/task_21_4_advanced_channels_demo

test-task-21-4: $(TASK_21_4_DEMO)
	@echo "Running Task 21.4 Advanced Channel Patterns demo..."
	./$(TASK_21_4_DEMO)

$(TASK_21_4_DEMO): tests/examples/task_21_4_advanced_channels_demo.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) -lm

# Task 21.5 Deadlock Prevention Demo
TASK_21_5_DEMO = $(BINDIR)/task_21_5_deadlock_prevention_demo

test-task-21-5: $(TASK_21_5_DEMO)
	@echo "Running Task 21.5 Deadlock Prevention and Performance Optimization demo..."
	./$(TASK_21_5_DEMO)

$(TASK_21_5_DEMO): tests/examples/task_21_5_deadlock_prevention_demo.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) -lm

# Task 25.1 Async Runtime Demo


# Transparent Async Test


# Enhanced Structured Concurrency Test


# Enhanced Structured Concurrency Demo


# Async Resource Management Test


# Async Resource Management Demo


# Reactive Programming Test


# Reactive Programming Demo


# Compile-time execution test.
# `types.c` is required because comptime.c's comptime_value_get_type calls
# type_new. Without it the link fails with "Undefined symbols: _type_new".
# `errors/error.c` defines goo_error_new and friends that types.c references.
# `parser/parser_errors.c` defines parser_error which lexer.c calls via
# the bridge; otherwise we'd see an undefined-symbol cascade.
comptime_test: tests/test_comptime.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/comptime/comptime_value.c $(SRCDIR)/comptime/comptime_numeric.c $(SRCDIR)/comptime/comptime_intrinsics.c $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c $(SRCDIR)/types/types.c $(SRCDIR)/errors/error.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Compile-time types integration test
comptime_types_test: tests/test_comptime_types.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/comptime/comptime_value.c $(SRCDIR)/comptime/comptime_numeric.c $(SRCDIR)/comptime/comptime_intrinsics.c $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c $(SRCDIR)/types/types.c $(SRCDIR)/errors/error.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# Optimization directives framework test
optimization_test: tests/test_optimization.c $(SRC_OBJS)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -o $@ $^ $(LDFLAGS) $(LLVM_LDFLAGS)

# Profile-Guided Optimization test
pgo_test: tests/test_pgo.c $(SRC_OBJS)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -o $@ $^ $(LDFLAGS) $(LLVM_LDFLAGS)

# Advanced Optimization Strategies test
advanced_optimization_test: tests/test_advanced_optimization.c $(SRC_OBJS)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -o $@ $^ $(LDFLAGS) $(LLVM_LDFLAGS)

advanced_macro_test: tests/test_advanced_macro.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/comptime/comptime_value.c $(SRCDIR)/comptime/comptime_numeric.c $(SRCDIR)/comptime/comptime_intrinsics.c $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/types/types.c $(SRCDIR)/errors/error.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

derive_macro_test: tests/test_derive_macros.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/comptime/comptime_value.c $(SRCDIR)/comptime/comptime_numeric.c $(SRCDIR)/comptime/comptime_intrinsics.c $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/types/types.c $(SRCDIR)/errors/error.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

template_macro_test: tests/test_template_macros.c $(SRCDIR)/comptime/comptime.c $(SRCDIR)/comptime/comptime_value.c $(SRCDIR)/comptime/comptime_numeric.c $(SRCDIR)/comptime/comptime_intrinsics.c $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/types/types.c $(SRCDIR)/errors/error.c $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

qir-runner-probe: $(COMPILER)
	@command -v qir-runner >/dev/null || (echo "install qir-runner: cargo install qir-runner" && exit 1)
	@d=$$(mktemp -d) || exit 2; trap 'rm -rf "$$d"' EXIT; \
	  ./bin/goo --emit-qir examples/qir_teleport_probe.goo -o "$$d/teleport.ll" && \
	  qir-runner -f "$$d/teleport.ll" -e main -s 100 && \
	  ./bin/goo --emit-qir examples/qir_bitflip_qec_probe.goo -o "$$d/qec.ll" && \
	  qir-runner -f "$$d/qec.ll" -e main -s 100
.PHONY: qir-runner-probe


# compile-commands-current-probe is the Bazel suite
# //tests/probes:compile_commands_current_probe (in //:verify_core). Its Make
# recipe is deleted. No Make target reads build/compile_commands.json: the
# analyser lanes are Bazel actions, and findings_probe_selftest runs on
# synthetic files.

# The analyser lanes (gcc -fanalyzer, clang-tidy, cppcheck) are Bazel actions
# (tools/analysis.bzl, run by //tools/analysis:all_sarif), one action for each
# C file in the gcc and clang-tidy lanes. The Make recipes analyzer-lanes-probe
# and findings-probe that ran them over build/compile_commands.json are gone.
# //tests/probes:findings_probe, in //:verify_core, checks the lane outputs
# (the checks of the old analyzer-lanes-probe are its step 1) and applies the
# findings ratchet. The lane-count-probe below proves that no C file loses its
# lane output. scripts/analyzer_lanes_probe.sh keeps the cppcheck lane function
# that the Bazel action runs, and the self-tests below.
# analyzer-lanes-selftest is the test_suite //tests/probes:analyzer_lanes_selftest
# (the --self-test half and the --self-test-from-data half), in //:verify_core.
# Its Make recipe is deleted.

# The findings database (gcc, clang-tidy, cppcheck, the pthread-return-probe
# ratchet and the gate log) and its shrink-only gate are
# //tests/probes:findings_probe, a Bazel test in //:verify_core
# (scripts/findings_probe.sh --from-data). It reads the lane outputs from its
# data and runs no lane. Its self-test is //tests/probes:findings_probe_selftest,
# also in //:verify_core. The Make recipe of the self-test is deleted.
