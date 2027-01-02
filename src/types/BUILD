load("//tools:defs.bzl", "goo_cc_library")

# //src/compiler:goo_wrong_release compiles a copy of this file with one wrong rule.
exports_files(
    [
        "release_decision.c",
        "release_decision_internal.h",
    ],
    visibility = ["//src/compiler:__pkg__"],
)

# VISIBILITY IS THE BOUNDARY, and every value below was measured rather than
# chosen. `bazel query "rdeps(//..., <target>, 1)"`, 2026-08-30:
#
#   private            embedding, escape_core, eval_order, nonretaining, tc_context,
#                      tc_fctx, types -- no consumer outside this package
#   + unit suites      block_escape, local_escape, param_escape,
#                      release_decision, shim_signatures, terminating_stmt
#   + compiler         package_exports
#   + codegen          c_abi
#   + codegen/compiler frontend
#
# Bazel refuses a violation at ANALYSIS time, before anything compiles.
# //testing/layering:visibility_violation is the deliberate defect that proves
# it, and it is tagged manual so `bazel build //...` never expands to it.
#
# Re-measure before widening one. A target that needs to be public is usually a
# target that has grown a second job.

# The escape/release analysis units. Each compiles with no LLVM and no parser,
# which is why they are here in phase 1.
#
# Their TEST suites are NOT here. tests/unit/types/*_test.c all include
# parser.h and call parse_input() and type_check(): they parse real Goo source
# and type-check it before asserting on the analysis. That drags in the
# bison-generated parser, so the four suites are phase 2 work.
#
# They were first sent to phase 3 on the grounds that type_checker.c "has 7
# LLVM references". Every one is inside a // comment. LLVM enters this tree
# through include/codegen.h and include/codegen_cfctx.h only, and reaches the
# 14 files in src/codegen/ plus the driver in src/compiler/ -- nothing here.

# The escape/release analysis units, with their REAL dependency edges.
#
# Measured with nm on the Make-built objects, 2026-08-25:
#
#   nonretaining      (leaf)
#   escape_core       -> nonretaining
#   param_escape      -> escape_core
#   block_escape      -> escape_core, param_escape
#   local_escape      -> escape_core, param_escape
#   returns_fresh     -> param_escape, local_escape
#   release_decision  -> param_escape, local_escape, returns_fresh
#
# Acyclic, and none of it is visible in the Makefile, which links $(SRC_OBJS)
# as one flat set. Phase 1 declared all five as leaves with no deps and put
# nonretaining.c inside :frontend; that linked locally only because Bazel's
# lld path passes --start-lib, which makes archive order irrelevant. CI's
# gcc-14 does not, and reported undefined references to
# goo_callee_is_non_retaining and the local_escape_* family.
#
# None of these compile with LLVM or the parser.

