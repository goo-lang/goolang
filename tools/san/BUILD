load(":goo_san.bzl", "goo_san_tool", "plain_archive", "runtime_sanitizer_flag")

# How the sanitizer configs reach src/runtime (issue #613, docs/SANITIZERS.md).
package(default_visibility = ["//visibility:public"])

# The sanitizer of src/runtime: "address", "undefined" or "none". Only
# --config=asan and --config=ubsan set it (.bazelrc). `--//tools/san:runtime=none`
# after the config leaves the runtime uninstrumented and links with the host
# gcc, which is the one-variable control of a red test.
runtime_sanitizer_flag(
    name = "runtime",
    build_setting_default = "none",
)

config_setting(
    name = "asan",
    flag_values = {":runtime": "address"},
)

config_setting(
    name = "ubsan",
    flag_values = {":runtime": "undefined"},
)

# The compiler and the C compiler that a test runs. Under the two configs each
# is a wrapper that links with the pinned clang and its sanitizer runtime.
# "manual": the rule fails with no sanitizer, and `bazel build //...` under any
# other config must not analyse it. The select in :goo and the one in
# goo_script_probe still reach it.
goo_san_tool(
    name = "goo_wrapper",
    kind = "goo",
    tags = ["manual"],
)

goo_san_tool(
    name = "cc_wrapper",
    kind = "cc",
    tags = ["manual"],
)

alias(
    name = "goo",
    actual = select({
        ":asan": ":goo_wrapper",
        ":ubsan": ":goo_wrapper",
        "//conditions:default": "//src/compiler:goo",
    }),
)

# The archives with no sanitizer code in src/runtime under every config, for a
# test that must run the bare compiler or link with gcc (plain_runtime in
# tools/goo_probe.bzl). The NNG objects keep theirs, so a program that imports
# `lanes` still does not link with gcc under a sanitizer config.
plain_archive(
    name = "plain_runtime_archive",
    src = "//src/runtime:goo_runtime_archive",
)

plain_archive(
    name = "plain_runtime_sim_archive",
    src = "//src/runtime:goo_runtime_sim_archive",
)
