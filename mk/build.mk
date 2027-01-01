# This file holds the commands that produce a compiler.

# Compiler binary does not link the test framework — it's a runtime concern
# for test runners.
#
# This comment used to say include/test/test_framework.h was missing and that
# TEST_FRAMEWORK_OBJ therefore failed to build. Both halves are false: the
# header was reconstructed and `make build/framework/test_framework.o` exits 0.
# The framework is unused because nothing calls it, not because it is broken —
# see the note on the unit-test link set below, and the header comment in
# tests/unit/goo_check.h for why auto-discovery is not wanted here.
# THE VERSION. One source: src/compiler/version.bzl, which Bazel reads too.
# Override for a release: make GOO_VERSION=0.2.0 lexer. The override reaches
# Bazel as --//src/compiler:version, so both builds stamp the same string, and
# src/compiler/options.c has no fallback literal that could drift.
#
# DELIBERATELY NOT DERIVED FROM `git describe`. The reproducible-build gate
# builds `git archive HEAD`, which carries no .git, so anything derived inside
# the build resolves differently in and out of the container and breaks byte
# identity. A caller passes the value in, exactly as scripts/podman_build.sh
# already does for SOURCE_DATE_EPOCH.
#
# The path is relative to this Makefile, not to the working directory, and an
# empty read is NOT a parse-time error (MAKEFILE_DIR is set on the first
# line of this file, before any -include can change MAKEFILE_LIST): self-tests copy this Makefile into
# scratch trees without src/compiler/, and they must still parse it. The two
# rules that stamp the version refuse an empty one instead.
GOO_VERSION_FILE := $(MAKEFILE_DIR)src/compiler/version.bzl
ifeq ($(origin GOO_VERSION),undefined)
GOO_VERSION := $(shell sed -n 's/^GOO_VERSION = "\([^"]*\)"$$/\1/p' '$(GOO_VERSION_FILE)' 2>/dev/null)
endif
GOO_VERSION_DEFINE = -DGOO_VERSION='"$(GOO_VERSION)"'
REQUIRE_GOO_VERSION = @test -n '$(GOO_VERSION)' || { echo "GOO_VERSION is empty: $(GOO_VERSION_FILE) has no line GOO_VERSION = \"x.y.z\"" >&2; exit 2; }

# ---------------------------------------------------------------------------
# THE BUILD OF RECORD IS BAZEL (spec D5, plan Task 8).
#
# `make lexer` runs tools/bazel_lexer.sh: tools/bazel_local.sh builds
# //src/compiler:goo and //src/runtime:goo_runtime_archive with --config=local
# (the host fingerprint and the shared disk cache), and the script copies each
# output to $(COMPILER) and $(RUNTIME_LIB) ONLY when `cmp -s` reports a
# difference. An unchanged binary keeps its mtime, so nothing that lists
# $(COMPILER) as a prerequisite re-runs for no reason.
#
# Bazel, through bazelisk, is REQUIRED. Without it `make lexer` fails with one
# line that names bazelisk. Make's variables reach Bazel this way:
#   CC=gcc-14     NOTHING. Bazel compiles with the pinned clang 23.1.5 and lld
#                 of the LLVM download (MODULE.bazel, .bazelrc "Compiler").
#                 CC is the compiler of the Make rules: lexer-legacy, debug,
#                 the coverage build and the unit tests. A CC set on the
#                 command line makes tools/bazel_local.sh print one note line.
#   BAZEL_CC=host --config=host_cc, the host gcc and the host llvm-config, for
#                 comparison runs only. With it, CC=gcc-14 becomes
#                 --repo_env=CC=/usr/bin/gcc-14 (a closed map in
#                 tools/bazel_local.sh; an unknown CC is an error that names it)
#   WERROR=       --config=nowerror
#   GOO_VERSION=x --//src/compiler:version=x
#   NOCACHE=1     --nocache_test_results (tools/bazel_local.sh)
# CCACHE is dropped: Bazel keeps its own action cache, and the ccache shims
# cannot write inside the sandbox (.bazelrc, "Compiler").
#
# $(COMPILER) and $(RUNTIME_LIB) are PRODUCTS of the phony `lexer`. Their
# empty recipe runs after `lexer` on every invocation, and GNU Make then reads
# their mtime again, so a rule that depends on them rebuilds only when the
# copy really changed the file.
#
# `make lexer-legacy` keeps the previous compile rules, writing to
# $(LEGACY_DIR)/bin/goo and $(LEGACY_DIR)/lib/libgoo_runtime.a and NEVER to
# bin/ or lib/. The self-building gates use it (they measure A build, not THE
# build; see docs/superpowers/plans/2026-11-27-make-callers-audit.md), and it
# is the rollback path. It stays until the gate-family migration ends.
# ---------------------------------------------------------------------------
BAZEL_LEXER = tools/bazel_lexer.sh
BAZEL_CC ?=
# The CC that a person SET (command line or `make -e`), without ccache, for
# tools/bazel_local.sh. Empty for this file's own default, so a plain
# `make lexer` prints no note.
LEXER_CC = $(if $(filter command% environment%,$(origin CC)),$(strip $(filter-out %ccache,$(CC))))

