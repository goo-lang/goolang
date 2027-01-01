"""The gates of the command line and the linker of bin/goo."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def command_line_gates():
    """Declares the targets of this subject."""
    # Task 14, the script-backed gates. The EXEMPLAR: every other one copies this
    # shape. The script is the assertion, so there is nothing to generate -- only
    # the COMPILER contract to satisfy.
    goo_script_probe(
        name = "exit_code_probe",
        script = "//:scripts/exit_code_probe.sh",
    )

    # Task 14: the script-backed gates that a sandbox can run.
    goo_script_probe(
        name = "lexer_keyword_probe",
        script = "//:scripts/lexer_keyword_probe.sh",
    )

    goo_script_probe(
        name = "link_flags_probe",
        # It tests the default linker, gcc.
        plain_runtime = True,
        script = "//:scripts/link_flags_probe.sh",
    )

    # The hermetic link recipe: the pinned clang, lld and glibc 2.39 sysroot link a
    # Goo program through --linker/--link-flag, and the linker's --trace proves
    # every C start file and shared library came from the sysroot.
    goo_script_probe(
        name = "hermetic_link_probe",
        script = "//:scripts/hermetic_link_probe.sh",
        data = [
            "@llvm_sysroot//sysroot",
            "@llvm_toolchain_llvm//:bin/clang",
            "@llvm_toolchain_llvm//:bin/ld.lld",
            "@llvm_toolchain_llvm//:bin/lld",
            "//goostd:files",
        ],
        env = {
            "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
            "HERMETIC_SYSROOT": "$(rootpath @llvm_sysroot//sysroot)",
        },
    )

    # Canned --trace logs against a temporary sysroot: a host crt1.o, an empty
    # trace, and a directory and a file symlink out of the sysroot must each turn
    # check_trace red. No toolchain, so the verdict reads no machine state.
    goo_script_probe(
        name = "hermetic_link_selftest",
        size = "small",
        script = "//:scripts/hermetic_link_probe.sh",
        args = ["--self-test"],
    )

    # Every top-level examples/*.goo parses, except the deliberate rejects listed
    # with a reason in tests/examples_parse/reject-allowlist.txt. 22 sketches that
    # did not parse sat in examples/ unread by any gate until 2026-12-12.
    goo_script_probe(
        name = "examples_parse_probe",
        script = "//:scripts/examples_parse_probe.sh",
        data = ["//tests/examples_parse:reject-allowlist.txt"],
    )

    goo_script_probe(
        name = "examples_parse_selftest",
        size = "small",
        script = "//:scripts/examples_parse_probe.sh",
        args = ["--self-test"],
        data = ["//tests/examples_parse:reject-allowlist.txt"],
    )

    goo_script_probe(
        name = "link_libs_probe",
        script = "//:scripts/link_libs_probe.sh",
    )

    goo_script_probe(
        name = "link_libs_selftest",
        script = "//:scripts/link_libs_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "link_spaces_probe",
        script = "//:scripts/link_spaces_probe.sh",
    )

    goo_script_probe(
        name = "link_spaces_selftest",
        script = "//:scripts/link_spaces_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "link_cleanup_probe",
        script = "//:scripts/link_cleanup_probe.sh",
    )

    goo_script_probe(
        name = "link_cleanup_selftest",
        script = "//:scripts/link_cleanup_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "opt_differs_probe",
        script = "//:scripts/opt_differs_probe.sh",
    )

    goo_script_probe(
        name = "opt_differs_selftest",
        script = "//:scripts/opt_differs_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "run_exit_probe",
        script = "//:scripts/run_exit_probe.sh",
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "run_exit_selftest",
        script = "//:scripts/run_exit_probe.sh",
        args = ["--self-test"],
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "subcommand_probe",
        script = "//:scripts/subcommand_probe.sh",
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "subcommand_selftest",
        script = "//:scripts/subcommand_probe.sh",
        args = ["--self-test"],
        data = ["//goostd:files"],
    )

    goo_script_probe(
        name = "gpu_kernel_reject_probe",
        script = "//:scripts/gpu_kernel_reject_probe.sh",
    )

    goo_script_probe(
        name = "gpu_kernel_reject_selftest",
        script = "//:scripts/gpu_kernel_reject_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "goo_test_probe",
        script = "//:scripts/goo_test_probe.sh",
        # The --sim run of testdeferpkg links the simulator runtime archive.
        data = [
            "//:scripts/strip_asan_notice.sh",
            "//examples:test_packages",
            "//src/runtime:goo_runtime_sim_archive",
        ],
        env = {"GOO_RUNTIME_SIM": "$(rootpath //src/runtime:goo_runtime_sim_archive)"},
    )

    # Stub compilers around the real one: each injection must turn the probe red.
    goo_script_probe(
        name = "link_flags_selftest",
        # It tests the default linker, gcc.
        plain_runtime = True,
        size = "small",
        script = "//:scripts/link_flags_probe.sh",
        args = ["--self-test"],
    )

    goo_script_probe(
        name = "diag_format_selftest",
        size = "small",
        script = "//:scripts/diag_format_probe.sh",
        args = ["--self-test"],
        data = ["//tests/diag_format:fixtures"],
    )

    # ---------------------------------------------------------------------------
    # The script-probe family (Task 9, family 3). The script is the assertion, so
    # a target runs the script with the arguments of its Make recipe, and nothing
    # else. The Make recipes are deleted in the next commit.
    # ---------------------------------------------------------------------------

    # The Make recipe of diag-format-probe is the MAIN path only. Its --self-test is
    # the paired gate diag-format-selftest above. The script writes only below
    # mktemp -d, so it shares no path with that target.
    goo_script_probe(
        name = "diag_format_probe",
        size = "small",
        script = "//:scripts/diag_format_probe.sh",
        data = ["//tests/diag_format:fixtures"],
    )

    # Makefile recipe `outoftree-probe` (Makefile:1585 at base 445f45eb, now deleted).
    # port-unblockers #1: goostd resolution (GOOROOT) must be cwd-independent
    # too, not just the runtime archive (cwd-link-probe covers that half).
    # Compiled+run from build/oot (cwd != repo root) with an `import "strings"`
    # program: pass 1 unsets GOOROOT so resolution must fall through to the
    # dev-tree exe-relative branch (<exe-dir>/../goostd, mirroring how
    # cwd-link-probe's binary resolves lib/libgoo_runtime.a); pass 2 pins
    # GOOROOT explicitly to the repo root (the directory containing goostd/)
    # to prove the env-var override in goo_gooroot_dir()'s precedence works
    # standalone. See src/package/import_resolver.c: goo_gooroot_dir().
    # The recipe compiles from build/oot, with a cwd that is not the repo root, in
    # two passes: GOOROOT="" (the compiler finds goostd beside its own executable),
    # then GOOROOT set to the repo root. A pass needs compile exit 0 and the output
    # "3". goo_expect_probe cannot hold this: its runner compiles in the runfiles
    # root (where the ./goostd fallback hides the tier under test), exports no
    # GOOROOT and runs the compiler where no goostd sits beside it. So this is a
    # script probe, scripts/outoftree_probe.sh, which holds both passes. See its
    # header. The program must also exit 0 there (stricter).
    goo_script_probe(
        name = "outoftree_probe",
        # The script copies the compiler: goo finds goostd beside its executable.
        plain_runtime = True,
        script = "//:scripts/outoftree_probe.sh",
        size = "small",
        args = ["$(rootpath //tests/probes/fixtures:outoftree-probe/prog.goo)"],
        data = [
            "//goostd:files",
            "//tests/probes/fixtures:outoftree-probe/prog.goo",
        ],
    )

    # The --self-test arm of scripts/outoftree_probe.sh: a pass-through stub stays
    # green, and four stubs that each break one check turn the script red.
    goo_script_probe(
        name = "outoftree_selftest",
        script = "//:scripts/outoftree_probe.sh",
        args = [
            "--self-test",
            "$(rootpath //tests/probes/fixtures:outoftree-probe/prog.goo)",
        ],
        data = [
            "//goostd:files",
            "//tests/probes/fixtures:outoftree-probe/prog.goo",
        ],
        size = "small",
    )

    goo_script_probe(
        name = "cwd_link_probe",
        # The compiler finds the archive from its own place, with no GOO_RUNTIME.
        plain_runtime = True,
        script = "//:scripts/env_probes.sh",
        size = "small",
        args = ["cwd-link-probe"],
    )

    goo_script_probe(
        name = "readline_probe",
        script = "//:scripts/env_probes.sh",
        size = "small",
        args = ["readline-probe"],
        data = ["//goostd:files"],
    )
