# The directory of this Makefile. Set FIRST, before any include changes
# MAKEFILE_LIST; the GOO_VERSION read below depends on it.
MAKEFILE_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

# Each part has one responsibility, which its first line states. The order is
# part of the behaviour: the first rule that Make reads is the default goal, and
# pattern rules with an equal stem apply in the order of their definition.
MK_PARTS := \
	mk/toolchain.mk \
	mk/llvm.mk \
	mk/sources.mk \
	mk/runtime.mk \
	mk/objects.mk \
	mk/build.mk \
	mk/tests.mk \
	mk/gates.mk \
	mk/teeth.mk \
	mk/coverage.mk \
	mk/fuzz.mk \
	mk/sim.mk \
	mk/maintenance.mk \
	mk/release.mk \

include $(addprefix $(MAKEFILE_DIR),$(MK_PARTS))

# stdlib Phase 0 Task 1: import resolver (GOOROOT + package .go discovery).
# Plain C probe — NOT a .goo golden (no compiler pipeline involvement yet),
# so it compiles/links resolver_probe.c directly against import_resolver.c
# rather than going through $(COMPILER)/$(RUNTIME_LIB) like the .goo probes
# above. Not part of `verify`: this task is self-contained groundwork, no
# compiler-pipeline change to gate yet.
# Full aggregate probe net — the single source of truth for `verify`'s
# dependency list (per `verification_gates.md`). Extend THIS list when a
# new gate is promoted in; do not add a second literal list anywhere else
# (verify-core below derives from it, so a second list would drift).
#
# comptime-probe joined the net once M11 closed (commits 605acaf,
# 47b5ca2, d7bc61c); m10-probe joined as M10-probe-gate-v2 once
# struct literals shipped (commit 1adab3c) — same promotion pattern.
VERIFY_ALL_DEPS := \
    yield-stress \
    release-decision-teeth \
    escape-teeth \
    escape-arm-coverage-selftest \
    obj-header-tsan \
    warning-count-probe \
    stdlib-coverage-drift \
    goo0-goldens-fresh \
    stdlib-api-ratchet-selftest \
    far-transport-asan \
    far-jacobi-probe \
    no-skip-probe \
    flag-parity-probe \
    flip-probe \
    repro-build-probe \
    symlink-escape-lint \
    verify-core-split-probe \
    lane-count-probe \
    podman-image-probe

# verify-core = VERIFY_ALL_DEPS minus the heavy-toolchain set. This is the
# authoritative podman-free gate: green on any machine, no container runtime
# required. Use it for pre-push everywhere; use `verify` (below) only where
# podman is set up.
#
# stdlib-api-ratchet-selftest needs no toolchain. It is heavy in TIME: about
# 225 s. It reads every probe script, so a one-line script edit would rerun it,
# past the Task 12 budget (b) of 180 s for such a rerun. It runs in
# verify-nightly and verify only.
#
# Gates that need a toolchain verify-core deliberately does not assume:
# repro-build-probe and podman-image-probe both need podman. Both belong in
# `verify`, never in `verify-core`.
HEAVY_DEPS       := repro-build-probe podman-image-probe stdlib-api-ratchet-selftest
VERIFY_CORE_DEPS := $(filter-out $(HEAVY_DEPS),$(VERIFY_ALL_DEPS))

# verify-core has two halves. A gate is in the BAZEL half when its row in
# tools/families.tsv has a bazel_target AND a red_control (not `-`); //:verify_core
# lists those targets. Every other gate stays in the Make half. Half membership
# is per gate, not per family. verify-core-split-probe proves each gate is in
# exactly one half, because a text merge of two family PRs can drop a line.
VERIFY_BAZEL_GATES := $(shell awk -F'\t' '$$1 != "gate" && $$3 != "-" && $$4 != "-" {print $$1}' tools/families.tsv)
VERIFY_MAKE_DEPS   := $(filter-out $(VERIFY_BAZEL_GATES),$(VERIFY_CORE_DEPS))

# verify-nightly is the name that .github/workflows/nightly.yml runs. It is the
# same set as `verify`: the podman reproducible-build gates and the sanitizer
# gates (obj-header-tsan, far-transport-asan) too. The analyser lanes are Bazel
# actions now (//tests/probes:findings_probe, in //:verify_core).

.PHONY: verify verify-core verify-nightly

