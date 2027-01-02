# This file holds the file list of each link set.

# Directories
SRCDIR = src
INCDIR = include
TESTDIR = tests
BUILDDIR = build
BINDIR = bin
LIBDIR = lib
COMPILERDIR = $(SRCDIR)/compiler

# Test subdirectories
TEST_UNIT_DIR = $(TESTDIR)/unit
TEST_INTEGRATION_DIR = $(TESTDIR)/integration
TEST_FRAMEWORK_DIR = $(TESTDIR)/framework
TEST_DEMOS_DIR = $(TESTDIR)/demos

# Source files (lexer + parser + AST + types + error handling + test framework)
# A long list has one file on each line, in sorted order, so two branches that each add a
# file rarely get a merge conflict. The empty line after the last file ends the list.
LEXER_SRCS = $(SRCDIR)/lexer/lexer.c $(SRCDIR)/lexer/token.c
PARSER_SRCS = \
	$(SRCDIR)/parser/lexer_bridge.c \
	$(SRCDIR)/parser/parser.tab.c \
	$(SRCDIR)/parser/parser_actions.c \
	$(SRCDIR)/parser/parser_errors.c \
	$(SRCDIR)/parser/parser_state.c \

AST_SRCS = $(SRCDIR)/ast/ast.c $(SRCDIR)/ast/ast_constructors.c $(SRCDIR)/ast/json_writer.c $(SRCDIR)/ast/directives.c
TYPES_SRCS = \
	$(SRCDIR)/types/block_escape.c \
	$(SRCDIR)/types/c_abi.c \
	$(SRCDIR)/types/const_fold.c \
	$(SRCDIR)/types/const_int.c \
	$(SRCDIR)/types/const_range.c \
	$(SRCDIR)/types/embedding.c \
	$(SRCDIR)/types/escape_core.c \
	$(SRCDIR)/types/eval_order.c \
	$(SRCDIR)/types/builtin_call_checker.c \
	$(SRCDIR)/types/call_checker.c \
	$(SRCDIR)/types/expression_checker.c \
	$(SRCDIR)/types/generic_call_checker.c \
	$(SRCDIR)/types/literal_checker.c \
	$(SRCDIR)/types/member_checker.c \
	$(SRCDIR)/types/operator_checker.c \
	$(SRCDIR)/types/extern_check.c \
	$(SRCDIR)/types/init_functions.c \
	$(SRCDIR)/types/init_order.c \
	$(SRCDIR)/types/lane_ownership.c \
	$(SRCDIR)/types/local_escape.c \
	$(SRCDIR)/types/nonretaining.c \
	$(SRCDIR)/types/operator_types.c \
	$(SRCDIR)/types/ownership_checker.c \
	$(SRCDIR)/types/package_exports.c \
	$(SRCDIR)/types/package_scope.c \
	$(SRCDIR)/types/param_escape.c \
	$(SRCDIR)/types/qir_ownership.c \
	$(SRCDIR)/types/fpga_check.c \
	$(SRCDIR)/types/release_decision.c \
	$(SRCDIR)/types/release_bindings.c \
	$(SRCDIR)/types/release_holders.c \
	$(SRCDIR)/types/release_ownership.c \
	$(SRCDIR)/types/returns_fresh.c \
	$(SRCDIR)/types/shim_signatures.c \
	$(SRCDIR)/types/tc_context.c \
	$(SRCDIR)/types/tc_fctx.c \
	$(SRCDIR)/types/terminating_stmt.c \
	$(SRCDIR)/types/type_checker.c \
	$(SRCDIR)/types/type_set.c \
	$(SRCDIR)/types/declaration_checker.c \
	$(SRCDIR)/types/defined_type.c \
	$(SRCDIR)/types/function_checker.c \
	$(SRCDIR)/types/interface_checker.c \
	$(SRCDIR)/types/package_checker.c \
	$(SRCDIR)/types/statement_checker.c \
	$(SRCDIR)/types/switch_checker.c \
	$(SRCDIR)/types/type_syntax.c \
	$(SRCDIR)/types/type_identity.c \
	$(SRCDIR)/types/types.c \
	$(SRCDIR)/types/scope.c \
	$(SRCDIR)/types/type_messages.c \
	$(SRCDIR)/types/type_predicates.c \
	$(SRCDIR)/types/type_relations.c \
	$(SRCDIR)/types/type_substitution.c \
	$(SRCDIR)/types/untyped_const.c \

