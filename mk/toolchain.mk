# This file holds the host C compiler and the flags of each compile.

# ccache: cache object compilations so unchanged translation units aren't
# recompiled. The cache is content-addressed and lives in a per-user dir
# (~/.cache/ccache by default), so it is SHARED across git worktrees on the
# same machine — multiple parallel agents each get cache hits on TUs a sibling
# already built. Degrades gracefully: if ccache isn't on PATH, CCACHE is empty
# and CC is just the bare compiler. Override with `make CCACHE=`.
CCACHE ?= $(shell command -v ccache 2>/dev/null)
CC = $(CCACHE) gcc
# _GNU_SOURCE is a project-wide feature-test macro: it exposes mkstemp,
# pthread_rwlock_t, popen, etc. used across the runtime/proof/concurrency
# sources. It was only reaching the main build (via LLVM_CFLAGS); the many
# bespoke test targets that compile with $(CFLAGS) alone missed it and broke
# on "implicit declaration of mkstemp" / "unknown type pthread_rwlock_t".
# -I. lets sources that spell includes as "include/foo.h" (many concurrency
# and example tests do) resolve from the repo root; plain "foo.h" still
# resolves via -Iinclude. Both forms are in use; keeping both on the path
# avoids "fatal error: include/foo.h: No such file" in those targets.
# include/goo_assert.h is force-included next to xalloc.h so GOO_ASSERT,
# GOO_NEVER and GOO_ALWAYS are available in every TU with no #include churn.
# Since the 2026-09-02 flip (Task 24b), assertions are ON BY DEFAULT: this
# build compiles all three macros to a check that aborts, unless
# GOO_ASSERT_OFF is defined. GOO_DEBUG forces the check on regardless of
# GOO_ASSERT_OFF. GOO_COVERAGE keeps its own no-op / constant carve-out, so
# the coverage denominator is unaffected. See include/goo_assert.h for the
# four build modes and the reason for the default.
# WERROR stops the build on a warning (Power of Ten rule 10). It is a variable so
# a person with a newer compiler that adds warnings can build with `make WERROR=`.
# CI and verify-core use the default.
WERROR ?= -Werror
CFLAGS = -Wall -Wextra -Wpedantic $(WERROR) -std=c23 -g -I. -Iinclude -I/opt/homebrew/include -D_GNU_SOURCE -include include/xalloc.h -include include/goo_assert.h
LDFLAGS = -lm -pthread -ljson-c -lcurl -lz -L/opt/homebrew/lib

# Incremental, header-aware builds ("only rebuild what changed"). -MMD writes a
# .d file next to each .o listing every header that object includes
# (transitively); -MP adds phony targets for those headers so deleting one
# doesn't break the build. The .d files are -included further down, so editing a
# header (ast.h, types.h, codegen.h, runtime.h, ...) rebuilds EXACTLY the objects
# that include it — no more whole-tree `make clean` after a header edit, and no
# stale-object miscompiles. The .d files live in build/ and are removed by
# `make clean` along with the .o files.
DEPFLAGS = -MMD -MP

# The Apple-style blocks (^-syntax) build path was REMOVED on 2026-08-17.
# Exactly three sources used blocks — src/async/async_streams.c,
# src/concurrency/structured_concurrency.c and
# src/concurrency/structured_concurrency_enhanced.c — and none of them linked
# into bin/goo, bin/test_runner or lib/libgoo_runtime.a. All three moved to
# attic/src/, so the BLOCKS_CC / BLOCKS_CFLAGS / BLOCKS_LDFLAGS variables and
# the clang -fblocks -lBlocksRuntime dependency have no remaining user.
# Restoring any of those sources means restoring these three variables too.

# Coverage flags
COVERAGE_FLAGS = -fprofile-arcs -ftest-coverage
COVERAGE_LIBS = -lgcov
