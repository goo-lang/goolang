# This file holds the mutation controls of the analysis passes.

# Arena leg Task 7b: per-alloc-site block-escape decisions (table-driven,
# 15-row test matrix — see docs/superpowers/specs/2026-07-07-arena-7b-
# block-escape-decision-design.md). Modeled on param_escape_test above.
# T4: the release decision — the first ARC verdict a consumer acts on by
# FREEING. Modelled on local_escape_test above.
# Diagnostic printer: the one place a user-facing compiler message gets its
# `file:line:col: severity: message` shape, snippet and caret.
# T4 teeth. scripts/release_decision_teeth.sh deletes one condition at a time
# and asserts that a row goes RED. verify-core runs it, so it must NEVER write
# to the tracked tree: a killed run that left a file of the release decision
# mutated would make the next build compile the mutant silently. So the script
# writes each mutant to a scratch directory and points RELEASE_DECISION_SRC at
# it, and the rules below compile that copy in place of the normal object.
#
# The binary is DELIBERATELY not release_decision_test. Under `make -j` the
# ordinary suite can run at the same time, and it must never find a mutant
# behind its own name.
#
# The release decision has four files. RELEASE_TEETH_FILE names the one that the mutant replaces.
RELEASE_TEETH_FILE ?= release_decision
RELEASE_DECISION_SRC ?= $(SRCDIR)/types/$(RELEASE_TEETH_FILE).c

# Where every teeth object AND every teeth test binary goes. Each mutation
# harness passes its own private TEETH_DIR, so the three harnesses can run at the
# same time. They used to share build/teeth/ and write the same
# local_core_teeth_test in the repository root (escape_teeth.sh and
# escape_arm_coverage.sh both build it, from different CORE_ESCAPE_SRC). The shared
# compiler objects stay in $(BUILDDIR): a private BUILDDIR would rebuild the whole
# compiler in each harness.
TEETH_DIR ?= $(BUILDDIR)/teeth

# No DEPFLAGS here, unlike every other object rule. A .d file would record the
# scratch source path, and the next build would die once that path is gone.
# Nothing -includes this object's dependencies (see the -include line above).
$(TEETH_DIR)/$(RELEASE_TEETH_FILE).o: $(RELEASE_DECISION_SRC) | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -c $< -o $@

# The binary is a file under $(TEETH_DIR). The bare name stays as a phony alias,
# so `make release_decision_teeth_test` still builds it.
.PHONY: release_decision_teeth_test
release_decision_teeth_test: $(TEETH_DIR)/release_decision_teeth_test

$(TEETH_DIR)/release_decision_teeth_test: $(TEST_UNIT_DIR)/types/release_decision_test.c \
                             $(TEETH_DIR)/$(RELEASE_TEETH_FILE).o \
                             $(filter-out $(BUILDDIR)/types/$(RELEASE_TEETH_FILE).o,$(SRC_OBJS))
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -o $@ $^ $(LDFLAGS) $(LLVM_LDFLAGS)

# $(SRC_OBJS) is a prerequisite so that the top-level make builds the shared
# objects ONE time, before any harness starts. A nested make then finds them up
# to date and only reads them. Three harnesses in parallel must not each write
# the same object.
release-decision-teeth: $(SRC_OBJS)
	@echo "Running T4 release-decision mutation teeth..."
	./scripts/release_decision_teeth.sh

# Escape-pass teeth. The three suites above (param/block/local-escape-test) run
# in verify-core and had NO teeth until this: none of them had ever been shown
# able to fail. scripts/escape_arm_coverage.sh mutates for all three, but only
# src/types/escape_core.c — the SHARED engine. Each pass also owns its hooks,
# its source-seeding and its site/local discovery, and nothing mutated those.
#
# Same two disciplines as the release-decision rules above:
#   1. The tracked tree is NEVER written. Each mutant goes to a scratch file and
#      <PASS>_ESCAPE_SRC points this object rule at that copy instead.
#   2. The mutant object REPLACES the real one on the link line (filter-out). If
#      both were linked the gate would measure nothing.
#
# One eval'd template rather than three copied blocks: a fix to this recipe must
# not have to land three times. That copy-drift is the #274 defect class, which
# left a mutation dead for two months with the verdict line unchanged.
define ESCAPE_TEETH_RULES
$(2)_ESCAPE_SRC ?= $$(SRCDIR)/types/$(1)_escape.c

# No DEPFLAGS, for the reason the release-decision object rule gives: a .d file
# would record the scratch source path, and the next build would die once that
# path is gone.
$$(TEETH_DIR)/$(1)_escape.o: $$($(2)_ESCAPE_SRC) | $$(BUILDDIR)
	@mkdir -p $$(dir $$@)
	$$(CC) $$(CFLAGS) $$(LLVM_CFLAGS) -c $$< -o $$@