CODEGEN_SRCS = \
	$(SRCDIR)/codegen/alloc.c \
	$(SRCDIR)/codegen/arc_locals.c \
	$(SRCDIR)/codegen/backend_emit.c \
	$(SRCDIR)/codegen/backend_freestanding.c \
	$(SRCDIR)/codegen/backend_link.c \
	$(SRCDIR)/codegen/backend_target.c \
	$(SRCDIR)/codegen/binary_ops.c \
	$(SRCDIR)/codegen/call_arguments.c \
	$(SRCDIR)/codegen/call_codegen.c \
	$(SRCDIR)/codegen/builtin_call_codegen.c \
	$(SRCDIR)/codegen/format_codegen.c \
	$(SRCDIR)/codegen/library_call_codegen.c \
	$(SRCDIR)/codegen/method_call_codegen.c \
	$(SRCDIR)/codegen/print_codegen.c \
	$(SRCDIR)/codegen/runtime_call_codegen.c \
	$(SRCDIR)/codegen/cfctx.c \
	$(SRCDIR)/codegen/codegen.c \
	$(SRCDIR)/codegen/codegen_context.c \
	$(SRCDIR)/codegen/coerce.c \
	$(SRCDIR)/codegen/composite_codegen.c \
	$(SRCDIR)/codegen/fixed_values.c \
	$(SRCDIR)/codegen/index_codegen.c \
	$(SRCDIR)/codegen/match_codegen.c \
	$(SRCDIR)/codegen/selector_codegen.c \
	$(SRCDIR)/codegen/constant_strings.c \
	$(SRCDIR)/codegen/defer_frame.c \
	$(SRCDIR)/codegen/element_access.c \
	$(SRCDIR)/codegen/equality.c \
	$(SRCDIR)/codegen/error_union_codegen.c \
	$(SRCDIR)/codegen/error_unions.c \
	$(SRCDIR)/codegen/escape_prepass.c \
	$(SRCDIR)/codegen/evaluation_order.c \
	$(SRCDIR)/codegen/expression_codegen.c \
	$(SRCDIR)/codegen/assignment_codegen.c \
	$(SRCDIR)/codegen/operator_codegen.c \
	$(SRCDIR)/codegen/extern_codegen.c \
	$(SRCDIR)/codegen/extern_decl.c \
	$(SRCDIR)/codegen/extern_symbols.c \
	$(SRCDIR)/codegen/freestanding.c \
	$(SRCDIR)/codegen/function_codegen.c \
	$(SRCDIR)/codegen/comma_ok_codegen.c \
	$(SRCDIR)/codegen/constant_codegen.c \
	$(SRCDIR)/codegen/variable_codegen.c \
	$(SRCDIR)/codegen/function_frame.c \
	$(SRCDIR)/codegen/function_values.c \
	$(SRCDIR)/codegen/generator.c \
	$(SRCDIR)/codegen/held_calls.c \
	$(SRCDIR)/codegen/generic_instance.c \
	$(SRCDIR)/codegen/instance_names.c \
	$(SRCDIR)/codegen/interface_codegen.c \
	$(SRCDIR)/codegen/interface_convert.c \
	$(SRCDIR)/codegen/local_slots.c \
	$(SRCDIR)/codegen/lowlevel_codegen.c \
	$(SRCDIR)/codegen/map_key.c \
	$(SRCDIR)/codegen/map_slots.c \
	$(SRCDIR)/codegen/monomorphize.c \
	$(SRCDIR)/codegen/nil_check.c \
	$(SRCDIR)/codegen/no_heap.c \
	$(SRCDIR)/codegen/nullable_codegen.c \
	$(SRCDIR)/codegen/package_values.c \
	$(SRCDIR)/codegen/qasm3_codegen.c \
	$(SRCDIR)/codegen/fpga_codegen.c \
	$(SRCDIR)/codegen/release_calls.c \
	$(SRCDIR)/codegen/runtime_functions.c \
	$(SRCDIR)/codegen/scope_exit.c \
	$(SRCDIR)/codegen/start_codegen.c \
	$(SRCDIR)/codegen/statement_codegen.c \
	$(SRCDIR)/codegen/defer_codegen.c \
	$(SRCDIR)/codegen/go_codegen.c \
	$(SRCDIR)/codegen/loop_codegen.c \
	$(SRCDIR)/codegen/multi_assign_codegen.c \
	$(SRCDIR)/codegen/return_codegen.c \
	$(SRCDIR)/codegen/select_codegen.c \
	$(SRCDIR)/codegen/switch_codegen.c \
	$(SRCDIR)/codegen/static_data.c \
	$(SRCDIR)/codegen/symbols.c \
	$(SRCDIR)/codegen/type_mapping.c \
	$(SRCDIR)/codegen/value_format.c \
	$(SRCDIR)/codegen/value_scope.c \
	$(SRCDIR)/codegen/values.c \
	$(SRCDIR)/codegen/wasm.c \

