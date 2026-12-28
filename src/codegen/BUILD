load("//tools:defs.bzl", "goo_cc_library")

# Makefile:85 CODEGEN_SRCS. The first target in this repo to take
# //third_party/llvm:llvm_c.
#
# All 15 reach LLVM: 14 include codegen.h or codegen_cfctx.h directly, and
# value_scope.c reaches it through include/value_scope.h. That is the whole
# LLVM surface of the compiler apart from src/compiler/goo.c.
# The two helpers that were closing cycles. See codegen_context.c's header for
# why these two and not the other 29 that codegen.c exports.
#
# Measured with nm, 2026-08-30: cfctx.c reached into codegen.c for exactly
# codegen_create_block, and runtime_integration.c for exactly codegen_error.
# Moving the pair frees both files and takes the cycle from 14 to 12.
goo_cc_library(
    name = "codegen_context",
    srcs = ["codegen_context.c"],
    deps = [
        "//include:codegen_h",
        "//include:diagnostic_h",
        "//src/errors:diagnostic",
        "//third_party/llvm:llvm_c",
    ],
)

# Already a leaf before this change, with no outgoing edge inside the package.
# The coarse target was the only thing hiding that. No source change.
goo_cc_library(
    name = "type_mapping",
    srcs = ["type_mapping.c"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "cfctx",
    srcs = ["cfctx.c"],
    deps = [
        ":codegen_context",
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "runtime_integration",
    srcs = ["runtime_integration.c"],
    deps = [
        ":codegen_context",
        "//include:codegen_h",
        "//include:runtime_h",
        "//third_party/llvm:llvm_c",
    ],
)

# A leaf: the table of the extern "C" names. Its header is beside the code, so one label
# gives the interface and the implementation.
goo_cc_library(
    name = "extern_symbols",
    srcs = ["extern_symbols.c"],
    hdrs = ["extern_symbols.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "codegen",
    srcs = [
        "call_codegen.c",
        "codegen.c",
        "composite_codegen.c",
        "error_union_codegen.c",
        "expression_codegen.c",
        "extern_codegen.c",
        "freestanding.c",
        "function_codegen.c",
        "held_calls.c",
        "interface_codegen.c",
        "interface_convert.c",
        "lowlevel_codegen.c",
        "map_key.c",
        "monomorphize.c",
        "nullable_codegen.c",
        "qasm3_codegen.c",
        "statement_codegen.c",
        "value_scope.c",
    ],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
    ],
    deps = [
        ":cfctx",
        ":codegen_context",
        ":extern_symbols",
        ":runtime_integration",
        ":type_mapping",
        "//include:block_escape_h",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:comptime_h",
        "//include:diagnostic_h",
        "//include:embedding_h",
        "//include:extern_codegen_h",
        "//include:freestanding_h",
        "//include:local_escape_h",
        "//include:param_escape_h",
        "//include:release_decision_h",
        "//include:runtime_h",
        "//include:types_h",
        "//src/ast",
        "//src/comptime",
        "//src/errors",
        "//src/errors:diagnostic",
        "//src/parser",
        "//src/types:c_abi",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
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
