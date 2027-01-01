load("@rules_shell//shell:sh_test.bzl", "sh_test")
load("//tools:defs.bzl", "goo_cc_test")
load("//tools:module_borders.bzl", "goo_border_manifest")

goo_cc_test(
    name = "prelude_probe",
    size = "small",
    srcs = ["prelude_probe.c"],
)

# The data list is what makes this work inside the sandbox: the script resolves
# the repo root as $(dirname "$BASH_SOURCE")/.. and reads the Makefile from
# runfiles. Verified 2026-08-25 on a reduced case before it was written here.
sh_test(
    name = "parity_test",
    size = "small",
    srcs = ["parity_test.sh"],
    data = [
        "parity-allowlist.txt",
        "parity-gates.txt",
        "parity.sh",
        "//:makefiles",
    ],
)

# Writes a Bazel package into the source tree, so it cannot run inside the
# sandbox. Tagged so `bazel test //...` skips it; CI runs it explicitly, the
# way tools/verify_sanitizers.sh will be run in phase 6. A self-test that never
# runs is indistinguishable from one that passes.
sh_test(
    name = "parity_selftest",
    size = "medium",
    srcs = ["parity_selftest.sh"],
    tags = [
        "external",
        "manual",
        "no-sandbox",
    ],
)

# The grammar conflict baseline, as a Bazel test.
#
# CLAUDE.md and the goo-grammar skill both make a conflict-count delta
# stop-the-line, so this is a gate rather than a report. Before this target
# nothing ran it: no Makefile rule, absent from VERIFY_ALL_DEPS, no workflow.
#
# It runs bison itself, on a scratch copy, and never consumes
# //src/parser/gen -- the baseline must be checked against the grammar as
# written, not against whatever the genrule last produced.
sh_test(
    name = "grammar_tripwire_test",
    size = "small",
    srcs = ["grammar_tripwire_test.sh"],
    data = [
        "//:grammar_tripwire_script",
        "//src/parser:parser.y",
    ],
)

# Compares the Bazel-built compiler against the Make-built one on emitted IR.
#
# Tagged manual and no-sandbox because it needs BOTH build systems, so it can
# never be hermetic and `bazel test //...` must not try to run it. CI runs it
# explicitly, the way it runs parity_selftest.sh.
#
# PHASE 7 DELETES THIS TARGET AND ITS SCRIPT. Once the Makefile is gone the
# question it answers no longer exists.
sh_test(
    name = "compiler_differential",
    size = "large",
    srcs = ["compiler_differential.sh"],
    tags = [
        "external",
        "manual",
        "no-sandbox",
    ],
)

exports_files([
    "build_fixture.sh",
    "fixture_determinism_probe.sh",
    "gen_compile_commands.sh",
    "gen_probe_targets.py",
    "go_compare.py",
    "go_compare_releases.py",
    "go_compare_shrink.py",
    "go_compare_slices.py",
    "goo0_subset.py",
    "defect.py",
    "parity.sh",
    "probe_census.sh",
    "run_fixture_test.sh",
    "run_probe.sh",
    "with_short_tmpdir.sh",
])

# Unit test of the probe-target generator (ruling R140): for each rule of
# tools/gen_probe_targets.py, a recipe that it reads and a near recipe that it
# must refuse. It is an sh_test over a python3 script, not a py_test: under
# Bazel 9 py_test needs rules_python, and rules_python resolves a hermetic CPython
# by downloading it. A downloaded interpreter needs the owner's leave, so the
# test uses the host python3 like the other python gates of this repository.
# The test imports the generator from its own runfiles directory by path.
sh_test(
    name = "gen_probe_targets_test",
    size = "small",
    srcs = ["gen_probe_targets_test.py"],
    data = [
        "gen_probe_targets.py",
        "makefiles.py",
    ],
)

sh_test(
    name = "makefiles_test",
    size = "small",
    srcs = ["makefiles_test.py"],
    data = ["makefiles.py"],
)

# Unit test of the tool behind goo_defect_tests (tools/goo_defect.bzl).
sh_test(
    name = "defect_test",
    size = "small",
    srcs = ["defect_test.py"],
    data = ["defect.py"],
)

# Unit test of the generator of random programs (tools/go_compare.py). It checks the
# grammar and the verdict only, so it needs neither Go nor the compiler. The stored
# programs, examples/random_*.goo, are golden fixtures.
sh_test(
    name = "go_compare_test",
    size = "small",
    srcs = ["go_compare_test.py"],
    data = [
        "go_compare.py",
        "go_compare_releases.py",
        "go_compare_shrink.py",
        "go_compare_slices.py",
    ],
)

# Unit test of tools/go_compare_shrink.py, which makes a program that differs
# smaller. A text in the source stands in for the difference.
sh_test(
    name = "go_compare_shrink_test",
    size = "small",
    srcs = ["go_compare_shrink_test.py"],
    data = [
        "go_compare.py",
        "go_compare_releases.py",
        "go_compare_shrink.py",
        "go_compare_slices.py",
    ],
)

