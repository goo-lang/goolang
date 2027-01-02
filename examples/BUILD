load("//tools:goo_fixture.bzl", "goo_fixture_build", "goo_fixture_test")

# The golden fixtures, individually addressable so a probe target can take
# just the one it needs as data rather than the whole 597-file corpus.
exports_files(glob([
    "*.goo",
    "*.expected.txt",
    "*.exit",
    "*.stderr.txt",
    "*.env",
]))


# The script-backed probe gates (task 14) each read one or more fixtures by
# NAME from inside a shell script, so there is no per-target dependency to
# declare. Naming the whole set as data is honest about what those scripts can
# reach, and cheaper than auditing 597 files for which script opens which.
filegroup(
    name = "all_fixtures",
    srcs = glob([
        "*.goo",
        "*.txt",
    ]),
    visibility = ["//visibility:public"],
)

# The test PACKAGES goo_test_probe drives with `goo test .`. all_fixtures
# stops at the top level; these need the directory, sidecar included.
filegroup(
    name = "test_packages",
    srcs = glob([
        "testpkg/**",
        "testfailpkg/**",
        "testdeferpkg/**",
        "testgorfatalpkg/**",
    ]),
    visibility = ["//visibility:public"],
)

# The packages that fixtures import as "./name" (examples/multifile and so
# on). The compiler resolves them from the fixture's own directory, so a
# per-fixture action that dumps or compiles an example needs them as inputs.
filegroup(
    name = "subpackages",
    srcs = glob(["*/**"]),
    visibility = ["//tests/probes:__pkg__"],
)

# ---------------------------------------------------------------------------
# The whole golden corpus on the compile/run split (tools/goo_fixture.bzl).
#
# One case for each examples/<stem>.goo that has a sibling <stem>.expected.txt:
# the exact rule of scripts/run_golden.sh. A fixture without the sibling is not
# a golden fixture (not every example is one), and it stays out of the suite
# without a word, as in the Make runner. The case list is the glob, so a
# fixture leaves the suite only through a visible deletion.
#
# Three suites, two builds for each fixture:
#   golden__<stem>         the -O0 build, run plainly
#   golden_o2__<stem>      the -O2 build (gooflags), run plainly
#   golden_poison__<stem>  the SAME -O0 build as golden__<stem>, run with
#                          GOO_ARC_POISON=1 (poison is read when the program
#                          runs, so no second compile is needed)
# The sidecars (.exit, .stderr.txt, .env) are read by the run test at run time.
# glob() only tells this file WHICH sidecars exist.
# ---------------------------------------------------------------------------

_GOLDEN_SRCS = glob(["*.goo"])
_GOLDEN_EXPECTED = glob(["*.expected.txt"])
_GOLDEN_STEMS = sorted([
    s[:-len(".goo")]
    for s in _GOLDEN_SRCS
    if s[:-len(".goo")] + ".expected.txt" in _GOLDEN_EXPECTED
])
_GOLDEN_EXIT = glob(["*.exit"])
_GOLDEN_STDERR = glob(["*.stderr.txt"])
_GOLDEN_ENV = glob(["*.env"])