RUNTIME_SRCS = \
	$(SRCDIR)/runtime/arena.c \
	$(SRCDIR)/runtime/channels.c \
	$(SRCDIR)/runtime/concurrency.c \
	$(SRCDIR)/runtime/confirmed.c \
	$(SRCDIR)/runtime/deadlock.c \
	$(SRCDIR)/runtime/defer.c \
	$(SRCDIR)/runtime/float_format.c \
	$(SRCDIR)/runtime/goo_os_posix.c \
	$(SRCDIR)/runtime/platform.c \
	$(SRCDIR)/runtime/qir_sim.c \
	$(SRCDIR)/runtime/qsim.c \
	$(SRCDIR)/runtime/runtime.c \
	$(SRCDIR)/runtime/sync.c \
	$(SRCDIR)/runtime/sync_shim.c \
	$(SRCDIR)/runtime/testing.c \
	$(SRCDIR)/runtime/time_shim.c \

ERROR_SRCS = $(SRCDIR)/errors/error.c $(SRCDIR)/errors/diagnostic.c
# Only import_resolver.c from package/ is part of the compiler. The rest of
# the directory (IPFS/registry/p2p modules) is compiled by nothing and has
# pre-existing build breakage (e.g. gateway_intelligence.c's stale
# ipfs_gateway_create call); the broken gmod CLI itself was quarantined in
# P5.5. Wiring a real package manager is post-v1
# (docs/2026-07-08-v1-roadmap.md).
PACKAGE_SRCS = $(SRCDIR)/package/import_resolver.c
TEST_FRAMEWORK_SRCS = $(TEST_FRAMEWORK_DIR)/test_framework.c

COMPTIME_SRCS = \
	$(SRCDIR)/comptime/comptime.c \
	$(SRCDIR)/comptime/comptime_intrinsics.c \
	$(SRCDIR)/comptime/comptime_numeric.c \
	$(SRCDIR)/comptime/comptime_types.c \
	$(SRCDIR)/comptime/comptime_value.c \

CURRENT_SRCS = $(LEXER_SRCS) $(PARSER_SRCS) $(AST_SRCS) $(TYPES_SRCS) $(CODEGEN_SRCS) $(RUNTIME_SRCS) $(ERROR_SRCS) $(PACKAGE_SRCS) $(COMPTIME_SRCS)
# program_dump.c is driver-layer on purpose: it reads the AST, the type table
# and the release plan, so it lives beside goo.c rather than under src/ast/,
# where it would be an upward edge into src/types and src/lexer.
COMPILER_SRCS = \
	$(COMPILERDIR)/goo.c \
	$(COMPILERDIR)/options.c \
	$(COMPILERDIR)/package_graph.c \
	$(COMPILERDIR)/run_program.c \
	$(COMPILERDIR)/test_program.c \
	$(COMPILERDIR)/program_dump.c \
	$(COMPILERDIR)/sim_driver.c \
	$(COMPILERDIR)/sim_network_report.c \
	$(COMPILERDIR)/sim_seed_run.c \
	$(COMPILERDIR)/test_discovery.c \

