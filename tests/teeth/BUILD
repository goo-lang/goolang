load("@rules_shell//shell:sh_test.bzl", "sh_test")

# Teeth for `--config=hermetic` (.bazelrc). The script tries three ways to read
# the workspace Makefile, which is NOT in `data`, and PASSES only when all three
# fail.
#
#   bazel test --config=hermetic //tests/teeth:symlink_escape   expected PASS
#   bazel test //tests/teeth:symlink_escape                     expected FAIL
#
# `manual`, because the second line is a FAIL by design and `bazel test //...`
# must stay green. The default config therefore never runs it. The CI job
# `verify-core` (tests.yml) runs it in both directions, and a PASS under
# --config=hermetic is the evidence that the config still blocks the escape. A green
# `bazel test //...` says nothing about this target.
#
# No nested bazel runs here: a nested bazel inside a sandbox contends on the
# output-base lock, so the failing direction is proved by running this target
# by hand under the default config, not by a runner test.
sh_test(
    name = "symlink_escape",
    size = "small",
    srcs = ["symlink_escape.sh"],
    tags = ["manual"],
)