# Packages that a fixture imports as "./name", and any other file that the
# compiler reads next to the source. A fixture missing here fails to compile,
# which is a red test.
_GOLDEN_PKG_DIRS = {
    "arena_callee_is_variable": ["arenahook"],
    "builtin_name_two_files": ["builtinnames"],
    "comptime_package_scope": ["ctscope"],
    "package_value_names": ["ctscope"],
    "comptime_pkg_names_probe": ["comptimenames"],
    "const_forward_ref_pkg_probe": ["constfwd"],
    "decl_order_pkg_probe": ["declorder"],
    "method_declared_later": ["methodorder"],
    "nil_conversion": ["methodorder"],
    "type_order_pkg": ["typeorder"],
    "c_names_package_probe": ["cnamespkg"],
    "embed_pkg_iface_probe": ["embedpkg"],
    "extern_c_pkg_probe": ["externpkg"],
    "const_string_probe": ["conststr"],
    "const_shift_count_pkg": ["shiftpkg"],
    "exported_variables": ["exportvars"],
    "exported_variables_memory": ["exportvars"],
    "generic_pkg_comptime_probe": ["gencomptime"],
    "generic_pkg_probe": ["genericpkg"],
    "imported_type_conversion": ["convpkg"],
    "goopkg_probe": ["goopkg"],
    "iface_target_pkg": ["ifacepkg"],
    "iface_target_wide": ["ifacewide"],
    "init_func_blank_import": ["initpkgs"],
    "init_func_packages": ["initpkgs"],
    "init_func_same_name": ["initnames"],
    "import_alias_parameter": ["aliasparam"],
    "math_alias_probe": ["mathuser"],
    "method_two_files": ["methodfiles"],
    "method_value_arena": ["methodvaluefiles"],
    "multifile_probe": ["multifile"],
    "phase4_capstone_probe": ["p4pkg"],
    "package_error_constant_probe": ["errorconsts"],
    "package_const_value_probe": ["constother", "constvalue"],
    "pkg_alias_fmt": ["stdnames"],
    "pkg_const_probe": ["constpkg"],
    "pkg_import_scope": ["samename"],
    "pkg_named_strings": ["stdnames"],
    "pkg_path_spellings": ["samename"],
    "pkg_same_name": ["samename"],
    "pkg_same_name_receiver": ["samename"],
    "pkg_same_name_as_std": [
        "samename",
        "strings",
    ],
    "pkg_shim_name_collision_probe": ["math"],
    "pkg_shim_share_probe": ["shimshare"],
    "pkg_var_init_forms": ["varpkgs"],
    "pkg_var_init_order": ["varpkgs"],
    "sync_own_import_probe": ["syncimport"],
    "type_identity_pkg": ["identpkg"],
}

[
    fail("examples golden: the key '%s' of _GOLDEN_PKG_DIRS is not a golden fixture" % k)
    for k in _GOLDEN_PKG_DIRS
    if k not in _GOLDEN_STEMS
]

[
    fail("examples golden: no fixture found (a .goo with a sibling .expected.txt)")
    for _ in [0]
    if not _GOLDEN_STEMS
]

# The name of a target takes letters, digits and a few signs. A stem outside
# that set would fail the analysis with a message that does not name the file.
[
    fail("examples golden: '%s' is not a legal target name" % stem)
    for stem in _GOLDEN_STEMS
    if not stem.replace("_", "").replace("-", "").replace(".", "").isalnum()
]

# Starlark cannot define a function in a BUILD file, so the lookups are
# dicts, built once.
_GOLDEN_PKG_FILES = {
    stem: [f for d in dirs for f in glob([d + "/**"])]
    for stem, dirs in _GOLDEN_PKG_DIRS.items()
}
_GOLDEN_EXIT_OF = {s: s + ".exit" for s in _GOLDEN_STEMS if s + ".exit" in _GOLDEN_EXIT}
_GOLDEN_STDERR_OF = {s: s + ".stderr.txt" for s in _GOLDEN_STEMS if s + ".stderr.txt" in _GOLDEN_STDERR}
_GOLDEN_ENV_OF = {s: s + ".env" for s in _GOLDEN_STEMS if s + ".env" in _GOLDEN_ENV}

