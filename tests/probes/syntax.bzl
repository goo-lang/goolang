"""The gates of the forms that the lexer and the parser accept or refuse."""

load("//tools:goo_fixture.bzl", "goo_fixture")
load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_reject_probe")

def syntax_gates():
    """Declares the targets of this subject."""
    # asi-gocompat-probe: one case for each committed source
    # asi_gocompat/gc_<case>.goo, with its expected output in
    # asi_gocompat/gc_<case>.expected.txt (the sources were extracted from the
    # printf lines of the deleted Make recipe). The case list is the glob, so
    # removing a source shrinks the suite only through a visible diff of that
    # source, never through a forgotten line in this file. A source with no
    # expected file, or an expected file with no source, stops the analysis. Each
    # case is its own fixture, so a compiler edit re-runs only the cases whose
    # binary changed. The suite is the gate.
    _ASI_PREFIX = "asi_gocompat/gc_"

    _ASI_SRCS = native.glob([_ASI_PREFIX + "*.goo"])

    _ASI_EXPECTED = native.glob([_ASI_PREFIX + "*.expected.txt"])

    _ASI_GOCOMPAT = sorted([s[len(_ASI_PREFIX):-len(".goo")] for s in _ASI_SRCS])

    _ASI_EXPECTED_STEMS = sorted([e[len(_ASI_PREFIX):-len(".expected.txt")] for e in _ASI_EXPECTED])

    [
        fail("asi_gocompat: the source gc_%s.goo has no gc_%s.expected.txt" % (stem, stem))
        for stem in _ASI_GOCOMPAT
        if stem not in _ASI_EXPECTED_STEMS
    ]

    [
        fail("asi_gocompat: gc_%s.expected.txt has no gc_%s.goo" % (stem, stem))
        for stem in _ASI_EXPECTED_STEMS
        if stem not in _ASI_GOCOMPAT
    ]

    [
        fail("asi_gocompat: no case source found under tests/probes/asi_gocompat")
        for _ in [0]
        if not _ASI_GOCOMPAT
    ]

    [goo_fixture(
        name = "asi_gocompat_probe__" + stem,
        src = "asi_gocompat/gc_" + stem + ".goo",
        expected = "asi_gocompat/gc_" + stem + ".expected.txt",
    ) for stem in _ASI_GOCOMPAT]

    native.test_suite(
        name = "asi_gocompat_probe",
        tests = [":asi_gocompat_probe__" + stem for stem in _ASI_GOCOMPAT],
    )

    # Makefile recipe `blank-lines-probe` (Makefile:726 at base 72b6fa17, now
    # deleted).
    # P0-3: a run of blank lines must NOT overflow the stack. The newline ASI
    # handler now iterates instead of tail-recursing, so 1,000,000 consecutive
    # blank lines lex without a SIGSEGV. The fixture is generated at test time
    # (1MB+), never committed. Guards against a regression back to recursion.
    # The source is a genrule, as the recipe built it with `yes '' | head`, so no
    # 1 MB file enters the tree. awk replaces `yes | head`, because a genrule runs
    # under pipefail and `yes` dies of SIGPIPE (exit 141). The recipe checks the
    # compile exit 0 and the program exit 0: exit_code = 0 holds both (a compile
    # failure fails the runner, then the run exit is compared with 0). Equal.
    native.genrule(
        name = "blank_lines_probe_src",
        outs = ["blank_lines_probe.goo"],
        cmd = "awk 'BEGIN { for (i = 0; i < 1000000; i++) print \"\"; " +
              "print \"package main\"; print \"func main() {}\" }' > $@",
    )

    goo_expect_probe(
        name = "blank_lines_probe",
        src = ":blank_lines_probe_src",
        exit_code = 0,
    )

    # Makefile recipe `comment-lines-probe` (Makefile:741 at base 72b6fa17, now
    # deleted).
    # P0-5: a run of consecutive line comments must NOT overflow the stack. The
    # `//` and `/* */` comment-skip paths now iterate (continue the scan loop)
    # instead of tail-recursing, so 400,000 consecutive comment lines lex without
    # a SIGSEGV. The fixture is generated at test time, never committed. Guards
    # against a regression back to recursion (sibling of blank-lines-probe).
    # Same shape as blank_lines_probe: a genrule source, compile exit 0 and
    # program exit 0 (equal to the recipe).
    native.genrule(
        name = "comment_lines_probe_src",
        outs = ["comment_lines_probe.goo"],
        cmd = "awk 'BEGIN { print \"package main\"; print \"func main() {\"; " +
              "for (i = 0; i < 400000; i++) print \"// c\"; print \"}\" }' > $@",
    )

    goo_expect_probe(
        name = "comment_lines_probe",
        src = ":comment_lines_probe_src",
        exit_code = 0,
    )

    # Makefile recipe `asi-hardening-probe` (Makefile:1814 at base 72b6fa17, now
    # deleted).
    # ASI greedy-join hardening: a value-ending token must NOT silently absorb a
    # following `(`, `[`, or `.` across a newline. These three cases cannot be
    # run-and-diff goldens (the un-joined line 2 -- `(5)`, `[0]`, `.x` -- is not a
    # valid standalone statement), so each asserts the implementation-agnostic
    # invariant: the program must NOT compile-and-print the joined-WRONG value, and
    # must never reach the LLVM verifier with a crash. A clean front-end rejection
    # or a correct reparse both pass.
    # Per case the recipe checks: stderr holds no verifier text, and it is not
    # true that the compile exits 0 and the program prints the joined value.
    # stdout_not holds both. The runner compares `$(cat stdout)` with the value,
    # as the recipe's `$(./out)` does (trailing newlines dropped). The runner is
    # stricter: a signal exit of the compiler or the program fails the target,
    # and the program run has a timeout.
    # Case 1: `g := id` <nl> `(5)` -- pre-fix joins to `g := id(5)` -> prints 5.
    goo_expect_probe(
        name = "asi_hardening_probe__asi_call",
        src = "//tests/probes/fixtures:asi-hardening-probe/asi_call.goo",
        stdout_not = "5",
    )

    # Case 2: `b := a` <nl> `[0]` -- pre-fix joins to `b := a[0]` -> prints 10.
    # Red control of this target: tools/teeth/fixture-probe-generated-source/asi-hardening-probe-asi_index.patch (an
    # identifier followed by a newline and `[` joins again, so the program prints 10).
    goo_expect_probe(
        name = "asi_hardening_probe__asi_index",
        src = "//tests/probes/fixtures:asi-hardening-probe/asi_index.goo",
        stdout_not = "10",
    )

    # Case 3: `q := p` <nl> `.x` -- pre-fix joins to `q := p.x` -> prints 7.
    # Red control of this target: tools/teeth/fixture-probe-generated-source/asi-hardening-probe-asi_sel.patch (an
    # identifier followed by a newline and `.` joins again, so the program prints 7).
    goo_expect_probe(
        name = "asi_hardening_probe__asi_sel",
        src = "//tests/probes/fixtures:asi-hardening-probe/asi_sel.goo",
        stdout_not = "7",
    )

    native.test_suite(
        name = "asi_hardening_probe",
        tests = [
            ":asi_hardening_probe__asi_call",
            ":asi_hardening_probe__asi_index",
            ":asi_hardening_probe__asi_sel",
        ],
    )

    # Makefile recipe `iface-parse-probe` (Makefile:1767 at base 2f81be9f, now
    # deleted).
    # P4-1/P4-2: interface type declarations parse and resolve to TYPE_INTERFACE.
    # Empty interface, single-method, and a multi-method (sort.Interface-shaped)
    # form must all compile, and the interface name must be usable as a variable
    # type. Dispatch/satisfaction are later tasks (P4-3...P4-5); this gates the
    # front-end (grammar + type_from_ast) against regression.
    # The recipe compiles, requires exit 0, and requires that the COMPILE stderr
    # does not match `grep -qiE "Module verification failed|LLVM ERROR|syntax
    # error"`. It does not run the program. The recipe ERE is an alternation of 3
    # plain words, so 3 fixed strings with -i are the same check. That check is
    # compile_stderr_excludes with stderr_ignorecase (the runner reads the compile
    # stderr for it, not the stderr of the run). The run with exit 0 is stricter
    # than the recipe (owner ruling D3): the program must also run and exit 0.
    goo_expect_probe(
        name = "iface_parse_probe",
        src = "//tests/probes/fixtures:iface-parse-probe/iface_parse.goo",
        compile_stderr_excludes = [
            "Module verification failed",
            "LLVM ERROR",
            "syntax error",
        ],
        stderr_ignorecase = True,
        exit_code = 0,
    )

    # Makefile recipe `rawstring-cr-probe` (Makefile:622 at base 445f45eb, now deleted).
    # Task 5 (raw string literals): CR (0x0D) bytes must be STRIPPED from a raw
    # string's content per the Go spec (`a\r\nb` -> "a\nb"), so a raw string read
    # from a CRLF source file is line-ending-independent. A literal CR byte inside
    # a committed .goo golden fixture is risky — git autocrlf, an editor's line-
    # ending normalization, or a future `gofmt`-alike could silently rewrite CRLF
    # to LF before the compiler ever sees it, quietly defeating the coverage. This
    # probe sidesteps that by generating the source with `printf`, which writes
    # the exact byte every run instead of depending on a text file surviving
    # untouched.
    # The source is a genrule that writes the CR byte at build time, as the recipe's
    # printf did, so no CR byte sits in a committed file. The recipe checks:
    # compile (a failing compile stops make), run (a failing run stops make), and
    # `diff -u` of the stdout against "3\n97\n10\n98\n", which is byte exact.
    # stdout_equals is byte exact too, and the exit code is 0 for the compile and
    # the run, as in the recipe.
    native.genrule(
        name = "rawstring_cr_probe_src",
        outs = ["rawstring_cr_probe.goo"],
        cmd = "printf 'package main\\nimport \"fmt\"\\nfunc main() {\\n\\ts := `a\\r\\nb`\\n" +
              "\\tfmt.Println(len(s))\\n\\tfmt.Println(int(s[0]))\\n\\tfmt.Println(int(s[1]))\\n" +
              "\\tfmt.Println(int(s[2]))\\n}\\n' > $@",
    )

    goo_expect_probe(
        name = "rawstring_cr_probe",
        src = ":rawstring_cr_probe_src",
        exit_code = 0,
        stdout_equals = "3\n97\n10\n98",
    )

    # ---------------------------------------------------------------------------
    # Task 9 group A2a: six Make gates that were not source printf probes.
    # ---------------------------------------------------------------------------

    # Makefile recipe `hexesc-reject-probe` (Makefile:572 at base dca90a3a, now
    # deleted). Its own comment: "Stdlib table enabler B, negative gate: before the
    # fix `\xG1` and `\x` fell through the forgiving default and produced garbage
    # bytes with exit 0. Now the lexer returns NULL -> TOKEN_ERROR, so the program
    # fails to compile (rc != 0, no binary, diagnostic emitted)." A MALFORMED hex escape (fewer than two hex digits, or a non-hex
    # digit) must be REJECTED, not silently mis-decoded. The recipe, for each of the
    # two sources: (1) the compile exits non-zero, (2) no binary is emitted, (3)
    # `grep -qiE "error"` finds a diagnostic. goo_reject_probe holds all three, and
    # adds one check: stderr has no verifier noise. The sources were printf text.
    # The runner names the diagnostic with a fixed string, which is the same text
    # as the recipe's regex because "error" has no regex metacharacter.
    # Red control: tools/teeth/fixture-probe-bespoke/hexesc-reject-probe.patch (the
    # lexer turns a string with a malformed escape into an empty string).
    goo_reject_probe(
        name = "hexesc_reject_probe__nonhex",
        src = "//tests/probes/fixtures:hexesc-reject-probe/hexesc_reject_nonhex.goo",
        stderr_contains = "error",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "hexesc_reject_probe__short",
        src = "//tests/probes/fixtures:hexesc-reject-probe/hexesc_reject_short.goo",
        stderr_contains = "error",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "hexesc_reject_probe",
        tests = [
            ":hexesc_reject_probe__nonhex",
            ":hexesc_reject_probe__short",
        ],
    )

    # Makefile recipe `charlit-reject-probe` (Makefile:594 at base dca90a3a, now
    # deleted). Its own comment: "F3 negative gate: the lexer emits TOKEN_ERROR for
    # ''/'\z'/unterminated 'a), which the Bison bridge maps to an unknown token and
    # skips, so before the fix the literal vanished and the program compiled to a
    # running binary with exit 0 and no diagnostic." A MALFORMED char literal ('',
    # '\z', an unterminated 'a) must be
    # rejected cleanly, not dropped. The recipe, for each of the three sources:
    # (1) the compile exits non-zero, (2) no binary is emitted, (3)
    # `grep -qiE "error:"` finds a positioned lexer diagnostic. goo_reject_probe
    # holds all three and adds the verifier-noise check.
    # Red control: tools/teeth/fixture-probe-bespoke/charlit-reject-probe.patch (the
    # lexer turns a malformed char literal into the integer 0).
    goo_reject_probe(
        name = "charlit_reject_probe__empty",
        src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_empty.goo",
        stderr_contains = "error:",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "charlit_reject_probe__badescape",
        src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_badescape.goo",
        stderr_contains = "error:",
        stderr_ignorecase = True,
    )

    goo_reject_probe(
        name = "charlit_reject_probe__unterminated",
        src = "//tests/probes/fixtures:charlit-reject-probe/charlit_reject_unterminated.goo",
        stderr_contains = "error:",
        stderr_ignorecase = True,
    )

    native.test_suite(
        name = "charlit_reject_probe",
        tests = [
            ":charlit_reject_probe__empty",
            ":charlit_reject_probe__badescape",
            ":charlit_reject_probe__unterminated",
        ],
    )
