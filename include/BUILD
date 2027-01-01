load("@rules_cc//cc:defs.bzl", "cc_library")

# HEADERS ARE TARGETS, so that --features=layering_check can refuse something.
#
# The measurement that forced this, 2026-08-30: with a single :headers blob
# exporting all 79 headers to every target, `bazel build //... --config=clang
# --features=layering_check` reported 0 violations. Not because the code is
# clean -- because nothing CAN violate a dep that exports everything. A gate
# that cannot fail is indistinguishable from one that passes.
#
# TEETH ARE CLANG-ONLY, also measured. The gcc toolchain does not declare the
# feature and Bazel drops --features=layering_check without a word, so the
# defect in //testing/layering builds clean under the default config. Run the
# check under --config=clang or do not claim it ran.
#
# GRANULARITY. One target per header where the src/ decomposition made the
# distinction real, and one target per group where the headers are genuinely
# coupled: codegen.h and codegen_cfctx.h include each other, so they cannot be
# separated, and the runtime trio is one unit. The deps below are each header's
# own #include list, read from the file rather than assumed.
#
# NOT REPRESENTED HERE: contracts.h, dependent_types.h, panic_free.h and
# runtime_optimization.h. Each is included only by a .c file that no Bazel
# target compiles -- the probe-only set named in CLAUDE.md -- so none of them
# constrains this graph. Nothing declares them, and nothing needs to.
#
# THERE IS NO BLOB. //include:headers was deleted once its last consumer was
# migrated. Do not add one back: a dep that exports every header makes
# layering_check unable to refuse anything, which is where this started.

# The two headers Makefile:23 forces into every translation unit. They are
# declared as hdrs so Bazel treats them as inputs: a -include flag alone would
# compile, but an edit to goo_assert.h would rebuild nothing.
cc_library(
    name = "prelude",
    hdrs = [
        "goo_assert.h",
        "xalloc.h",
    ],
    visibility = ["//visibility:public"],
)

# The two C-fixture probes (task 14) read this as a FILE, through -I, not as
# a cc_library dep -- they compile throwaway fixtures against it with a bare
# shell compiler, not with Bazel's own C++ rules.
exports_files(["goo_assert.h"])

# Every header, as FILES, for the probe gates that compile src/ sources
# with a shell C compiler through -Iinclude. The cc_library targets above
# serve Bazel's own compile; this serves a bash -I flag.
#
# **/*.h, not *.h: include/errors, include/package, include/parser,
# include/test and include/types are subdirectories with no BUILD of their
# own, so they belong to this same package -- and the generated parser's
# own prologue spells #include "parser/parser_actions.h", so a probe that
# compiles it needs those to resolve too, the same reasoning src/parser's
# probe_sources filegroup already applies to itself.
filegroup(
    name = "probe_headers",
    srcs = glob(["**/*.h"]),
    visibility = ["//tests/probes:__pkg__"],
)

# ---------------------------------------------------------------------------
# Leaves
# ---------------------------------------------------------------------------