# Sanitizer exclusions (.bazelrc: each sanitizer config filters its own tags).
# A link case gets `notsan`, and an asan-compiler case gets `noasan`. Each keeps
# its coverage under the other two configs.
# Each key is a stem, and each value is the REASON. Measured 2026-12-02 on the
# three CI configs, run to completion with --keep_going (task-6e-report.md).
# A case gets the tag only in the suites where it fails. Nothing else is
# tagged, so the other 1,900 cases keep their sanitizer coverage.
#
# link: under tsan the runtime archive holds NNG objects that call __tsan_*
#   functions, and the host gcc links the Goo program with no tsan runtime.
#   Under asan and ubsan the pinned clang links it (tools/san), so these cases
#   run there. The -O2 build of six lanes_* fixtures does not pull NNG in, so
#   those six -O2 cases pass and stay untagged.
# asan-compiler: an asan SEGV INSIDE THE COMPILER at
#   src/codegen/monomorphize.c:827 (comptime_instantiate). A REAL compiler
#   defect that only asan sees. Not fixed here: the owner decides on a task.
_LINK = "link: tsan code in the NNG objects of the runtime archive; the host gcc link has no tsan runtime"
_ASAN_COMPILER = "asan-compiler: asan SEGV in the compiler at src/codegen/monomorphize.c:827 (comptime_instantiate)"
_NOSAN_O0 = {
    "chan_send_comptime_param": _ASAN_COMPILER,
    "comptime_value_specialize_probe": _ASAN_COMPILER,
    "far_shim_probe": _LINK,
    "lanes_allreduce_probe": _LINK,
    "lanes_jacobi_probe": _LINK,
    "lanes_monomorphize_probe": _LINK,
    "lanes_named_variable": _LINK,
    "lanes_partition_length_probe": _LINK,
    "lanes_partition_probe": _LINK,
    "lanes_partition_tail_abort_probe": _LINK,
    "lanes_repartition_probe": _LINK,
    "lanes_stencil_probe": _LINK,
    "lanes_stencilstep_probe": _LINK,
    "lanes_stencilstep_r2_probe": _LINK,
    "qir_arq_canary_probe": _ASAN_COMPILER,
    "qir_comptime_stabilizer_probe": _ASAN_COMPILER,
    "spmd_defer_direct_probe": _ASAN_COMPILER,
    "spmd_defer_method_probe": _ASAN_COMPILER,
    "spmd_defer_probe": _ASAN_COMPILER,
    "spmd_fanout_probe": _ASAN_COMPILER,
    "spmd_multilane_probe": _ASAN_COMPILER,
}
_NOSAN_O2 = {
    "chan_send_comptime_param": _ASAN_COMPILER,
    "comptime_value_specialize_probe": _ASAN_COMPILER,
    "far_shim_probe": _LINK,
    "lanes_allreduce_probe": _LINK,
    "lanes_jacobi_probe": _LINK,
    "qir_arq_canary_probe": _ASAN_COMPILER,
    "qir_comptime_stabilizer_probe": _ASAN_COMPILER,
    "spmd_defer_direct_probe": _ASAN_COMPILER,
    "spmd_defer_method_probe": _ASAN_COMPILER,
    "spmd_defer_probe": _ASAN_COMPILER,
    "spmd_fanout_probe": _ASAN_COMPILER,
    "spmd_multilane_probe": _ASAN_COMPILER,
}

# A key that is not a golden stem would tag nothing and hide a rename.
[
    fail("examples golden: the nosan key '%s' is not a golden fixture" % k)
    for d in [_NOSAN_O0, _NOSAN_O2]
    for k in d
    if k not in _GOLDEN_STEMS
]

# tests/probes takes the -O0 builds of the arena fixtures as data (the two
# arena gates of the valgrind family, Task 7) and their run tests as members of
# a test_suite.
[goo_fixture_build(
    name = "golden_build__" + stem,
    src = stem + ".goo",
    inputs = _GOLDEN_PKG_FILES.get(stem, []),
    tags = ["manual"],
    visibility = ["//tests/probes:__pkg__"],
) for stem in _GOLDEN_STEMS]

[goo_fixture_build(
    name = "golden_o2_build__" + stem,
    src = stem + ".goo",
    gooflags = ["-O2"],
    inputs = _GOLDEN_PKG_FILES.get(stem, []),
    tags = ["manual"],
) for stem in _GOLDEN_STEMS]

