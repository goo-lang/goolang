load("//tools:goo_fixture.bzl", "goo_fixture_build")

# The use-after-free fixtures and their verdict files, for arc-uaf-selftest
# and arc-uaf-probe.
filegroup(
    name = "fixtures",
    srcs = glob(["*"]),
    visibility = ["//tests/probes:__pkg__"],
)

# One build action for each fixture (Task 7). The compile runs with
# GOO_ARC_DEBUG=1, so its stderr (NAME.compile_stderr) carries the release
# verdicts that the gate pins, and the binary goes under valgrind in the test.
# The target is named uaf_<stem>: the script asks for the key uaf_<stem> and
# finds uaf_<stem>.bin in this directory (PREBUILT_DIR), so a fixture that
# lacks a build FAILS by name and never falls back to a compile.
_STEMS = sorted([s[:-len(".goo")] for s in glob(["*.goo"])])

[
    fail("tests/arc_uaf: no fixture found")
    for _ in [0]
    if not _STEMS
]

# The package that a fixture imports from a directory next to it.
_PKG_FILES = {
    "arena_callee_is_variable": glob(["arenahook/*"]),
    "method_argument_read": glob(["methodargs/*"]),
    "package_gives_back": glob(["givenback/**"]),
    "package_keeps_argument": glob(["keepargs/**"]),
    "package_keeps_value": glob(["keepstate/*"]),
}

[goo_fixture_build(
    name = "uaf_" + stem,
    src = stem + ".goo",
    compile_env = {"GOO_ARC_DEBUG": "1"},
    inputs = _PKG_FILES.get(stem, []),
    tags = ["manual"],
) for stem in _STEMS]

filegroup(
    name = "builds",
    srcs = [":uaf_" + stem for stem in _STEMS],
    visibility = ["//tests/probes:__pkg__"],
)
