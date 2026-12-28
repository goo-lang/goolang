load("//tools:defs.bzl", "goo_cc_library")

# Makefile CODEGEN_SRCS. This package is the whole LLVM surface of the compiler apart from
# src/compiler/goo.c.
#
# THE MODULES, from the bottom. Each target is one module: hdrs is its interface, a header in
# srcs is private to it, and deps names all that it can call. Bazel refuses a cycle between
# targets, and layering_check refuses the header of a target that deps does not name.
#
#   :codegen_context, :extern_symbols, :type_mapping   the leaves
#   :coerce, :wasm, :alloc                             more leaves
#   :equality                                          on :type_mapping
#   :cfctx, :runtime_integration                       on :codegen_context
#   :backend                                           module -> IR, object, executable
#   :freestanding                                      --target
#   :qasm3                                             --emit-qasm3, --emit-mlir, --emit-sv
#   :codegen                                           the lowering, 16 files in one cycle
#
# C has no namespaces, so a function that a module exports has the prefix of the module.
#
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

# From a finished LLVM module to LLVM IR, an object file or an executable. backend.h is its
# interface. backend_internal.h is in srcs, so layering_check refuses it in any other target.
goo_cc_library(
    name = "backend",
    srcs = [
        "backend_emit.c",
        "backend_freestanding.c",
        "backend_internal.h",
        "backend_link.c",
        "backend_target.c",
    ],
    hdrs = ["backend.h"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":codegen_context",
        ":extern_symbols",
        "//include:codegen_h",
        "//include:diagnostic_h",
        "//include:freestanding_h",
        "//src/errors:diagnostic",
        "//third_party/llvm:llvm_c",
    ],
)

# The target table of --target and the passes that make a module freestanding.
goo_cc_library(
    name = "freestanding",
    srcs = ["freestanding.c"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        ":backend",
        ":codegen_context",
        ":extern_symbols",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:freestanding_h",
        "//src/types:c_abi",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Writes text from the syntax tree. It makes no LLVM value and calls no lowering code.
goo_cc_library(
    name = "qasm3",
    srcs = ["qasm3_codegen.c"],
    visibility = ["//src/compiler:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//include:comptime_h",
        "//include:diagnostic_h",
        "//src/comptime",
        "//src/errors:diagnostic",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

# Leaves of the lowering code. They call nothing that is recursive.
goo_cc_library(
    name = "coerce",
    srcs = ["coerce.c"],
    hdrs = ["coerce.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "wasm",
    srcs = ["wasm.c"],
    hdrs = ["wasm.h"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:codegen_h",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "alloc",
    srcs = ["alloc.c"],
    hdrs = ["alloc.h"],
    visibility = ["//tests/unit/codegen:__pkg__"],
    deps = [
        "//include:codegen_h",
        "//include:block_escape_h",
        "//src/types:frontend",
        "//third_party/llvm:llvm_c",
    ],
)

goo_cc_library(
    name = "equality",
    srcs = ["equality.c"],
    hdrs = ["equality.h"],
    visibility = ["//visibility:private"],
    deps = [
        ":type_mapping",
        "//include:codegen_h",
        "//src/types:frontend",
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
        "function_codegen.c",
        "held_calls.c",
        "interface_codegen.c",
        "interface_convert.c",
        "lowlevel_codegen.c",
        "map_key.c",
        "monomorphize.c",
        "nullable_codegen.c",
        "statement_codegen.c",
        "value_scope.c",
    ],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/codegen:__pkg__",
    ],
    deps = [
        ":alloc",
        ":cfctx",
        ":codegen_context",
        ":coerce",
        ":equality",
        ":extern_symbols",
        ":runtime_integration",
        ":type_mapping",
        ":wasm",
        "//include:block_escape_h",
        "//include:c_abi_h",
        "//include:codegen_h",
        "//include:comptime_h",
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