# DELIBERATELY not $(1)_escape_test. Under `make -j` the ordinary suite can run
# at the same time, and it must never find a mutant behind its own name.
# The bare name is a phony alias of the file under $$(TEETH_DIR).
.PHONY: $(1)_escape_teeth_test
$(1)_escape_teeth_test: $$(TEETH_DIR)/$(1)_escape_teeth_test

$$(TEETH_DIR)/$(1)_escape_teeth_test: $$(TEST_UNIT_DIR)/types/$(1)_escape_test.c \
                        $$(TEETH_DIR)/$(1)_escape.o \
                        $$(filter-out $$(BUILDDIR)/types/$(1)_escape.o,$$(SRC_OBJS))
	@mkdir -p $$(dir $$@)
	$$(CC) $$(CFLAGS) $$(LLVM_CFLAGS) -o $$@ $$^ $$(LDFLAGS) $$(LLVM_LDFLAGS)
endef

$(eval $(call ESCAPE_TEETH_RULES,param,PARAM))
$(eval $(call ESCAPE_TEETH_RULES,block,BLOCK))
$(eval $(call ESCAPE_TEETH_RULES,local,LOCAL))

# ADR 0005: the REASON axis mutates the SHARED engine, not a pass's own source,
# so it cannot use the rules above — those swap src/types/<pass>_escape.c. This
# swaps src/types/escape_core.c instead and links it in place of the ordinary
# object, so the suite sees a mutated engine and its own unmodified pass.
#
# ALL THREE PASSES GET A RULE as of 2026-08-02, and the reason changed.
# Originally only `local` had one: it is the only suite whose rows assert a
# reason SET, so it is the only one a renamed REASON can move, and param/block
# would report UNGUARDED for all eleven reason entries — true, and useless.
#
# scripts/escape_arm_coverage.sh needs all three for a DIFFERENT axis. It
# mutates an ARM of the shared engine, not a reason, and every pass reads every
# arm, so a deleted `case` must be shown to move whichever suite covers it.
# That script used to mutate the TRACKED src/types/escape_core.c in place and
# restore it from a trap — and its own header records the run where that trap
# DESTROYED uncommitted work. These rules are what let it stop.
CORE_ESCAPE_SRC ?= $(SRCDIR)/types/escape_core.c

# No DEPFLAGS, same reason as the pass rule above: a .d file would record the
# scratch source path and the next build would die once that path is gone.
$(TEETH_DIR)/escape_core.o: $(CORE_ESCAPE_SRC) | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) -c $< -o $@

# One template, three passes — NOT three copied blocks. Copy-drift across
# near-identical blocks is the #274 defect class, which left a mutation dead for
# two months while its verdict line kept printing.
#
# DELIBERATELY not <pass>_escape_test, for the reason the pass rule gives: under
# `make -j` the ordinary suite can run at the same time and must never find a
# mutant behind its own name.
define CORE_TEETH_RULES
# The bare name is a phony alias of the file under $$(TEETH_DIR).
.PHONY: $(1)_core_teeth_test
$(1)_core_teeth_test: $$(TEETH_DIR)/$(1)_core_teeth_test

$$(TEETH_DIR)/$(1)_core_teeth_test: $$(TEST_UNIT_DIR)/types/$(1)_escape_test.c \
                      $$(TEETH_DIR)/escape_core.o \
                      $$(filter-out $$(BUILDDIR)/types/escape_core.o,$$(SRC_OBJS))
	@mkdir -p $$(dir $$@)
	$$(CC) $$(CFLAGS) $$(LLVM_CFLAGS) -o $$@ $$^ $$(LDFLAGS) $$(LLVM_LDFLAGS)
endef

$(eval $(call CORE_TEETH_RULES,param))
$(eval $(call CORE_TEETH_RULES,block))
$(eval $(call CORE_TEETH_RULES,local))

escape-teeth: $(SRC_OBJS)
	@echo "Running escape-pass mutation teeth (param, block, local, reasons)..."
	./scripts/escape_teeth.sh

# THE SEVEN CONTROLS of the arm-coverage harness, and ONLY those.
#
# The controls are what prove the harness can report a NEGATIVE. A matrix that
# can only ever print COVERED is not an instrument, and control 7 was found
# FAILING in a worktree during the ADR 0005 work -- it had gone stale because
# the suite it measures got BETTER, and nothing was running it.
#
# THE FULL MATRIX IS DELIBERATELY NOT HERE. It rebuilds and re-runs three suites
# for each of 17 arms per mode, which is tens of minutes against verify-core's
# ~2. The self-test is 11s with a warm ccache. Measured, both.
#
# This became gateable on 2026-08-02, when the script stopped mutating the
# tracked src/types/escape_core.c and started writing every mutant to a scratch
# copy that CORE_ESCAPE_SRC points the build at.
escape-arm-coverage-selftest: $(COMPILER) $(SRC_OBJS)
	@echo "Running escape-arm-coverage self-test (7 controls)..."
	./scripts/escape_arm_coverage.sh --self-test