# Unit test of the search in tools/go_compare_releases.py. A function stands in for the
# compiler and valgrind. //tests/probes:release_search_probe runs the real ones.
sh_test(
    name = "go_compare_releases_test",
    size = "small",
    srcs = ["go_compare_releases_test.py"],
    data = ["go_compare_releases.py"],
)

# Unit test of tools/cache_prune.py, which names the old disk caches that main.yml removes.
sh_test(
    name = "cache_prune_test",
    size = "small",
    srcs = ["cache_prune_test.py"],
    data = ["cache_prune.py"],
)

# Unit test of tools/ci_shard.py, which divides a test suite over CI jobs and finds a
# test that no job ran. A stub stands in for bazel.
sh_test(
    name = "ci_shard_test",
    size = "small",
    srcs = ["ci_shard_test.py"],
    data = ["ci_shard.py"],
)

# Unit test of tools/cppcheck_parts.py, which starts the cppcheck lane and refuses a
# run that lost a file or its planted finding. A stub stands in for scan.sh.
sh_test(
    name = "cppcheck_parts_test",
    size = "small",
    srcs = ["cppcheck_parts_test.py"],
    data = [
        "cppcheck_parts.py",
        "cppcheck_xml_to_sarif.py",
    ],
)

# Unit test of tools/family_ci.py, the CI runner of the control families. A stub
# stands in for family_parity.sh, so no Bazel runs. It reads the real tables too:
# the parts must hold each family, and the quarantine file must be valid. It
# makes scratch git repositories, so it needs git from the host.
sh_test(
    name = "family_ci_test",
    size = "small",
    srcs = ["family_ci_test.py"],
    data = [
        "families.tsv",
        "family_ci.py",
        "family_quarantine.tsv",
        "family_times.tsv",
    ],
)

# Unit test of tools/ci_packages.sh, which installs the Ubuntu packages of the CI jobs. Stubs
# stand in for sudo and apt-get. It reads the real workflows too.
sh_test(
    name = "ci_packages_test",
    size = "small",
    srcs = ["ci_packages_test.py"],
    data = [
        "ci_packages.sh",
        "ci_packages.txt",
        "//:workflow_files",
    ],
)

# The calls between the modules of //src, read from the symbols of the object files. A
# target that uses a symbol of another target must reach that target through deps.
# layering_check reads #include lines only, so it does not see a call to a function that a
# shared header (include/codegen.h) declares.
#
# The simulator archive is not here. Its targets get one of two OS layers when the archive
# is made (src/runtime/sim/BUILD), so their deps cannot name the owner of a symbol.
goo_border_manifest(
    name = "module_borders_manifest",
    testonly = True,
    targets = [
        "//src/compiler:goo",
        "//src/runtime:goo_runtime_archive",
    ],
)

sh_test(
    name = "module_borders_test",
    size = "small",
    srcs = ["module_borders.py"],
    args = [
        "--nm",
        "$(rootpath @llvm_toolchain_llvm//:bin/llvm-nm)",
        "--manifest",
        "$(rootpath :module_borders_manifest)",
        "--known",
        "$(rootpath module_borders_known.tsv)",
    ],
    data = [
        "module_borders_known.tsv",
        ":module_borders_manifest",
        "@llvm_toolchain_llvm//:bin/llvm-nm",
    ],
)

sh_test(
    name = "module_borders_selftest",
    size = "small",
    srcs = ["module_borders.py"],
    args = ["--self-test"],
)

# No C function of //src may be longer than 100 lines of code. The known long ones are in a list, and
# each of them can only become shorter.
sh_test(
    name = "function_length_test",
    size = "small",
    srcs = ["function_length.py"],
    args = [
        "--known",
        "$(rootpath function_length_known.tsv)",
        "$(rootpaths //tests/probes:src_probe_sources)",
    ],
    data = [
        "function_length_known.tsv",
        "//tests/probes:src_probe_sources",
    ],
)

sh_test(
    name = "function_length_selftest",
    size = "small",
    srcs = ["function_length.py"],
    args = ["--self-test"],
)

# Self-test of tools/verdict_compare.py (plan Task 11, rulings R187-R189). The
# fixtures are trimmed copies of real build event files of
# `bazel test --build_event_json_file`. Same style as gen_probe_targets_test:
# an sh_test over a python3 script, because a py_test needs rules_python and
# its downloaded interpreter. The self-test runs the tool in-process and runs
# no subprocess, so it reads no PATH.
sh_test(
    name = "verdict_compare_selftest",
    size = "small",
    srcs = ["verdict_compare.py"],
    args = ["--self-test"],
    data = glob(["verdict_compare_fixtures/*.json"]),
)

# Self-test of the shared probe runner (ruling D1 = A). It drives
# tools/run_probe.sh with stub compilers, so no real compile happens: each
# assertion flag has a case that must pass and one that must fail, the misuse
# cases must exit 2, and a case with a wrong verdict must make the suite
# report failure. It is not a Makefile gate, like gen_probe_targets_test, so
# the Make parity lists do not count it.
sh_test(
    name = "run_probe_selftest",
    size = "small",
    srcs = ["run_probe_selftest.sh"],
    args = ["$(rootpath :run_probe.sh)"],
    data = ["run_probe.sh"],
)