cc_library(
    name = "token_h",
    hdrs = ["token.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "diagnostic_h",
    hdrs = ["diagnostic.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":token_h"],
)

cc_library(
    name = "error_h",
    hdrs = ["errors/error.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

# platform.h is NOT here. It lives in src/runtime/ beside its own .c file, and
# the old glob(["**/*.h"]) never picked it up either -- declaring it here was a
# missing input, which is how the strict migration found it.
cc_library(
    name = "qsim_h",
    hdrs = ["qsim.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

# The two headers that the compiler shares with the runtime. They are not in :runtime_h, so
# that src/codegen does not compile again after a change of runtime.h.
cc_library(
    name = "object_layout_h",
    hdrs = ["object_layout.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "qir_sim_limits_h",
    hdrs = ["qir_sim_limits.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "runtime_h",
    hdrs = [
        "far_transport.h",
        "float_format.h",
        "runtime.h",
    ],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":object_layout_h",
        ":platform_detect_h",
        ":qir_sim_limits_h",
    ],
)

# The OS seam (deterministic-simulation task 1). Two implementations, never
# linked together: src/runtime/goo_os_posix.c and src/runtime/sim/sim_os.c.
cc_library(
    name = "goo_os_h",
    hdrs = ["goo_os.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":runtime_h"],
)

cc_library(
    name = "goo_file_h",
    hdrs = ["goo_file.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "import_resolver_h",
    hdrs = ["import_resolver.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "json_writer_h",
    hdrs = ["json_writer.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "platform_detect_h",
    hdrs = ["platform_detect.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "program_dump_h",
    hdrs = ["program_dump.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":release_decision_h",
    ],
)

# ---------------------------------------------------------------------------
# Front end
# ---------------------------------------------------------------------------

cc_library(
    name = "ast_h",
    hdrs = ["ast.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":token_h"],
)

cc_library(
    name = "lexer_h",
    hdrs = ["lexer.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":token_h"],
)

cc_library(
    name = "parser_h",
    hdrs = [
        "parser.h",
        "parser/parser_actions.h",
        "parser/parser_errors.h",
    ],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":error_h",
        ":token_h",
    ],
)

cc_library(
    name = "types_h",
    hdrs = ["types.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":ast_h"],
)

cc_library(
    name = "comptime_h",
    hdrs = ["comptime.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":types_h",
    ],
)

cc_library(
    name = "sim_seed_run_h",
    hdrs = ["sim_seed_run.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":sim_driver_h"],
)

cc_library(
    name = "sim_driver_h",
    hdrs = ["sim_driver.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

# The names of the simulator's faults, for the compiler and the simulator.
cc_library(
    name = "sim_faults_h",
    hdrs = ["sim_faults.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
)

cc_library(
    name = "test_discovery_h",
    hdrs = ["test_discovery.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":ast_h"],
)

# ---------------------------------------------------------------------------
# The type checker's own headers, one per library in //src/types. This is the
# granularity that makes layering_check say something about the decomposition:
# terminating_stmt.c includes types.h and nothing else, and a future edit that
# reaches for escape_core.h is now a build error rather than a review comment.
# ---------------------------------------------------------------------------

cc_library(
    name = "embedding_h",
    hdrs = ["embedding.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "shim_signatures_h",
    hdrs = ["shim_signatures.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "ownership_checker_h",
    hdrs = ["ownership_checker.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "init_functions_h",
    hdrs = ["init_functions.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "init_order_h",
    hdrs = ["init_order.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "lane_ownership_h",
    hdrs = ["lane_ownership.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "qir_ownership_h",
    hdrs = ["qir_ownership.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "nonretaining_h",
    hdrs = ["nonretaining.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":ast_h"],
)

cc_library(
    name = "escape_core_h",
    hdrs = ["escape_core.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":ast_h"],
)

cc_library(
    name = "param_escape_h",
    hdrs = ["param_escape.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":ast_h"],
)

cc_library(
    name = "block_escape_h",
    hdrs = ["block_escape.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":param_escape_h",
    ],
)

cc_library(
    name = "local_escape_h",
    hdrs = ["local_escape.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":escape_core_h",
        ":param_escape_h",
    ],
)

cc_library(
    name = "release_decision_h",
    hdrs = ["release_decision.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":escape_core_h",
        ":local_escape_h",
        ":param_escape_h",
    ],
)

cc_library(
    name = "returns_fresh_h",
    hdrs = ["returns_fresh.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":local_escape_h",
        ":param_escape_h",
    ],
)

# ---------------------------------------------------------------------------
# Back end. codegen.h and codegen_cfctx.h include EACH OTHER, so they are one
# target and cannot be otherwise. value_scope.h joins them because it includes
# codegen.h and nothing else does.
# ---------------------------------------------------------------------------

cc_library(
    name = "c_abi_h",
    hdrs = ["c_abi.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [":types_h"],
)

cc_library(
    name = "extern_check_h",
    hdrs = ["extern_check.h"],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":types_h",
    ],
)

cc_library(
    name = "extern_codegen_h",
    hdrs = ["extern_codegen.h"],
    includes = ["."],
    visibility = ["//src/codegen:__pkg__"],
    deps = [":codegen_h"],
)

cc_library(
    name = "freestanding_h",
    hdrs = ["freestanding.h"],
    includes = ["."],
    visibility = [
        "//src/codegen:__pkg__",
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
    ],
    deps = [":codegen_h"],
)

# The contract that the C program of a freestanding object includes. No file of the
# compiler includes it, and the probe compiles it with the pinned clang.
exports_files(
    ["goo_freestanding.h"],
    visibility = ["//tests/probes:__pkg__"],
)

cc_library(
    name = "codegen_h",
    hdrs = [
        "codegen.h",
        "codegen_cfctx.h",
        "value_scope.h",
    ],
    includes = ["."],
    visibility = ["//visibility:public"],
    deps = [
        ":ast_h",
        ":types_h",
    ],
)
