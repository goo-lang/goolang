load("@rules_cc//cc:defs.bzl", "cc_binary")
load("//tools:defs.bzl", "goo_cc_library")
load("//tools:goo_defect.bzl", "planted_source")
load(":version.bzl", "GOO_VERSION", "goo_version_flag")

# The Makefile reads GOO_VERSION from this file (Makefile GOO_VERSION_FILE), so
# compile-commands-current-probe takes it as data.
exports_files(["version.bzl"])

# Bourne-shell tokenised: the single quotes keep the double quotes, so the
# compiler sees -DGOO_VERSION="0.1.0", the same token as Make's.
GOO_VERSION_DEFINES = ["GOO_VERSION='\"$(GOO_VERSION)\"'"]

# Makefile:99 COMPILER_SRCS, split by whether it touches LLVM.
# test_discovery.c does not, so it stays its own library.
#
# It takes the version define too, though it does not read it: Make compiles
# all three COMPILER_SRCS on one link line with -DGOO_VERSION, and the flags
# of every file must match (tools/flag_parity.sh).
goo_cc_library(
    name = "test_discovery",
    srcs = ["test_discovery.c"],
    local_defines = GOO_VERSION_DEFINES,
    toolchains = [":version"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:diagnostic_h",
        "//include:import_resolver_h",
        "//include:test_discovery_h",
        "//src/errors:diagnostic",
        "//src/package",
    ],
)

# THE VERSION. version.bzl holds the one GOO_VERSION literal. The build
# setting below takes it as its default, and the goo binary reads it as the
# make variable $(GOO_VERSION) through `toolchains`. The Makefile reads the
# same literal and passes --//src/compiler:version=$(GOO_VERSION), so
# `make GOO_VERSION=x lexer` stamps x and a plain `bazel build` stamps the
# default. The define is spelled exactly as Make spells it, so
# tools/flag_parity.sh needs no allowlist entry for it.
goo_version_flag(
    name = "version",
    build_setting_default = GOO_VERSION,
    visibility = ["//visibility:public"],
)

# Makefile:99 COMPILER_SRCS minus test_discovery.c (its own library above).
_GOO_SRCS = [
    "goo.c",
    "goo_internal.h",
    "options.c",
    "package_graph.c",
    "program_dump.c",
    "run_program.c",
    "sim_driver.c",
    "sim_network_report.c",
    "sim_seed_run.c",
    "test_program.c",
]

# Spelled out rather than using goo_cc_library because that macro only wraps cc_library and
# cc_test.
_GOO_COPTS = [
    "-include",
    "include/xalloc.h",
    "-include",
    "include/goo_assert.h",
    "-I.",
    "-Iinclude",
    "-D_GNU_SOURCE",
]

_GOO_DEPS = [
    ":test_discovery",
    "//include:ast_h",
    "//include:codegen_h",
    "//include:diagnostic_h",
    "//include:error_h",
    "//include:escape_core_h",
    "//include:freestanding_h",
    "//include:import_resolver_h",
    "//include:json_writer_h",
    "//include:lexer_h",
    "//include:parser_h",
    "//include:prelude",
    "//include:program_dump_h",
    "//include:qir_ownership_h",
    "//include:release_decision_h",
    "//include:sim_driver_h",
    "//include:sim_faults_h",
    "//include:sim_seed_run_h",
    "//include:test_discovery_h",
    "//include:token_h",
    "//include:types_h",
    "//src/ast:directives",
    "//src/ast:json_writer",
    "//src/codegen",
    "//src/codegen:backend",
    "//src/codegen:fpga_codegen",
    "//src/codegen:freestanding",
    "//src/codegen:generator",
    "//src/codegen:interfaces",
    "//src/codegen:no_heap",
    "//src/codegen:package_values",
    "//src/codegen:qasm3",
    "//src/errors:diagnostic",
    "//src/types:frontend",
]

cc_binary(
    name = "goo",
    srcs = _GOO_SRCS,
    copts = _GOO_COPTS,
    local_defines = GOO_VERSION_DEFINES,
    toolchains = [":version"],
    visibility = ["//visibility:public"],
    deps = _GOO_DEPS,
)

# A compiler with a wrong release decision, for release-search-probe. It approves the release
# of a local whose later value is borrowed (condition 2' of release_decision.c, the mutation
# "values-release-safe" of scripts/release_decision_teeth.sh). The linker takes the copy of
# the file first, so the library that holds the real one adds nothing.
planted_source(
    name = "wrong_release_decision",
    src = "//src/types:release_decision.c",
    edits = [
        "if (!all_values_release_safe((Collected*)c, pe, r)) return",
        "if (!all_values_release_safe((Collected*)c, pe, r) && false) return",
    ],
)

cc_binary(
    name = "goo_wrong_release",
    testonly = True,
    srcs = _GOO_SRCS + [
        ":wrong_release_decision",
        "//src/types:release_decision_internal.h",
    ],
    copts = _GOO_COPTS,
    local_defines = GOO_VERSION_DEFINES,
    tags = ["manual"],
    toolchains = [":version"],
    visibility = ["//tests/probes:__pkg__"],
    deps = _GOO_DEPS + [
        "//include:local_escape_h",
        "//include:nonretaining_h",
        "//include:param_escape_h",
        "//include:returns_fresh_h",
        "//include:shim_signatures_h",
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