goo_cc_library(
    name = "nonretaining",
    srcs = ["nonretaining.c"],
    visibility = ["//visibility:private"],
    deps = [
        ":shim_signatures",
        ":types",
        "//include:nonretaining_h",
        "//include:shim_signatures_h",
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "escape_core",
    srcs = ["escape_core.c"],
    visibility = ["//visibility:private"],
    deps = [
        ":nonretaining",
        "//include:escape_core_h",
        "//include:nonretaining_h",
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "param_escape",
    srcs = ["param_escape.c"],
    visibility = [
        "//tests/unit/codegen:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
    deps = [
        ":escape_core",
        "//include:escape_core_h",
        "//include:nonretaining_h",
        "//include:param_escape_h",
        "//include:token_h",
        "//include:types_h",
        "//src/ast",
    ],
)

goo_cc_library(
    name = "block_escape",
    srcs = ["block_escape.c"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        ":escape_core",
        ":param_escape",
        "//include:block_escape_h",
        "//include:escape_core_h",
        "//include:nonretaining_h",
        "//include:token_h",
        "//src/ast",
    ],
)

goo_cc_library(
    name = "local_escape",
    srcs = ["local_escape.c"],
    visibility = [
        "//tests/unit/codegen:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
    deps = [
        ":escape_core",
        ":param_escape",
        "//include:escape_core_h",
        "//include:local_escape_h",
        "//include:nonretaining_h",
        "//include:token_h",
        "//src/ast",
    ],
)

goo_cc_library(
    name = "returns_fresh",
    srcs = ["returns_fresh.c"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        ":local_escape",
        ":nonretaining",
        ":param_escape",
        ":shim_signatures",
        "//include:nonretaining_h",
        "//include:returns_fresh_h",
        "//include:shim_signatures_h",
        "//include:token_h",
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "release_decision",
    srcs = [
        "release_bindings.c",
        "release_decision.c",
        "release_decision_internal.h",
        "release_holders.c",
        "release_ownership.c",
    ],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        ":local_escape",
        ":nonretaining",
        ":param_escape",
        ":returns_fresh",
        "//include:local_escape_h",
        "//include:nonretaining_h",
        "//include:param_escape_h",
        "//include:release_decision_h",
        "//include:returns_fresh_h",
        "//include:shim_signatures_h",
        "//include:types_h",
    ],
)

# The three leaves that were inside :frontend, now declared on their own.
#
# Measured with nm on the Bazel-built objects, 2026-08-30. The whole package is
# 16 files and 37 inter-file edges. Seven of them form ONE cycle -- embedding,
# expression_checker, expression_helpers, lane_ownership, ownership_checker,
# shim_signatures, type_checker -- and Bazel cannot express a cycle, so a
# coarse target is the only legal description of those. These three are not in
# it. They have no outgoing edge to any other file in this package at all:
#
#   types             14 libc symbols + comptime_value  (//src/comptime)
#   terminating_stmt   1 libc symbol
#   tc_fctx            1 libc symbol
#
# Nothing here is a source change. The files were always leaves; the coarse
# target was hiding it. What it buys is a handle: a cc_test can only name a
# target that exists, which is why the six acyclic units above have four unit
# suites between them and the ten files inside :frontend had none.
#
# Re-take the measurement before moving a file out of :frontend. A file that
# looks like a leaf in the source can still close a cycle through a symbol the
# reader did not think to look for.

goo_cc_library(
    name = "types",
    srcs = [
        "scope.c",
        "type_identity.c",
        "type_messages.c",
        "type_predicates.c",
        "type_relations.c",
        "type_substitution.c",
        "types.c",
        "types_internal.h",
    ],
    visibility = ["//src/comptime:__pkg__"],
    deps = [
        "//include:comptime_h",
        "//include:diagnostic_h",
        "//include:types_h",
        "//src/comptime:comptime_value",
        "//src/errors:diagnostic",
    ],
)

goo_cc_library(
    name = "terminating_stmt",
    srcs = ["terminating_stmt.c"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "eval_order",
    srcs = ["eval_order.c"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "tc_fctx",
    srcs = ["tc_fctx.c"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:types_h",
    ],
)

# The TypeChecker accessors, lifted out of type_checker.c so they stop closing
# the cycle. See the file header for the four edges this cuts and for the rule
# about what may live there. Depends on :types and on nothing else in this
# package, which is the property that makes the cut work. comptime_value is in
# another package: name_is_user_shadowed asks it for the functions of the program.
goo_cc_library(
    name = "tc_context",
    srcs = ["tc_context.c"],
    visibility = ["//visibility:private"],
    deps = [
        ":types",
        "//include:comptime_h",
        "//include:types_h",
        "//src/comptime:comptime_value",
    ],
)

# The two files the accessor extraction freed. Both were in the seven-file
# cycle, and both left it the moment their single edge into type_checker.c
# became an edge into :tc_context. Measured with nm after the cut: each reaches
# :tc_context and :types and nothing else in this package.
goo_cc_library(
    name = "embedding",
    srcs = ["embedding.c"],
    visibility = ["//visibility:private"],
    deps = [
        ":tc_context",
        ":types",
        "//include:embedding_h",
    ],
)

goo_cc_library(
    name = "shim_signatures",
    srcs = ["shim_signatures.c"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        ":tc_context",
        ":types",
        "//include:shim_signatures_h",
    ],
)

# What sync, os, qir, testing and time export without the signature table. type_checker.c uses it.
goo_cc_library(
    name = "package_exports",
    srcs = ["package_exports.c"],
    hdrs = ["package_exports.h"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        ":tc_context",
        ":types",
        "//include:types_h",
    ],
)

# The package whose code is checked or compiled, and the names that this code sees.
goo_cc_library(
    name = "package_scope",
    srcs = ["package_scope.c"],
    hdrs = ["package_scope.h"],
    visibility = [
        "//src/codegen:__pkg__",
        "//src/compiler:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
    deps = [
        ":types",
        "//include:comptime_h",
        "//include:types_h",
        "//src/comptime",
    ],
)

# The arithmetic of an integer constant. It uses nothing of this package but the type GooConstInt.
goo_cc_library(
    name = "const_int",
    srcs = ["const_int.c"],
    hdrs = ["const_int.h"],
    visibility = ["//tests/unit/types:__pkg__"],
    deps = [
        "//include:token_h",
        "//include:types_h",
    ],
)

# Does a constant fit the range of its type?
goo_cc_library(
    name = "const_range",
    srcs = ["const_range.c"],
    hdrs = ["const_range.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":types",
        "//include:types_h",
    ],
)

# The value of a constant expression. It calls up only through TypeChecker.resolve_pending_decl.
goo_cc_library(
    name = "const_fold",
    srcs = ["const_fold.c"],
    hdrs = ["const_fold.h"],
    visibility = ["//src/codegen:__pkg__"],
    deps = [
        ":const_int",
        ":const_range",
        ":tc_context",
        ":types",
        "//include:types_h",
        "//src/ast",
    ],
)

# An untyped constant gets the type of its context.
goo_cc_library(
    name = "untyped_const",
    srcs = ["untyped_const.c"],
    hdrs = ["untyped_const.h"],
    visibility = ["//src/codegen:__pkg__"],
    deps = [
        ":const_fold",
        ":const_range",
        ":tc_context",
        ":types",
        "//include:types_h",
        "//src/ast",
    ],
)

# The types that a constraint such as `~int | ~string` permits.
goo_cc_library(
    name = "type_set",
    srcs = ["type_set.c"],
    hdrs = ["type_set.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":tc_context",
        ":types",
        "//include:types_h",
    ],
)

# The type rules of the binary operators.
goo_cc_library(
    name = "operator_types",
    srcs = ["operator_types.c"],
    hdrs = ["operator_types.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":tc_context",
        ":type_set",
        ":types",
        "//include:types_h",
    ],
)

# The full front-end type checker: Makefile:119 GOO_TYPES_SRCS, minus the five
# units already declared above as their own libraries, which are picked up as
# deps instead. Splitting them out is deliberate -- it is the fine-grained
# boundary the Makefile's single $(SRC_OBJS) link hides.
#
# No LLVM. Every LLVM identifier in type_checker.c, expression_checker.c and
# shim_signatures.c is inside a // comment; the includes are types.h,
# comptime.h, embedding.h and lane_ownership.h.
#
# WHAT STILL CALLS IN A CIRCLE, measured with nm on the objects, 2026-12-29.
# expression_checker and type_checker call each other: 13 symbols one way and 4
# the other. That is the spine. extern_check, lane_ownership, ownership_checker
# and qir_ownership are in the same circle. So are param_escape and
# returns_fresh, through is_synthetic_result_name (tools/module_borders_known.tsv),
# and local_escape, which is between them.
#
# The constant fold is not in it. expression_helpers.c is now :const_fold. Its
# four calls into the checker went: type_check_assignment_op moved up to
# expression_checker.c, name_is_user_shadowed moved down to :tc_context, and the
# pending declaration is a pointer, TypeChecker.resolve_pending_decl.
#
# So this circle is the type checker's own mutual recursion, not an accessor
# that leaked. The tc_context extraction already took the part that was.
# The rules of a C call, which the checker and codegen share. A leaf.
goo_cc_library(
    name = "c_abi",
    srcs = ["c_abi.c"],
    visibility = ["//src/codegen:__pkg__"],
    deps = [
        "//include:c_abi_h",
        "//include:types_h",
    ],
)

goo_cc_library(
    name = "frontend",
    srcs = [
        "builtin_call_checker.c",
        "call_checker.c",
        "declaration_checker.c",
        "defined_type.c",
        "expression_checker.c",
        "expression_checker_internal.h",
        "extern_check.c",
        "fpga_check.c",
        "function_checker.c",
        "generic_call_checker.c",
        "init_functions.c",
        "init_order.c",
        "interface_checker.c",
        "lane_ownership.c",
        "literal_checker.c",
        "member_checker.c",
        "operator_checker.c",
        "ownership_checker.c",
        "package_checker.c",
        "qir_ownership.c",
        "statement_checker.c",
        "switch_checker.c",
        "type_checker.c",
        "type_checker_internal.h",
        "type_syntax.c",
    ],
    hdrs = ["fpga_check.h"],
    visibility = [
        "//src/codegen:__pkg__",
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
    deps = [
        ":block_escape",
        ":c_abi",
        ":const_fold",
        ":const_int",
        ":const_range",
        ":embedding",
        ":escape_core",
        ":eval_order",
        ":local_escape",
        ":nonretaining",
        ":operator_types",
        ":package_exports",
        ":param_escape",
        ":release_decision",
        ":returns_fresh",
        ":shim_signatures",
        ":tc_context",
        ":tc_fctx",
        ":terminating_stmt",
        ":type_set",
        ":types",
        ":untyped_const",
        "//include:c_abi_h",
        "//include:comptime_h",
        "//include:diagnostic_h",
        "//include:embedding_h",
        "//include:extern_check_h",
        "//include:init_functions_h",
        "//include:init_order_h",
        "//include:lane_ownership_h",
        "//include:nonretaining_h",
        "//include:ownership_checker_h",
        "//include:qir_ownership_h",
        "//include:returns_fresh_h",
        "//include:shim_signatures_h",
        "//include:types_h",
        "//src/ast",
        "//src/comptime",
        "//src/errors",
        "//src/errors:diagnostic",
        "//src/lexer",
        "//src/package",
    ],
)

# The src-scanning probe gates (task 14) read these as FILES: alloc_doors
# greps every .c and .h for a raw strdup, doc_claims counts /proc/self/exe
# sites, and two others compile a named handful with a shell C compiler.
# A glob does not cross a package boundary, so each package names its own.
# allow_empty: most of these ten packages hold only .c files at top level --
# their headers live in include/ -- so the "*.h" half of the pattern matches
# nothing, and the default empty-glob error would otherwise block the build.
filegroup(
    name = "probe_sources",
    srcs = glob(["*.c", "*.h"], allow_empty = True),
    visibility = ["//tests/probes:__pkg__"],
)