SRC_OBJS = $(CURRENT_SRCS:$(SRCDIR)/%.c=$(BUILDDIR)/%.o)
TEST_FRAMEWORK_OBJ = $(TEST_FRAMEWORK_SRCS:$(TEST_FRAMEWORK_DIR)/%.c=$(BUILDDIR)/framework/%.o)
OBJS = $(SRC_OBJS) $(TEST_FRAMEWORK_OBJ)

# ---------------------------------------------------------------------------
# P5.6: bin/goo links ONLY the reachable set below. The full TYPES_SRCS /
# COMPTIME_SRCS / IDE_SRCS lists above still feed OBJS for the standalone
# test targets that exercise the unlinked frameworks (constraint inference,
# concept generics, HKT, flow analysis, reference manager, ...) — dropping a
# module HERE quarantines it from the shipped compiler without deleting its
# tests. The membership test is symbols, not headers: a module joins this
# list only if the link otherwise fails with an undefined reference.
# ---------------------------------------------------------------------------
# channel_checker.c dropped from the shipped set 2026-08-08. The coverage
# measurement showed ZERO branches taken across 810 fixtures, and a static check
# then found ZERO external callers for every one of its nine exported functions,
# with its header included nowhere. Channels, select and close are probe-gated
# and work, so their type checking happens on another path. Kept in TYPES_SRCS
# for the standalone test targets.
GOO_TYPES_SRCS = \
	$(SRCDIR)/types/block_escape.c \
	$(SRCDIR)/types/c_abi.c \
	$(SRCDIR)/types/const_fold.c \
	$(SRCDIR)/types/const_int.c \
	$(SRCDIR)/types/const_range.c \
	$(SRCDIR)/types/embedding.c \
	$(SRCDIR)/types/escape_core.c \
	$(SRCDIR)/types/eval_order.c \
	$(SRCDIR)/types/builtin_call_checker.c \
	$(SRCDIR)/types/call_checker.c \
	$(SRCDIR)/types/expression_checker.c \
	$(SRCDIR)/types/generic_call_checker.c \
	$(SRCDIR)/types/literal_checker.c \
	$(SRCDIR)/types/member_checker.c \
	$(SRCDIR)/types/operator_checker.c \
	$(SRCDIR)/types/extern_check.c \
	$(SRCDIR)/types/init_functions.c \
	$(SRCDIR)/types/init_order.c \
	$(SRCDIR)/types/lane_ownership.c \
	$(SRCDIR)/types/local_escape.c \
	$(SRCDIR)/types/nonretaining.c \
	$(SRCDIR)/types/operator_types.c \
	$(SRCDIR)/types/ownership_checker.c \
	$(SRCDIR)/types/package_exports.c \
	$(SRCDIR)/types/package_scope.c \
	$(SRCDIR)/types/param_escape.c \
	$(SRCDIR)/types/qir_ownership.c \
	$(SRCDIR)/types/fpga_check.c \
	$(SRCDIR)/types/release_decision.c \
	$(SRCDIR)/types/release_bindings.c \
	$(SRCDIR)/types/release_holders.c \
	$(SRCDIR)/types/release_ownership.c \
	$(SRCDIR)/types/returns_fresh.c \
	$(SRCDIR)/types/shim_signatures.c \
	$(SRCDIR)/types/tc_context.c \
	$(SRCDIR)/types/tc_fctx.c \
	$(SRCDIR)/types/terminating_stmt.c \
	$(SRCDIR)/types/type_checker.c \
	$(SRCDIR)/types/type_set.c \
	$(SRCDIR)/types/declaration_checker.c \
	$(SRCDIR)/types/defined_type.c \
	$(SRCDIR)/types/function_checker.c \
	$(SRCDIR)/types/interface_checker.c \
	$(SRCDIR)/types/package_checker.c \
	$(SRCDIR)/types/statement_checker.c \
	$(SRCDIR)/types/switch_checker.c \
	$(SRCDIR)/types/type_syntax.c \
	$(SRCDIR)/types/type_identity.c \
	$(SRCDIR)/types/types.c \
	$(SRCDIR)/types/scope.c \
	$(SRCDIR)/types/type_messages.c \
	$(SRCDIR)/types/type_predicates.c \
	$(SRCDIR)/types/type_relations.c \
	$(SRCDIR)/types/type_substitution.c \
	$(SRCDIR)/types/untyped_const.c \