# Make-vs-Bazel flag parity on every C file (Make against --config=host_cc,
# then host_cc against the default toolchain). The MAIN path runs `bazel aquery`
# and `make -n`, which a Bazel sandbox cannot do (a nested bazel contends on the
# output-base lock), so the Make gate `flag-parity-probe` stays in Make and is in
# tools/parity-allowlist.txt. This target is the `--self-test` half of that gate.
# It runs synthetic pair files under a scrubbed PATH and reads no machine state.
# The name is NOT the gate's name on purpose: a target named flag_parity_probe
# would make tools/parity.sh count the gate as mapped.
sh_test(
    name = "flag_parity_selftest",
    size = "small",
    srcs = ["flag_parity.sh"],
    args = ["--self-test"],
)

# The host fingerprint (spec 6.4, I3). Both tests scrub PATH and read no
# machine state, so they run in the sandbox. The Make gate of the same name
# runs them both.
sh_test(
    name = "host_fingerprint_selftest",
    size = "small",
    srcs = ["host_fingerprint.sh"],
    args = ["--self-test"],
)

sh_test(
    name = "bazel_local_test",
    size = "small",
    srcs = ["bazel_local_test.sh"],
    data = [
        "bazel_local.sh",
        "host_fingerprint.sh",
    ],
)

# The flip (plan Task 8): `make lexer` installs the Bazel outputs only on a
# difference. The self-test runs stub makes under a scrubbed PATH and reads no
# machine state, so it runs in the sandbox. The real check runs `make lexer`
# and a nested bazel, so only the Make gate `flip-probe` runs it (it is in
# tools/parity-allowlist.txt). The name is NOT the gate's name on purpose: a
# target named flip_probe would make tools/parity.sh count the gate as mapped.
sh_test(
    name = "flip_selftest",
    size = "small",
    srcs = ["flip_probe.sh"],
    args = ["--self-test"],
)

# The check of the sysroot lock tool (tools/sysroot_lock.py): a good fixture
# passes, a Packages.xz that does not match InRelease fails, and an InRelease
# with a bad signature fails. The fixtures are signed by a throwaway key.
# It needs python3 and gpgv from the host.
sh_test(
    name = "sysroot_lock_selftest",
    size = "small",
    srcs = ["sysroot_lock_selftest.sh"],
    data = [
        "sysroot_lock.py",
    ] + glob(["testdata/sysroot_lock/**"]),
)

# Scripts that the self-test family (tests/probes/*.bzl) runs as its own gates.
exports_files([
    "clang_tidy_to_sarif.py",
    "cppcheck_lane_check.py",
    "cppcheck_parts.py",
    "cppcheck_xml_to_sarif.py",
    "findings_gate.py",
    "goo_reserved.py",
    "probe_verdicts_to_sarif.py",
    "pthread_return_count.py",
    "sarif_merge.py",
    "host_fingerprint.sh",
    "lanes_stamp.py",
    "makefiles.py",
    "bazel_local.sh",
    "bazel_local_test.sh",
    "families.tsv",
    "llvm/repack.sh",
    "llvm/upstream.txt",
    "llvm/expected.sha256",
])

# The one target of the Make gate host-fingerprint-selftest, which runs both
# scripts above. //tools:host_fingerprint_selftest runs only the first.
sh_test(
    name = "host_fingerprint_gate",
    size = "small",
    srcs = ["host_fingerprint_gate.sh"],
    data = [
        "bazel_local.sh",
        "bazel_local_test.sh",
        "host_fingerprint.sh",
    ],
    tags = ["nosan"],
)

# Every tools/**/*.sh, for //tests/probes:fixed_tmp_lint, which scans them for a
# literal /tmp path. The lint scans what its data holds, so a script missing
# here would be skipped without notice. tools/analysis is its own package, so
# a glob here cannot reach it: //tools/analysis:shell_scripts holds those.
filegroup(
    name = "shell_scripts",
    srcs = glob(["*.sh", "llvm/*.sh", "teeth/**/*.sh", "testdata/**/*.sh"]),
    visibility = ["//tests/probes:__pkg__"],
)

# The proof of //goo:noheap trusts the runtime functions that src/codegen/no_heap.c lists. This
# test follows the calls of each of them in the object code of the runtime.
sh_test(
    name = "no_heap_list_test",
    size = "small",
    srcs = ["no_heap_list.py"],
    args = [
        "--objdump",
        "$(rootpath @llvm_toolchain_llvm//:bin/llvm-objdump)",
        "--source",
        "$(rootpath //src/codegen:no_heap.c)",
        "--runtime",
        "$(rootpath //src/runtime:goo_runtime_archive)",
    ],
    data = [
        "//src/codegen:no_heap.c",
        "//src/runtime:goo_runtime_archive",
        "@llvm_toolchain_llvm//:bin/llvm-objdump",
    ],
)

sh_test(
    name = "no_heap_list_selftest",
    size = "small",
    srcs = ["no_heap_list.py"],
    args = ["--self-test"],
)
