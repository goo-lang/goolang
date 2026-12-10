load("@rules_cc//cc:defs.bzl", "cc_test")

# The Makefile reads this list while it parses (LLVM_COMPONENTS), so
# compile-commands-current-probe takes it as data.
exports_files(["components.txt"])

# --config=host_cc sets --define=goo_llvm=host (.bazelrc).
config_setting(
    name = "host_llvm",
    define_values = {"goo_llvm": "host"},
)

# THE LLVM C API OF bin/goo. The default is the LLVM inside the toolchain
# download (@llvm_hermetic), the same release as the clang that compiles the
# tree. --config=host_cc selects the host llvm-config (@llvm_host).
#
# The select is what keeps each repository out of the other build: Bazel
# fetches only the branch that the configuration takes. The default build
# therefore never runs the host llvm-config, and a --config=host_cc build
# never needs the 2 GB download for this target.
alias(
    name = "llvm_c",
    actual = select({
        ":host_llvm": "@llvm_host//:llvm_c",
        "//conditions:default": "@llvm_hermetic//:llvm_c",
    }),
    visibility = ["//visibility:public"],
)

cc_test(
    name = "llvm_smoke",
    size = "small",
    srcs = ["llvm_smoke.c"],
    deps = [":llvm_c"],
)