# P5.6 quarantine, extended 2026-08-08 by the coverage measurement.
# ergonomic_errors.c took ZERO branches across all 810 fixtures, and a static
# check found no caller anywhere in src/ for any of its entry points. It depends
# on error.c and nothing depends on it, so dropping it from the shipped set is a
# one-way cut. Its 222 branches were padding the denominator of every coverage
# number this project takes. Kept in ERROR_SRCS for the standalone test targets.
GOO_ERROR_SRCS = $(SRCDIR)/errors/error.c $(SRCDIR)/errors/diagnostic.c
GOO_COMPTIME_SRCS = \
	$(SRCDIR)/comptime/comptime.c \
	$(SRCDIR)/comptime/comptime_intrinsics.c \
	$(SRCDIR)/comptime/comptime_numeric.c \
	$(SRCDIR)/comptime/comptime_types.c \
	$(SRCDIR)/comptime/comptime_value.c \

GOO_SRCS = $(LEXER_SRCS) $(PARSER_SRCS) $(AST_SRCS) $(GOO_TYPES_SRCS) $(CODEGEN_SRCS) $(RUNTIME_SRCS) $(GOO_ERROR_SRCS) $(PACKAGE_SRCS) $(GOO_COMPTIME_SRCS)
GOO_OBJS = $(GOO_SRCS:$(SRCDIR)/%.c=$(BUILDDIR)/%.o)

# Runtime library
RUNTIME_LIB = $(LIBDIR)/libgoo_runtime.a
# The simulator archive that `make lexer` installs beside the runtime archive.
# Not SIM_RUNTIME_LIB: that one is the Make-built archive in $(BUILDDIR).
SIM_ARCHIVE = $(LIBDIR)/libgoo_runtime_sim.a
# Runtime library must include every translation unit referenced by
# the runtime entrypoints. runtime.o's goo_init/goo_exit call into
# deadlock.o, and concurrency.o calls channels/sync/platform — leaving
# any of these out fails the link of even a hello-world executable.
RUNTIME_OBJS = \
	$(BUILDDIR)/runtime/arena.o \
	$(BUILDDIR)/runtime/channels.o \
	$(BUILDDIR)/runtime/concurrency.o \
	$(BUILDDIR)/runtime/confirmed.o \
	$(BUILDDIR)/runtime/deadlock.o \
	$(BUILDDIR)/runtime/defer.o \
	$(BUILDDIR)/runtime/far_transport.o \
	$(BUILDDIR)/runtime/file_posix.o \
	$(BUILDDIR)/runtime/file_table.o \
	$(BUILDDIR)/runtime/file_wait.o \
	$(BUILDDIR)/runtime/float_format.o \
	$(BUILDDIR)/runtime/goo_os_posix.o \
	$(BUILDDIR)/runtime/io.o \
	$(BUILDDIR)/runtime/os_error.o \
	$(BUILDDIR)/runtime/os_file.o \
	$(BUILDDIR)/runtime/platform.o \
	$(BUILDDIR)/runtime/qir_sim.o \
	$(BUILDDIR)/runtime/qsim.o \
	$(BUILDDIR)/runtime/runtime.o \
	$(BUILDDIR)/runtime/sync.o \
	$(BUILDDIR)/runtime/sync_shim.o \
	$(BUILDDIR)/runtime/testing.o \
	$(BUILDDIR)/runtime/time_shim.o \