lexer:
	$(REQUIRE_GOO_VERSION)
	@CC='$(LEXER_CC)' BAZEL_CC='$(BAZEL_CC)' WERROR='$(WERROR)' GOO_VERSION='$(GOO_VERSION)' \
	  $(BAZEL_LEXER) '$(COMPILER)' '$(RUNTIME_LIB)' '$(SIM_ARCHIVE)'

$(COMPILER) $(RUNTIME_LIB): lexer
	@:

# Runtime library
runtime-lib: $(RUNTIME_LIB)

# ---------------------------------------------------------------------------
# The legacy compile rules (`make lexer-legacy`). LEGACY_DIR follows BUILDDIR,
# so a gate that builds in a sandbox (BUILDDIR=build/warning-count/...) gets its
# legacy outputs inside that sandbox too.
# ---------------------------------------------------------------------------
LEGACY_DIR ?= $(BUILDDIR)/legacy
LEGACY_COMPILER = $(LEGACY_DIR)/bin/goo
LEGACY_RUNTIME_LIB = $(LEGACY_DIR)/lib/libgoo_runtime.a

lexer-legacy: $(LEGACY_COMPILER) $(LEGACY_RUNTIME_LIB)

# The version define is ON THE LINK LINE, which compiles COMPILER_SRCS, and not
# a target-specific CFLAGS. A target-specific variable reaches every
# prerequisite too, so the old `$(COMPILER): CFLAGS += -DGOO_VERSION=...` put
# the define on all of GOO_OBJS whenever bin/goo was what built them. Bazel
# defines it on the three COMPILER_SRCS only, and tools/flag_parity.sh
# compares every file.
$(LEGACY_COMPILER): $(GOO_OBJS) $(COMPILER_SRCS)
	$(REQUIRE_GOO_VERSION)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(GOO_VERSION_DEFINE) $(LLVM_CFLAGS) $(COMPILER_SRCS) $(GOO_OBJS) -o $@ $(LDFLAGS) $(LLVM_LDFLAGS)

# Makefile itself is a prerequisite: this recipe's own flags (the -D fix
# below) determine the archive's bytes. Without listing it, editing the
# recipe alone leaves a stale archive on disk and `make lexer-legacy` reports
# "Nothing to be done" instead of re-linking with the corrected flags.
$(LEGACY_RUNTIME_LIB): $(RUNTIME_OBJS) $(NNG_LIB) Makefile $(MK_PARTS)
	@mkdir -p $(dir $@)
	rm -f $@
	# -D: zero member mtime/uid/gid/mode. Without it two builds seconds apart
	# produce archives differing by 206 bytes while every member is identical.
	{ echo "create $@"; \
	  for o in $(RUNTIME_OBJS); do echo "addmod $$o"; done; \
	  echo "addlib $(NNG_LIB)"; \
	  echo "save"; echo "end"; } | ar -D -M
	ranlib -D $@

# Development helpers
# -DGOO_DEBUG is what actually turns the asserts on. -DDEBUG was here from the
# start and NO source file has ever read it — a grep for #ifdef DEBUG across
# src/ and include/ returns nothing. It is kept only so an out-of-tree caller
# passing DEBUG keeps working.
# A GOO_DEBUG compiler, built by the legacy rules in its OWN object directory
# and never into bin/goo (scripts/assert_corpus.sh reads it). Its own BUILDDIR,
# because the objects in build/ are up to date for Make and would be linked
# without GOO_DEBUG; only COMPILER_SRCS, compiled on the link line, would carry it,
# and `goo --version` would then report "asserts: on" for a build whose
# asserts are mostly compiled out. Output: $(DEBUG_BUILDDIR)/legacy/bin/goo.
DEBUG_BUILDDIR ?= $(BUILDDIR)/debug
debug:
	@$(MAKE) --no-print-directory BUILDDIR='$(DEBUG_BUILDDIR)' GOO_DEBUG_BUILD=1 lexer-legacy

ifeq ($(GOO_DEBUG_BUILD),1)
CFLAGS += -DDEBUG -DGOO_DEBUG -O0
endif
