"""The gates of the Goo-0 compiler."""

load("//tools:goo_probe.bzl", "goo_script_probe")

def goo0_gates():
    """Declares the targets of this subject."""
    # Goo-0 (ADR 0008): the subset checker accepts the conformance program and the
    # walking skeleton and refuses each reject fixture for its named reason; the
    # skeleton's IR, through the pinned clang, links against the runtime and runs;
    # and the same IR calling a missing runtime symbol fails to link.
    goo_script_probe(
        name = "goo0_probe",
        # The script links the archive with gcc.
        plain_runtime = True,
        script = "//:scripts/goo0_probe.sh",
        data = [
            "//:goo0_sources",
            "//goostd:files",
            "//tools:goo0_subset.py",
            "@llvm_toolchain_llvm//:bin/clang",
        ],
        env = {
            "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
        },
    )

    goo_script_probe(
        name = "goo0_selftest",
        size = "small",
        script = "//:scripts/goo0_probe.sh",
        args = ["--self-test"],
        data = [
            "//:goo0_sources",
            "//tools:goo0_subset.py",
            "@llvm_toolchain_llvm//:bin/clang",
        ],
        env = {
            "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
        },
    )

    # The stage-1 compiler, written in Goo-0 and built by the C compiler, one
    # stage at a time. The lexer: its token stream equals go/scanner's goldens, and
    # every lexer reject is refused.
    #
    # Each of the four stage gates is a family of its own in tools/families.tsv
    # ("goo0 stage 1 (lexer)" and so on). family_parity refuses a control that
    # turns another target of the SAME family red, and no control of a stage can
    # be that specific: every stage1/*.goo is in the corpus of every stage, so an
    # edit to one changes a golden of all three dumps, and a defect in one stage
    # reaches each later stage. A new stage gate needs its own family as well.
    goo_script_probe(
        name = "goo0_lexer_probe",
        script = "//:scripts/goo0_stage1_probe.sh",
        args = ["--stage", "tokens"],
        data = [
            "//:goo0_sources",
            "//:goo0_stage1_files",
            "//goostd:files",
            "//tools:goo0_subset.py",
        ],
    )

    # The parser: its syntax tree equals go/parser's goldens, node for node with
    # go/ast's positions, and every parse reject is refused.
    goo_script_probe(
        name = "goo0_parser_probe",
        script = "//:scripts/goo0_stage1_probe.sh",
        args = ["--stage", "ast"],
        data = [
            "//:goo0_sources",
            "//:goo0_stage1_files",
            "//goostd:files",
            "//tools:goo0_subset.py",
        ],
    )

    # The checker: what it decides about each package (every name's object, every
    # expression's type, mode and constant value) equals go/types' goldens, and
    # every type reject is refused.
    goo_script_probe(
        name = "goo0_checker_probe",
        script = "//:scripts/goo0_stage1_probe.sh",
        args = ["--stage", "types"],
        data = [
            "//:goo0_sources",
            "//:goo0_stage1_files",
            "//goostd:files",
            "//tools:goo0_subset.py",
        ],
    )

    # The emitter: each program in tests/goo0/run/, built by stage 1 (its IR
    # through the pinned clang) at -O0 and -O2, gives its committed result and
    # bin/goo's build's result.
    goo_script_probe(
        name = "goo0_emitter_probe",
        # The script links the archive with gcc.
        plain_runtime = True,
        script = "//:scripts/goo0_emit_probe.sh",
        data = [
            "//:goo0_stage1_files",
            "//goostd:files",
            "@llvm_toolchain_llvm//:bin/clang",
        ],
        env = {
            "HERMETIC_CLANG": "$(rootpath @llvm_toolchain_llvm//:bin/clang)",
        },
    )

    goo_script_probe(
        name = "goo0_emitter_selftest",
        size = "small",
        script = "//:scripts/goo0_emit_probe.sh",
        args = ["--self-test"],
        needs_compiler = False,
    )

    # ADR 0008's memory bound: every stage of stage 1, run over stage 1's own
    # source, peaks at or under 200 MB.
    goo_script_probe(
        name = "goo0_rss_probe",
        script = "//:scripts/goo0_rss_probe.sh",
        data = [
            "//:goo0_stage1_files",
            "//goostd:files",
        ],
    )

    goo_script_probe(
        name = "goo0_rss_selftest",
        script = "//:scripts/goo0_rss_probe.sh",
        args = ["--self-test"],
    )

    # One self-test serves all three: the stages share every check.
    goo_script_probe(
        name = "goo0_lexer_selftest",
        size = "small",
        script = "//:scripts/goo0_stage1_probe.sh",
        args = ["--self-test"],
        # The self-test drives a fake stage 1 over canned files: no compiler.
        needs_compiler = False,
    )
