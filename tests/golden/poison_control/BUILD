load("//tools:goo_fixture.bzl", "goo_fixture_build", "goo_fixture_test")

goo_fixture_build(
    name = "poison_control_build",
    src = "poison_control.goo",
    tags = ["manual"],
)

goo_fixture_test(
    name = "golden_poison__poison_control",
    build = ":poison_control_build",
    expected = "poison_control.expected.txt",
    env = {"GOO_ARC_POISON": "1"},
    ignore_trailing_newlines = True,
    timeout_s = 10,
    visibility = ["//examples:__pkg__"],
)