# A gate whose tool is missing must FAIL, never print SKIPPED and pass: a gate
# that tested nothing reads as green. GOO_PROBE_NO_SKIP=1 is the convention
# every skipping gate honours (scripts/arc_reassign_probe.sh). A target-specific
# variable reaches the prerequisites, so each gate under these three targets
# sees it. no-skip-probe proves the Make gates that once skipped now fail. The
# gates that moved to Bazel (the two valgrind self-tests, archive-determinism-probe)
# are proved by tools/no_skip_bazel_probe.sh.
# The two halves of verify-core are in the list, because a CI job calls each one by itself.
verify verify-core verify-nightly verify-core-bazel verify-core-make: export GOO_PROBE_NO_SKIP = 1

verify-nightly: verify

# Exits non-zero on any failure. Use this on cross-cutting changes;
# use individual targets when iterating on a specific area.
#
# The Bazel half is the first prerequisite, as its own target, so make reads
# its real exit status (never a pipe's) and a serial run stops before the Make
# half when it is red. Under -j the halves may overlap.
# tools/bazel_local.sh adds the host fingerprint; NOCACHE=1 adds
# --nocache_test_results. --config=hermetic is the default since plan Task 12
# (.bazelrc, "--config=hermetic"): a test sees only what its target declares.
# On a host that blocks unprivileged user namespaces (Ubuntu 24.04 AppArmor)
# linux-sandbox cannot start and the run FAILS; it does not fall back. Allow
# them first: sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0.
verify-core: verify-core-bazel verify-core-make
	@echo ""
	@echo "verify-core: ALL GREEN GATES PASSED"

.PHONY: verify-core-bazel verify-core-make
# The targets that compile C read CC_PROBE (.bazelrc:72 sets /usr/bin/gcc).
# The recipe passes the compiler of THIS make run, so `make CC=gcc-14` tests
# with gcc-14, not with a gcc that rejects -std=c23. A command-line flag wins
# over the .bazelrc line. The ccache word is dropped: CC_PROBE is one command.
VERIFY_BAZEL_CC = $(strip $(filter-out %ccache,$(CC)))
# What the Bazel half tests. A CI job that runs a part of the suite gives
# --target_pattern_file (tools/ci_shard.py) and a build event file here, on the
# command line of make. `:=` and not `?=`: the environment must not change the suite.
VERIFY_BAZEL_TARGETS := //:verify_core
verify-core-bazel:
	@cc_path="$$(command -v $(VERIFY_BAZEL_CC))"; \
	if [ -z "$$cc_path" ]; then \
	  echo "verify-core-bazel: the compiler '$(VERIFY_BAZEL_CC)' (from CC) is not on PATH" >&2; \
	  exit 2; \
	fi; \
	echo "verify-core-bazel: CC_PROBE=$$cc_path"; \
	tools/bazel_local.sh test $(VERIFY_BAZEL_TARGETS) --config=hermetic --test_env=CC_PROBE="$$cc_path"

# The three mutation harnesses run in parallel with each other, then the other
# gates run in sequence. The harnesses are safe together because each one writes
# to a private TEETH_DIR (see the teeth rules), and the shared objects are built
# once by the first sub-make, before any harness recipe starts. The other gates
# are NOT safe under one -j: no-skip-probe runs `make obj-header-tsan`, which
# writes the same bin/obj_header_tsan as the gate obj-header-tsan. Both lists
# derive from VERIFY_MAKE_DEPS, so a gate that moves to Bazel needs no second
# edit. tools/verify_core_split_probe.sh reads both variables.
VERIFY_MAKE_PARALLEL := $(filter escape-teeth escape-arm-coverage-selftest release-decision-teeth,$(VERIFY_MAKE_DEPS))
VERIFY_MAKE_SERIAL   := $(filter-out $(VERIFY_MAKE_PARALLEL),$(VERIFY_MAKE_DEPS))

# Each step stops the recipe on a non-zero status. A step with nothing to run is
# skipped, because `make -j3` with no target would build the default goal.
verify-core-make:
	@if [ -n "$(VERIFY_MAKE_PARALLEL)" ]; then \
	  $(MAKE) -j3 $(VERIFY_MAKE_PARALLEL) || exit $$?; \
	fi; \
	if [ -n "$(VERIFY_MAKE_SERIAL)" ]; then \
	  $(MAKE) $(VERIFY_MAKE_SERIAL) || exit $$?; \
	fi

verify: verify-core-bazel $(VERIFY_ALL_DEPS)
	@echo ""
	@echo "verify: ALL GREEN GATES PASSED"
