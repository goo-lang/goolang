# This file holds the repository chores that no build needs.

# bin/test_runner was REMOVED on 2026-08-17. Its five unit-test files all
# tested frameworks that never linked into bin/goo, and it never invoked the
# compiler. Both the tests and their 35 modules are in attic/. See `test:`.


# Install local git hooks (one-time, per clone). Points core.hooksPath at the
# tracked .githooks/ dir so the scripts are version-controlled and shared.
#   pre-commit -> make test (~1s)   pre-push -> make verify + make test (~10s)
# These replace GitHub Actions as the test gate (this repo doesn't pay for CI).
# Bypass any hook in an emergency with `git commit/push --no-verify`.
.PHONY: hooks
hooks:
	@chmod +x .githooks/pre-commit .githooks/pre-push
	@git config core.hooksPath .githooks
	@echo "git hooks installed: core.hooksPath=.githooks (pre-commit: make test, pre-push: make verify + test)"

# Clean
clean:
	rm -rf $(BUILDDIR) $(BINDIR)
	rm -f $(SRCDIR)/parser/parser.tab.c $(SRCDIR)/parser/parser.tab.h $(SRCDIR)/parser/parser.yy.c

# (P5.7: test-interface retired — test_interface_system.c no longer compiled
# against the current framework headers, and the interface/protocol framework
# it exercised is unlinked from bin/goo since P5.6. Recover from git history
# if the framework is ever revived.)


# Development Workflow Tools
PROFILER_TOOL = $(BINDIR)/goo-profiler
DOC_GENERATOR = $(BINDIR)/goo-docs
HEALTH_DASHBOARD = $(BINDIR)/goo-health

# Complete development workflow toolchain
# (test-tool removed: its source tools/test_runner/main.c was never created;
# the pipeline is asserted by the golden suites and tests/cli/cli_test.sh.)
dev-tools: profiler doc-generator health-dashboard

# Integrated profiler
profiler: $(PROFILER_TOOL)

$(PROFILER_TOOL): tools/profiler/main.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $< -lpthread

# Documentation generator
doc-generator: $(DOC_GENERATOR)

$(DOC_GENERATOR): tools/doc_generator/main.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $<

# Project health dashboard
health-dashboard: $(HEALTH_DASHBOARD)

$(HEALTH_DASHBOARD): tools/health_dashboard/main.c
	@mkdir -p $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $< -lpthread

format:
	find $(SRCDIR) $(INCDIR) -name "*.c" -o -name "*.h" | xargs clang-format -i

check:
	cppcheck --enable=all $(SRCDIR)

# RTTI concrete-type-switch plan, Task 3 — retired by the interface-target
# RTTI plan's Task 3: this probe used to lock in that `case Interface:` in a
# type switch stayed compile-rejected pending its own codegen primitive.
# That primitive (codegen_interface_target_match, interface_codegen.c) now
# backs all three interface-target shapes — single-return `x.(Interface)`
# (Task 1), comma-ok `v, ok := x.(Interface)` (Task 2), and `case Interface:`
# (Task 3, see examples/iface_target_switch.goo) — so there is no longer a
# still-rejected sub-case for this probe to exercise; it was removed rather
# than narrowed further (mirrors the ta_ifacetarget/rtti_rej_assert removals
# in Tasks 1–2's commits).

# Regenerate the Go-stdlib coverage report (docs/stdlib-coverage.json).
# Scores supported symbols against $GOROOT/api/go1*.txt. Needs `go` on PATH.
.PHONY: stdlib-coverage stdlib-coverage-drift goo0-goldens-fresh stdlib-api-ratchet-selftest
stdlib-coverage:
	python3 scripts/stdlib-coverage.py --write-snapshot

# Scan the C compiler/runtime source with snare's memory-safety rules and fail on
# any finding not in scripts/safety-baseline.txt. Local-only gate (see
# docs/SAFETY_SCAN.md). Needs the snare checkout at ../semgrep-competitor (override
# with SNARE_DIR=) and jq.
.PHONY: safety
safety:
	@bash scripts/safety-scan.sh

# doc-claims-probe, probe-teeth-probe, census-current-probe and
# targets-current-probe are Bazel tests now (//tests/probes:doc_claims_probe,
# probe_teeth_probe, census_current_probe, targets_current_probe), in
# //:verify_core. Their Make recipes are deleted. The two derivation gates
# call no bazel: probe_census.sh calls parity.sh --list-make-gates, which
# returns before list_bazel_tests.

# Scan the C compiler/runtime source against the adopted MISRA C:2012 subset and
# fail on any violation not in scripts/misra-baseline.txt. Local-only gate (see
# docs/misra/README.md for the policy and docs/misra/deviations/ for the eleven
# project deviations). Needs cppcheck and a rule-text file built from a licensed
# copy of the standard — docs/misra/tools/README.md explains how. Deliberately
# NOT part of verify-core: the rule text is copyrighted and cannot be committed,
# so the gate cannot run on a fresh checkout.
.PHONY: misra misra-baseline
misra:
	@bash scripts/misra-scan.sh

misra-baseline:
	@bash scripts/misra-scan.sh --update-baseline
