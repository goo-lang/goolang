load("@rules_cc//cc:defs.bzl", "cc_library")
load("//tools:defs.bzl", "goo_cc_library")

# Makefile:83 AST_SRCS, as two targets rather than one.
#
# Measured with nm on the built objects, 2026-08-30: this package has TWO files
# and ZERO edges between them. Neither ever needed the other, and the single
# coarse target was the only thing saying otherwise. No source changed.
#
# ast.c reaches //src/lexer:token for token_new. That edge was real and
# undeclared before this commit -- the final link resolved it -- which is why
# //src/lexer now declares :token separately.

goo_cc_library(
    name = "ast_impl",
    srcs = ["ast.c"],
    visibility = ["//visibility:private"],
    deps = [
        "//include:ast_h",
        "//src/lexer:token",
    ],
)

goo_cc_library(
    name = "ast_constructors",
    srcs = ["ast_constructors.c"],
    visibility = ["//src/comptime:__pkg__"],
    deps = ["//include:ast_h"],
)

# The //goo: comments. A header beside the code, because only the driver and its test use it.
goo_cc_library(
    name = "directives",
    srcs = ["directives.c"],
    hdrs = ["directives.h"],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/ast:__pkg__",
    ],
    deps = [
        "//include:ast_h",
        "//include:diagnostic_h",
        "//src/errors:diagnostic",
    ],
)

# The name the rest of the tree already uses.
cc_library(
    name = "ast",
    visibility = [
        "//src/codegen:__pkg__",
        "//src/comptime:__pkg__",
        "//src/parser:__pkg__",
        "//src/types:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
    deps = [
        ":ast_constructors",
        ":ast_impl",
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

# Makefile:83 AST_SRCS also lists json_writer.c, but it is its own target here
# because its dependency set is stated, not discovered: the streaming JSON
# writer touches nothing but libc, and json_writer_test links exactly this
# (Makefile json_writer_test rule). Folding it into :ast would drag ast.c's
# lexer reference into that test's link.
goo_cc_library(
    name = "json_writer",
    srcs = ["json_writer.c"],
    visibility = [
        "//src/compiler:__pkg__",
        "//tests/unit/ast:__pkg__",
    ],
    deps = ["//include:json_writer_h"],
)
