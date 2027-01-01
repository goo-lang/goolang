# This file holds how Make turns sources into objects and programs.

# Main targets
COMPILER = $(BINDIR)/goo
ANALYZER = $(BINDIR)/goo-analyzer
TEST_RUNNER = $(BINDIR)/test_runner
# P5.5: goo-repl, goo-repl-enhanced, goo-lsp, goo-lsp-standalone, gmod,
# goo-debug-adapter, and goo-dashboard were quarantined out of the tree —
# each fabricated its results (hardcoded eval, demo menus, simulated PID,
# canned metrics) or did not compile (gmod). Recover from git history if a
# real implementation is ever built (see docs/2026-07-08-v1-roadmap.md
# post-v1 list). lsp_enhanced.c moved to attic/src/ide/ (see attic/README.md).
TEST_ERROR_REPORTING = $(BINDIR)/test_error_reporting

.PHONY: all clean test install lexer analyzer coverage-goo coverage-goo-selftest coverage-clean debug format check runtime-lib test-lexer test-codegen test-units release-decision-teeth escape-teeth escape-arm-coverage-selftest obj-header-tsan lexer-legacy
.PHONY: all clean test install lexer analyzer coverage-goo coverage-goo-selftest coverage-clean debug format check runtime-lib test-lexer test-codegen test-units release-decision-teeth escape-teeth escape-arm-coverage-selftest obj-header-tsan assert-corpus

all: lexer

# P0-1: the runtime archive is a prerequisite of a usable compiler. Without
# it, a fresh checkout builds bin/goo but the FIRST `goo foo.goo` fails to
# link ("cannot find lib/libgoo_runtime.a") because `make clean` removes
# build/ and bin/ but the archive lived only in lib/ as a stale prebuilt.
# Listing it here makes `make` (= all = lexer) build both.
# `lexer` itself is defined below, under "THE BUILD OF RECORD IS BAZEL".

# Minimal analyzer (lexer only).
#
# main_minimal.c lives in attic/src/, not src/. CLAUDE.md states the invariant
# that src/ holds what SHIPS or what a GATE exercises, and this file did
# neither: it is in no *_SRCS list that feeds GOO_SRCS, and `analyzer` is not
# in VERIFY_ALL_DEPS, so nothing ever built it under verify-core. The target
# still works; the source just no longer claims to be shipped code.
analyzer: $(ANALYZER)

$(ANALYZER): $(LEXER_SRCS) attic/src/main_minimal.c | $(BINDIR)
	$(CC) $(CFLAGS) -o $@ $^

# Create directories
$(BUILDDIR) $(BINDIR) $(LIBDIR):
	mkdir -p $@

# Bison rules. GROUPED TARGET (`&:`, GNU Make >= 4.3): one bison invocation
# produces BOTH parser.tab.c AND parser.tab.h. Without `&:` Make treats this as
# two independent targets sharing a recipe, and under `-j` can invoke bison
# twice concurrently for the two targets (or race it against an old duplicate
# rule for parser.tab.c alone — see the removed rule that used to live under
# "Parser generation" below). `&:` tells Make the single recipe produces every
# listed output, so it schedules bison once and blocks every consumer of
# either output until it finishes.
$(SRCDIR)/parser/parser.tab.c $(SRCDIR)/parser/parser.tab.h &: $(SRCDIR)/parser/parser.y
	bison -d -o $(SRCDIR)/parser/parser.tab.c $(SRCDIR)/parser/parser.y

# parser_actions.c, lexer_bridge.c and parser.tab.c itself all #include the
# generated parser.tab.h. On a clean build the per-object .d files (DEPFLAGS,
# below) don't exist yet, so Make can't know that from the .c sources alone —
# under `-j` it would race their compilation against bison (fails with
# "parser.tab.h: No such file or directory" or, if bison is mid-write,
# "YYSTYPE has no member / <TOKEN> undeclared"). An ORDER-ONLY prereq (`|`)
# forces parser.tab.h to exist first WITHOUT forcing a rebuild when the header
# legitimately changes — the .d files drive real header->object rebuilds once
# they exist. This is what makes `make -j` correct from a clean tree.
$(SRC_OBJS) $(TEST_FRAMEWORK_OBJ) $(RUNTIME_OBJS): | $(SRCDIR)/parser/parser.tab.h

# Object file compilation
$(BUILDDIR)/%.o: $(SRCDIR)/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) $(DEPFLAGS) -c $< -o $@

$(BUILDDIR)/compiler/%.o: $(COMPILERDIR)/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Test framework object compilation
$(BUILDDIR)/framework/%.o: $(TEST_FRAMEWORK_DIR)/%.c | $(BUILDDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LLVM_CFLAGS) $(DEPFLAGS) -c $< -o $@

# Pull in the compiler-generated header dependencies (see DEPFLAGS). These files
# don't exist on a fresh checkout; Make treats absent `-include` files as
# non-fatal and generates them on the first build via the rules above, so the
# first build is a normal full build and every build after it is header-aware.
-include $(SRC_OBJS:.o=.d) $(TEST_FRAMEWORK_OBJ:.o=.d) $(RUNTIME_OBJS:.o=.d)

# Main compiler executable
goo: $(COMPILER)