# A fixture that binds a FIXED host address cannot run beside another variant of
# itself: the three variants below (-O0, -O2, poison) would race for the same
# socket, and the loser panics with "Address in use" and prints nothing.
# far_shim_probe binds ipc:///tmp/goo-far-shim-probe.sock (its own header names
# the race). The processwrapper sandbox gives no private /tmp, and TEST_TMPDIR is
# longer than the 108-byte sun_path limit, so `exclusive` is the fix: Bazel runs
# such a test alone. Measured 2026-12-09: the 3 variants together, 30 runs each,
# failed 44 of 90; one variant alone failed 0 of 30. Two Bazel runs in different
# checkouts on one host can still race, as `make -j` can.
_EXCLUSIVE = ["far_shim_probe"]

# A fixture that runs a failing test prints the measured time of that test:
# "--- FAIL: TestX (0.01s)". The runner compares that time as 0.00s. Measured
# 2026-12-25: golden_poison__testing_fatal_probe was red in CI (asan) because one
# test took 0.01 s. The runner refuses a fixture that needs this and is not here.
_TEST_TIMES = [
    "testing_errorf_probe",
    "testing_fatal_probe",
    "testing_log_after_calls",
    "testing_shim_probe",
]

[
    fail("examples golden: '%s' of _TEST_TIMES is not a golden fixture" % k)
    for k in _TEST_TIMES
    if k not in _GOLDEN_STEMS
]

# The run limit is the 10 s of scripts/run_golden.sh (GOLDEN_TIMEOUT).
[goo_fixture_test(
    name = prefix + "__" + stem,
    build = ":" + build + "__" + stem,
    expected = stem + ".expected.txt",
    exit_file = _GOLDEN_EXIT_OF.get(stem),
    stderr_contains_file = _GOLDEN_STDERR_OF.get(stem),
    env_file = _GOLDEN_ENV_OF.get(stem),
    env = env,
    timeout_s = 10,
    visibility = ["//tests/probes:__pkg__"],
    tags = ([("noasan" if nosan[stem] == _ASAN_COMPILER else "notsan")] if stem in nosan else []) +
           (["exclusive"] if stem in _EXCLUSIVE else []),
    test_times = stem in _TEST_TIMES,
) for stem in _GOLDEN_STEMS for prefix, build, env, nosan in [
    ("golden", "golden_build", {}, _NOSAN_O0),
    ("golden_o2", "golden_o2_build", {}, _NOSAN_O2),
    ("golden_poison", "golden_build", {"GOO_ARC_POISON": "1"}, _NOSAN_O0),
]]

test_suite(
    name = "test_golden",
    tests = [":golden__" + stem for stem in _GOLDEN_STEMS],
)

test_suite(
    name = "test_golden_o2",
    tests = [":golden_o2__" + stem for stem in _GOLDEN_STEMS],
)

# WHY A SECOND RUN OF THE SAME CORPUS (kept from the Make recipe that this
# suite replaced). GOO_ARC_POISON=1 turns a freed payload into 0xDE bytes (see
# goo_free in src/runtime/runtime.c), so a read after free yields visible
# garbage or a segfault instead of stale-but-plausible data. The plain run is
# the behaviour users get. The poison run is a stronger instrument on the same
# corpus, and a difference between the two IS the finding, so one must not
# replace the other. Poison is inert on a correct program: measured 493/493
# green. HONEST LIMIT: poison is proven to AMPLIFY a real use-after-free (with
# condition 7 disabled, arc_reassign_probe goes 27 -> 28 without poison and
# 27 -> 39 with it), but it has NOT been shown to catch a defect that the
# corpus misses without it.
#
# The positive control sits OUTSIDE examples/, so test_golden does not pick it
# up. It proves that GOO_ARC_POISON reaches the binary: without it, a poison
# suite that dropped the variable would pass every case and prove nothing.
test_suite(
    name = "test_golden_poison",
    tests = [":golden_poison__" + stem for stem in _GOLDEN_STEMS] +
            ["//tests/golden/poison_control:golden_poison__poison_control"],
)
