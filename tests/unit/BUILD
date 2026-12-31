load("//tools:defs.bzl", "goo_cc_test")
load("@rules_cc//cc:defs.bzl", "cc_library")

# The shared assertion and verdict surface for the C unit suites.
#
# orca's testing/check.c is NOT ported over this. goo_check.h carries a third
# outcome orca's does not -- BROKEN (exit 2) when a suite's executed row count
# disagrees with the count it declared -- and that is the outcome that catches
# a table whose rows silently stop executing. Its own comment records the cost
# of not having it: scripts/safety-baseline.txt reached 139 dead entries out of
# 218 before anyone noticed. Replacing it would be a regression.
#
# Header-only: five static inline functions over <stdbool.h> and <stdio.h>.
cc_library(
    name = "goo_check",
    hdrs = ["goo_check.h"],
    includes = ["."],
    visibility = [
        "//tests/unit/ast:__pkg__",
        "//tests/unit/codegen:__pkg__",
        "//tests/unit/error:__pkg__",
        "//tests/unit/lexer:__pkg__",
        "//tests/sim:__pkg__",
        "//tests/unit/runtime:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
)

# A dirty heap for the suites that check a constructor defines every field
# (variable_new, type_checker_new, function_info_new). A test that uses it links
# statically with -Wl,--wrap=malloc; see dirty_malloc.h. alwayslink because the
# references that select __wrap_malloc appear only after --wrap rewrites malloc.
cc_library(
    name = "dirty_malloc",
    srcs = ["dirty_malloc.c"],
    hdrs = ["dirty_malloc.h"],
    alwayslink = True,
    includes = ["."],
    deps = [":goo_check"],
    visibility = [
        "//tests/unit/codegen:__pkg__",
        "//tests/unit/types:__pkg__",
    ],
)

# goo_check_probe (task 14) reads this as a FILE, through -I with a shell C
# compiler, not as a cc_library dep -- the cc_library above serves the unit
# suites, which link against it instead. ast/ast_free_leak_test.c is exported
# from //tests/unit/ast, because that directory is its own package.
exports_files(["goo_check.h"])

# The state-vector kernel behind the Goo package qsim. The refusal and seed
# rows fork a child, because goo_panic ends the process and the seed is read
# once for each process.
goo_cc_test(
    name = "qsim_test",
    size = "small",
    srcs = ["qsim_test.c"],
    deps = [
        ":goo_check",
        "//include:qsim_h",
        "//src/runtime:qsim",
    ],
)
