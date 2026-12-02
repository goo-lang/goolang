# parity.sh reads the Makefile to enumerate the gate net, so the Makefile must
# be an exported file that an sh_test can take as data.
exports_files(["Makefile", "MODULE.bazel"])

# The script-backed probe gates (task 14). scripts/ is deliberately NOT its own
# package: //tools:grammar_tripwire_test already reaches scripts/ through the
# filegroup below, and a scripts/BUILD would put those files in a subpackage
# the parent can no longer name.
exports_files(glob(["scripts/*.sh"]))

# The python helpers that the self-test gates call. A self-test target names the
# ones it reads in `data`, so a missing one fails under --config=hermetic.
exports_files(glob(["scripts/*.py"]))

# The superset ratchet: the lists that superset-probe compares with the
# result of a run. tests/superset has no BUILD of its own.
exports_files(glob(["tests/superset/*.txt"]))

# The doc that spec-conformance checks against its manifest.
exports_files(["docs/GO_SPEC_CONFORMANCE.md"])

# Task 14 needs whole-directory reads as sh_test data.
#
# THERE IS NO //:c_sources, and there cannot be one from here. A glob does not
# cross a package boundary, so src/**/*.c mostly belongs to //src/runtime,
# //src/types and the other nine src/* packages, each of which carries its own
# probe_sources filegroup (task 14e). NOT EVERY src/* DIRECTORY HAS A BUILD,
# though: src/ide does not, so its one file is an ORPHAN no src/* filegroup
# reaches. See src_orphan_sources below.
#
# scripts/ and .github/workflows/ have no BUILD of their own, so these two
# globs do resolve.
filegroup(
    name = "probe_scripts",
    srcs = glob(["scripts/*.sh"]) + glob(["scripts/*.txt"], allow_empty = True),
    visibility = ["//visibility:public"],
)

# The files of the cppcheck lane that docs/ holds (docs/ has no BUILD of its
# own). //tools/analysis:cppcheck stages them at these paths, so the Bazel
# action runs docs/misra/tools/scan.sh as the Make lane did (the recipe is deleted; scripts/analyzer_lanes_probe.sh keeps the function).
filegroup(
    name = "cppcheck_lane_docs",
    srcs = [
        "docs/misra/misra-suppressions.txt",
        "docs/misra/tools/aggregate.py",
        "docs/misra/tools/misra.json",
        "docs/misra/tools/scan.sh",
    ],
    visibility = ["//tools/analysis:__pkg__", "//tests/probes:__pkg__"],
)

# What findings_probe reads besides the lane SARIF and the sources: the
# baselines, the suppression list and the deviation records it checks, and
# the vendored SARIF schema with its sha256.
filegroup(
    name = "findings_probe_files",
    srcs = glob([
        "docs/misra/deviations/*.md",
        "docs/misra/tools/sarif-schema-2.1.0.json",
        "docs/misra/tools/sarif-schema-2.1.0.json.sha256",
        "scripts/findings-baseline.*.tsv",
    ]) + [
        "docs/misra/findings-suppressions.tsv",
        "scripts/pthread-return-baseline.txt",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "workflow_files",
    srcs = glob([".github/workflows/*.yml"]),
    visibility = ["//visibility:public"],
)

# A glob never crosses a package boundary, so from the root this collects
# exactly the files that no src/* package owns -- today src/ide/lsp_enhanced.c,
# part of a framework quarantined to attic/src (CLAUDE.md) that kept its lone
# source file behind with no BUILD of its own. Stays correct if another
# orphan directory appears: a source file dropped under a NEW, BUILD-less
# src/* directory lands here too, rather than silently going unscanned.
filegroup(
    name = "src_orphan_sources",
    srcs = glob(["src/**/*.c", "src/**/*.h"], allow_empty = True),
    visibility = ["//tests/probes:__pkg__"],
)

# The grammar conflict tripwire, for //tools:grammar_tripwire_test.
filegroup(
    name = "grammar_tripwire_script",
    srcs = ["scripts/grammar-tripwire.sh"],
    visibility = ["//visibility:public"],
)

# The Bazel half of `make verify-core` (spec 6.3). Its tests are the targets of
# the gates whose row in tools/families.tsv has a bazel_target AND a red_control
# (ruling R2). `make verify-core` runs this suite, then VERIFY_MAKE_DEPS, so a
# gate is in exactly one half. tools/verify_core_split_probe.sh checks that the
# two lists agree.
#
# THE SUITE IS NEVER EMPTY. A test_suite with no `tests` holds every non-manual
# test of its package, and this package has none, so `bazel test //:verify_core`
# of an empty suite exits 4 ("no test targets"). Add a target here in the same
# commit that gives its row a bazel_target.
test_suite(
    name = "verify_core",
    # manual: keeps the suite out of `//...`. A test_suite that a wildcard
    # matches expands to its tests WITHOUT --build_tag_filters, so the
    # layering and sanitizer jobs (-analysis) built the analyser lanes through
    # it and stopped on "tool identity". Each member test is in `//...` on its
    # own, with its own tags, and `make verify-core` names this suite
    # directly. The tag does not filter the members: tests(//:verify_core)
    # is 21 with and without it.
    tags = ["manual"],
    tests = [
        "//tests/probes:alloc_doors_selftest",
        "//tests/probes:arc_daemon_blocks_selftest",
        "//tests/probes:arc_uaf_selftest",
        "//tests/probes:assert_corpus_selftest",
        "//tests/probes:ast_free_leak_selftest",
        "//tests/probes:deadlock_poll_selftest",
        "//tests/probes:diag_format_selftest",
        "//tests/probes:diagnostics_drift_selftest",
        "//tests/probes:false_deadlock_selftest",
        "//tests/probes:findings_probe",
        "//tests/probes:fpga_equiv_selftest",
        "//tests/probes:frontend_diff_selftest",
        "//tests/probes:golden_selftest",
        "//tests/probes:link_flags_selftest",
        "//tests/probes:llvm_repack_selftest",
        "//tests/probes:program_dump_probe",
        "//tests/probes:program_dump_selftest",
        "//tests/probes:runtime_seam_selftest",
        "//tests/probes:sim_false_deadlock_selftest",
        "//tests/probes:smoke_stdlib",
        "//tests/probes:smoke_stdlib_selftest",
        "//tests/probes:spec_conformance",
        "//tests/probes:spec_conformance_selftest",
        "//tests/probes:superset_probe",
        "//tests/probes:superset_selftest",
        "//tests/probes:targets_current_selftest",
        "//tests/probes:vendor_drift_selftest",
        "//tools:host_fingerprint_gate",
    ],
)
