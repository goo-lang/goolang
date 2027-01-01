"""The gates of the standard library and of the packaged toolchain."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_reject_probe", "goo_script_probe")

def library_gates():
    """Declares the targets of this subject."""
    # The FIRST automated execution of resolver tier 2: an extracted, packaged
    # toolchain must compile and run a program that imports a vendored package,
    # with no environment variable set and from an unrelated directory. Needs
    # the compiler and the runtime archive (needs_compiler defaults True),
    # scripts/package_toolchain.sh and scripts/check_stdlib_coverage.sh, and the
    # stdlib it packages. No self-test target: release-package-probe has no
    # make gate that passes --self-test.
    #
    # package_toolchain.sh stages goostd with `cp -rL`, not `cp -r`: under Bazel
    # this probe's goostd data arrives as symlinks into the source tree, and
    # plain -r would have packaged the symlinks rather than their content, so
    # the tarball would not survive being moved off this machine. Measured
    # after the fix: the extracted tarball holds 0 symlinks
    # (`find <extracted> -type l | wc -l`).
    goo_script_probe(
        name = "release_package_probe",
        # The script packages the compiler and runs it from the package.
        plain_runtime = True,
        script = "//:scripts/release_package_probe.sh",
        data = [
            "//:probe_scripts",
            "//:release_docs",
            "//tools/san:plain_runtime_sim_archive",
            "//goostd:files",
            "//tests/stdlib:tables",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //tools/san:plain_runtime_sim_archive)"},
    )

    # Builds a synthetic vendored tree. The real tree is not read, but the probe
    # still reads the lexer's reserved words from src/lexer/token.c.
    goo_script_probe(
        name = "vendor_drift_selftest",
        size = "small",
        script = "//:scripts/vendor_drift_probe.sh",
        args = ["--self-test"],
        data = [
            "//goostd:files",
            "//third_party:go_pristine",
            "//tools:goo_reserved.py",
            "//src/lexer:probe_sources",
        ],
        needs_compiler = False,
    )

    # Forward references (Go package-scope semantics): a function body may call a
    # function declared LATER in the same file/package. Requires the type checker's
    # two-pass signature hoist AND the codegen prototype pre-pass; for a package it
    # additionally requires intra-package calls to resolve the package-mangled
    # symbol. Regression guard: neither a clean "Undefined" type error nor an LLVM
    # verifier failure is acceptable — the programs must compile and run.
    # main_fwd: main -> helper -> leaf, both declared below main.
    # Package case: goostd/fwdref (Triple declared before the Double it calls).
    native.genrule(
        name = "forward_ref_probe__fr_main_expected",
        outs = ["forward_ref_probe__fr_main.expected.txt"],
        cmd = "printf '%s\\n' '41' > $@",
    )

    goo_fixture(
        name = "forward_ref_probe__fr_main",
        src = "//tests/probes/fixtures:forward-ref-probe/fr_main.goo",
        expected = ":forward_ref_probe__fr_main_expected",
    )

    native.genrule(
        name = "forward_ref_probe__fr_pkg_expected",
        outs = ["forward_ref_probe__fr_pkg.expected.txt"],
        cmd = "printf '%s\\n' '42' > $@",
    )

    goo_fixture(
        name = "forward_ref_probe__fr_pkg",
        src = "//tests/probes/fixtures:forward-ref-probe/fr_pkg.goo",
        expected = ":forward_ref_probe__fr_pkg_expected",
    )

    native.test_suite(
        name = "forward_ref_probe",
        tests = [
            ":forward_ref_probe__fr_main",
            ":forward_ref_probe__fr_pkg",
        ],
    )

    # Stdlib Phase 1: a CROSS-PACKAGE call (`pkg.Fn(args)`) into a source-compiled
    # package must type-check its arguments against the export's real signature. A
    # width mismatch from a NON-LITERAL operand (an int32 variable into an int64
    # param) or wrong arity must be rejected at type-check with a clean diagnostic,
    # NOT reach the LLVM verifier ("Call parameter type does not match function
    # signature!"). An untyped integer LITERAL, by contrast, ADAPTS to the parameter
    # type (narrow integer-literal adaptation) — pac_lit below proves Half(84) both
    # compiles and computes. The hardcoded stdlib shims (fmt.Println etc.) carry
    # param-less stubs and stay UNchecked — the happy-path arm drives fmt.Println.
    # Fixture package: goostd/pkgcheck (Half(int64) int64, Double(int) int); imports
    # resolve via the ./goostd cwd fallback (compiler run from the repo root).
    goo_reject_probe(
        name = "pkg_argcheck_probe__pac_arity",
        src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_arity.goo",
        stderr_contains = "wrong number of arguments",
        stderr_ignorecase = True,
    )

    native.genrule(
        name = "pkg_argcheck_probe__pac_lit_expected",
        outs = ["pkg_argcheck_probe__pac_lit.expected.txt"],
        cmd = "printf '%s\\n' '42' > $@",
    )

    goo_fixture(
        name = "pkg_argcheck_probe__pac_lit",
        src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_lit.goo",
        expected = ":pkg_argcheck_probe__pac_lit_expected",
    )

    native.genrule(
        name = "pkg_argcheck_probe__pac_ok_expected",
        outs = ["pkg_argcheck_probe__pac_ok.expected.txt"],
        cmd = "printf '%s\\n' '42' > $@",
    )

    goo_fixture(
        name = "pkg_argcheck_probe__pac_ok",
        src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_ok.goo",
        expected = ":pkg_argcheck_probe__pac_ok_expected",
    )

    goo_reject_probe(
        name = "pkg_argcheck_probe__pac_width",
        src = "//tests/probes/fixtures:pkg-argcheck-probe/pac_width.goo",
        stderr_contains = "cannot use int32 as int64",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "pkg_argcheck_probe",
        tests = [
            ":pkg_argcheck_probe__pac_arity",
            ":pkg_argcheck_probe__pac_lit",
            ":pkg_argcheck_probe__pac_ok",
            ":pkg_argcheck_probe__pac_width",
        ],
    )

    # The main half of vendor-drift-probe. vendor_drift_selftest above builds
    # synthetic trees; this one compares the real vendored tree with its pristine
    # copy and the ledger.
    goo_script_probe(
        name = "vendor_drift_probe",
        size = "small",
        script = "//:scripts/vendor_drift_probe.sh",
        data = [
            "//goostd:files",
            "//src/lexer:probe_sources",
            "//third_party:go_pristine",
            "//tools:goo_reserved.py",
        ],
        needs_compiler = False,
    )

    # `goo test` on each library package that has tests, in goostd/ and in
    # tests/stdlib/. The coverage gate below counts the symbols in those files.
    goo_script_probe(
        name = "package_test_probe",
        size = "small",
        script = "//:scripts/package_test_probe.sh",
        data = [
            "//goostd:files",
            "//tests/stdlib:package_tests",
        ],
    )

    goo_script_probe(
        name = "package_test_selftest",
        size = "small",
        script = "//:scripts/package_test_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    # P4.11 shim-table drift catch: every stdlib symbol needs smoke coverage. It
    # reads the shim tables in src/types, the golden fixtures in examples/ (the
    # .goo with a sibling .expected.txt) and the goostd package tests.
    goo_script_probe(
        name = "stdlib_smoke_coverage",
        size = "small",
        script = "//:scripts/check_stdlib_coverage.sh",
        data = [
            "//:probe_scripts",
            "//examples:all_fixtures",
            "//goostd:files",
            "//src/types:probe_sources",
            "//tests/stdlib:tables",
        ],
        needs_compiler = False,
    )

    # Gate T-4 stdlib-api-ratchet (trusted-stdlib design section 7): the count of
    # linux/amd64 API symbols that a golden fixture or a goostd test calls never
    # falls below tests/stdlib/api-floor.txt. It needs python3 and bash only (the
    # denominator is a committed snapshot), and it never skips. It runs
    # scripts/stdlib-coverage.py, which runs scripts/check_stdlib_coverage.sh, so
    # the data holds the scripts (the .py file apart), the fixtures, the stdlib, the shim tables in
    # src/types and the three files of tests/stdlib. The paired gate is
    # stdlib_api_ratchet_selftest below.
    goo_script_probe(
        name = "stdlib_api_ratchet",
        size = "small",
        script = "//:scripts/stdlib_api_ratchet.sh",
        data = [
            "//:probe_scripts",
            "//:scripts/stdlib-coverage.py",
            "//examples:all_fixtures",
            "//goostd:files",
            "//src/types:probe_sources",
            "//tests/stdlib:ratchet",
        ],
        needs_compiler = False,
    )

    # The self-test runs each fault in a temporary copy of that data, and it runs
    # package_toolchain.sh for fault (m), so the data is the same as the main
    # path. The copies use cp -RL, because Bazel data arrives as symlinks. It takes
    # about 135 s, and CI needs 1.6 times longer, so it is `large`.
    #
    # NIGHTLY ONLY. This one target takes about 215 s in CI and reads every probe
    # script, so a one-line script edit would rerun it, past the Task 12 budget (b)
    # of 180 s for such a rerun. It is tagged `manual`, so
    # //:verify_core and `//...` in PR CI never run it. It runs when it is named:
    # the Make gate stdlib-api-ratchet-selftest, a prerequisite of verify-nightly
    # and verify, names it. The control patch is
    # tools/teeth/self-test/stdlib-api-ratchet-selftest.patch.
    goo_script_probe(
        name = "stdlib_api_ratchet_selftest",
        size = "large",
        tags = ["manual"],
        script = "//:scripts/stdlib_api_ratchet.sh",
        args = ["--self-test"],
        data = [
            "//:probe_scripts",
            "//:scripts/stdlib-coverage.py",
            "//examples:all_fixtures",
            "//goostd:files",
            "//src/types:probe_sources",
            "//tests/stdlib:ratchet",
        ],
        needs_compiler = False,
    )

    # Makefile recipe `reldir-import-probe` (Makefile:1853 at base 445f45eb, now deleted).
    # P4.5: source-dir-relative imports. Three throwaway package trees under
    # build/reldir_probe/, each proving one resolution rule from the design doc
    # (docs/superpowers/specs/2026-07-10-p4-packages-a-design.md):
    #   - rel: "./mathx" resolves against the MAIN FILE'S OWN DIRECTORY, with no
    #     matching entry anywhere under GOOROOT (proves the source-dir tier is
    #     real, not an accidental GOOROOT hit).
    #   - local: a bare "onlylocal" import — absent from GOOROOT — falls back to
    #     the main file's directory as the LAST tier.
    #   - shadow: a bare "mypkg" import exists in BOTH goostd/mypkg (Double(n) =
    #     n+n) and a same-named local directory (Double(n) = n*3, deliberately
    #     different). GOOROOT must win — asserted by behavior (21 -> 42, not 63)
    #     since the resolver returns no other signal distinguishing the tiers.
    #     This is the deliberate roadmap deviation: source-dir is a FALLBACK,
    #     never a shadow, to avoid a local dir silently hijacking a stdlib name.
    # The recipe builds three package trees under one directory and compiles three
    # main files there. Each case needs compile exit 0 and the output of the
    # comment above ($(...) drops the final newline): rel 42, local 77, shadow 42.
    # One goo_expect_probe case for each main file, with the three package
    # directories beside the mains as in the recipe. The goostd directory comes from
    # the cwd fallback (./goostd in the runfiles root). The target compares stdout
    # exactly and needs program exit 0 (both stricter).
    native.filegroup(
        name = "reldir_import_probe_pkgs",
        srcs = [
            "//tests/probes/fixtures:reldir-import-probe/mathx/mathx.go",
            "//tests/probes/fixtures:reldir-import-probe/mypkg/mypkg.go",
            "//tests/probes/fixtures:reldir-import-probe/onlylocal/onlylocal.go",
        ],
    )

    goo_expect_probe(
        name = "reldir_import_probe__rel",
        src = "//tests/probes/fixtures:reldir-import-probe/rel_main.goo",
        exit_code = 0,
        stdout_equals = "42",
        extra_data = [":reldir_import_probe_pkgs"],
    )

    goo_expect_probe(
        name = "reldir_import_probe__local",
        src = "//tests/probes/fixtures:reldir-import-probe/local_main.goo",
        exit_code = 0,
        stdout_equals = "77",
        extra_data = [":reldir_import_probe_pkgs"],
    )

    goo_expect_probe(
        name = "reldir_import_probe__shadow",
        src = "//tests/probes/fixtures:reldir-import-probe/shadow_main.goo",
        exit_code = 0,
        stdout_equals = "42",
        extra_data = [":reldir_import_probe_pkgs"],
    )

    native.test_suite(
        name = "reldir_import_probe",
        tests = [
            ":reldir_import_probe__local",
            ":reldir_import_probe__rel",
            ":reldir_import_probe__shadow",
        ],
    )
