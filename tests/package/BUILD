load("//tools:defs.bzl", "goo_cc_test")

# Makefile goostd-resolver-probe. A plain C program: it links import_resolver.c
# and nothing else, the same one file as the Make recipe, through the
# //src/package cc_library that the type checker links. The test reads
# tests/fixtures/** from the working directory, which is the runfiles root.
goo_cc_test(
    name = "resolver_probe",
    size = "small",
    srcs = ["resolver_probe.c"],
    data = ["//tests/fixtures:files"],
    deps = [
        "//include:import_resolver_h",
        "//src/package",
    ],
)
