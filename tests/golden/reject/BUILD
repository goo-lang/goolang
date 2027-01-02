load("//tools:goo_fixture.bzl", "goo_fixture_build", "goo_fixture_test")

# The reject fixtures, as data for program-dump-probe. `goo` is the work list;
# `files` adds each fixture's .err.txt sidecar (the golden rejection text);
# `subpackages` is the source of the multi-file fixtures that import
# "./hygienepkg" and the like, which the compiler resolves from the fixture's
# own directory.
filegroup(
    name = "goo",
    srcs = glob(["*.goo"]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "files",
    srcs = glob([
        "*.goo",
        "*.err.txt",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "subpackages",
    srcs = glob(["*/**"]),
    visibility = ["//tests/probes:__pkg__"],
)

# ---------------------------------------------------------------------------
# The reject corpus on the compile/run split: one case for each <stem>.goo,
# the rule of scripts/run_golden_reject.sh. Every case must FAIL to compile,
# leave no binary, and print the substring of its .err.txt. The run test
# reads the .err.txt at run time. A .goo with no .err.txt stops the analysis
# (the Make runner fails such a fixture), and so does an empty corpus.
# ---------------------------------------------------------------------------
_REJECT_SRCS = glob(["*.goo"])
_REJECT_ERR = glob(["*.err.txt"])
_REJECT_STEMS = sorted([s[:-len(".goo")] for s in _REJECT_SRCS])

[
    fail("reject: %s.goo has no %s.err.txt sidecar" % (stem, stem))
    for stem in _REJECT_STEMS
    if stem + ".err.txt" not in _REJECT_ERR
]

[
    fail("reject: no fixture found")
    for _ in [0]
    if not _REJECT_STEMS
]

[
    fail("reject: '%s' is not a legal target name" % stem)
    for stem in _REJECT_STEMS
    if not stem.replace("_", "").replace("-", "").replace(".", "").isalnum()
]

# Packages that a reject fixture imports as "./name". import_dotdot_reject
# imports "../escape" on purpose and needs no file: the compiler must refuse
# the path.
_REJECT_PKG_DIRS = {
    "conversion_imported_count_reject": ["convpkg"],
    "conversion_imported_elem_reject": ["convpkg"],
    "conversion_imported_private_field_reject": ["convpkg"],
    "conversion_imported_range_reject": ["convpkg"],
    "conversion_private_element_reject": ["convpkg"],
    "conversion_private_field_reject": ["convpkg"],
    "iface_unexported_method_reject": ["rejmarkpkg"],
    "init_cycle_pkg_reject": ["rejinitcycle"],
    "iface_unexported_value_reject": ["rejmarkpkg"],
    "import_name_declared_reject": ["samepkg"],
    "import_two_packages_reject": ["samepkg"],
    "multifile_diag_position_reject": ["multifilebad"],
    "multifile_import_hygiene_reject": ["hygienepkg"],
    "pkg_const_call_arg_overflow_reject": ["rejconstpkg"],
    "pkg_const_var_overflow_reject": ["rejconstpkg"],
    "pkg_var_in_const_int_reject": ["rejvarpkg"],
    "pkg_var_in_const_reject": ["rejvarpkg"],
    "pkg_var_small_letter_reject": ["varpkg"],
    "pkg_var_write_const_reject": ["varpkg"],
    "pkg_var_write_func_reject": ["varpkg"],
}

[
    fail("reject: the key '%s' of _REJECT_PKG_DIRS is not a fixture" % k)
    for k in _REJECT_PKG_DIRS
    if k not in _REJECT_STEMS
]

# The number of stderr lines with "error" that a refusal can have. The .err.txt of
# a fixture proves that the right diagnostic is there, and not that a second, wrong
# one is absent.
_REJECT_MAX_ERROR_LINES = {
    "type_later_has_error_reject": 3,
}

[
    fail("reject: the key '%s' of _REJECT_MAX_ERROR_LINES is not a fixture" % k)
    for k in _REJECT_MAX_ERROR_LINES
    if k not in _REJECT_STEMS
]

# Sanitizer exclusions (.bazelrc: test:tsan --test_tag_filters).
# The key is a stem and the value is the REASON. Measured 2026-12-02 on the
# three CI configs, run to completion with --keep_going.
# tsan-memory: comptime_step_budget runs the comptime step budget to its end.
#   A tsan-built compiler needs about 31 GB of resident memory for it (39 s on
#   a quiet machine). The kernel OOM killer stops it (exit 137 after about 44 s,
#   so it is NOT the 120 s compile limit), and the build action fails by
#   design (ruling R16). A CI runner has 16 GB, so this case stays off tsan.
#   THE TAG IS NOT ENOUGH: `bazel test` builds a test that --test_tag_filters
#   removes, so the failed build action turned the tsan run red (measured
#   2026-12-02, rc 1, "Found 49 targets and 1897 test targets" and one build
#   failure). The fixture is therefore also INCOMPATIBLE under tsan: Bazel
#   skips an incompatible target and its build action.
_NOSAN = {
    "comptime_step_budget": "tsan-memory: the tsan compiler needs ~31 GB (maximum resident size) for the comptime step budget and the kernel OOM killer stops it (exit 137)",
}

# The sanitizer configs set the flag through --copt (.bazelrc), so the copt
# list is what tells the configs apart.
config_setting(
    name = "tsan",
    values = {"copt": "-fsanitize=thread"},
)

# A constraint value that no platform holds makes a target incompatible. The
# same mechanism as @platforms//:incompatible, without a new module dependency
# (MODULE.bazel.lock is read-only in CI).
constraint_setting(name = "never")

constraint_value(
    name = "no_platform_has_this",
    constraint_setting = ":never",
)

_NOT_UNDER_TSAN = select({
    ":tsan": [":no_platform_has_this"],
    "//conditions:default": [],
})

[
    fail("reject: the nosan key '%s' is not a fixture" % k)
    for k in _NOSAN
    if k not in _REJECT_STEMS
]

[goo_fixture_build(
    name = "golden_reject_build__" + stem,
    src = stem + ".goo",
    inputs = [f for d in _REJECT_PKG_DIRS.get(stem, []) for f in glob([d + "/**"])],
    tags = ["manual"],
    target_compatible_with = _NOT_UNDER_TSAN if stem in _NOSAN else [],
) for stem in _REJECT_STEMS]

[goo_fixture_test(
    name = "golden_reject__" + stem,
    build = ":golden_reject_build__" + stem,
    reject = True,
    stderr_contains_file = stem + ".err.txt",
    max_error_lines = _REJECT_MAX_ERROR_LINES.get(stem),
    # Only tsan: asan and ubsan keep this case (F2, ruling R37).
    tags = ["notsan"] if stem in _NOSAN else [],
    target_compatible_with = _NOT_UNDER_TSAN if stem in _NOSAN else [],
) for stem in _REJECT_STEMS]

test_suite(
    name = "test_golden_reject",
    tests = [":golden_reject__" + stem for stem in _REJECT_STEMS],
)
