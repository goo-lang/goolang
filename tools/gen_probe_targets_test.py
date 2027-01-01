#!/usr/bin/env python3
"""Unit test of tools/gen_probe_targets.py (ruling R140).

The generator infers what a Makefile recipe asserts. A wrong inference is a
confidently green target, so every rule it has is tested twice: a recipe that
the rule READS, and a near recipe that it must still REFUSE. A rule with no
refusal case could be a rule that reads everything.

Each test pair belongs to one rule. Remove the rule from the generator and the
READ case or a REFUSE case fails. That was proved by hand, once per rule, and
the proof is in the report of dispatch 8-1A.

The test calls parse_printf_source() on recipe text. It reads no Makefile and
runs no compiler, so it is the same on every machine.
"""
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
# Not `import gen_probe_targets`: under Bazel the script's own directory is on
# sys.path through a symlink, and an import there could read the source tree
# instead of the runfile that the target declares.
_spec = importlib.util.spec_from_file_location(
    "gen_probe_targets", os.path.join(HERE, "gen_probe_targets.py"))
g = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(g)

STEM = "s1"


def parse(recipe, stem=STEM):
    """(target, reason) for one source of a gate with the given recipe text."""
    return g.parse_printf_source("some-probe", g.logical_lines(recipe), stem)


def refused(test, recipe, fragment=None, stem=STEM):
    t, why = parse(recipe, stem)
    test.assertIsNone(t, "the recipe was READ but must be refused: %r" % (t,))
    test.assertTrue(why, "a refusal must name its reason")
    if fragment:
        test.assertIn(fragment, why)


# ---------------------------------------------------------------------------
# Recipe shapes. Tabs and `\` continuations are the Makefile's own.
# ---------------------------------------------------------------------------
WRITE = "\t@printf 'package main\\nfunc main(){}\\n' > build/s1.goo\n"

# The reject shape the generator read before batch 1: a single logical line.
REJECT_ONE_LINE = WRITE + (
    "\t@$(COMPILER) -o build/s1 build/s1.goo > build/s1.out 2> build/s1.err; rc=$$?; \\\n"
    "\tif [ $$rc -eq 0 ]; then echo \"FAIL (accepted)\"; exit 1; fi; \\\n"
    "\tif [ -x build/s1 ]; then echo \"FAIL (binary)\"; exit 1; fi; \\\n"
    "\tif ! grep -q \"%s\" build/s1.err; then echo \"FAIL (diag)\"; cat build/s1.err; exit 1; fi\n")

# G3: the compile line and the run line, no `./` before the binary.
NOSLASH_COMPILE = ("\t@$(COMPILER) build/s1.goo -o build/s1 2>/dev/null "
                   "|| (echo \"FAIL: should compile\"; exit 1)\n")
NOSLASH_RUN = ("\t@build/s1; rc=$$?; \\\n"
               "\tif [ $$rc -ne 2 ]; then echo \"FAIL: got $$rc\"; exit 1; fi\n")
NOSLASH_DIAG_COMPILE = (
    "\t@\"$(COMPILER)\" build/s1.goo -o build/s1.out 2>build/s1.cerr || \\\n"
    "\t  { echo \"FAIL (compile)\"; cat build/s1.cerr; exit 1; }\n")
NOSLASH_DIAG_RUN = (
    "\t@build/s1.out 2>build/s1.err; rc=$$?; \\\n"
    "\t  if [ $$rc -ne 2 ]; then echo \"FAIL (exit $$rc)\"; cat build/s1.err; exit 1; fi; \\\n"
    "\t  if ! grep -q \"is not Counter\" build/s1.err; then echo \"FAIL (diag)\"; "
    "cat build/s1.err; exit 1; fi\n")

# G2: the diagnostic on its own recipe line.
SEP_COMPILE = ("\t@if $(COMPILER) -o build/s1 build/s1.goo 2>build/s1.err; "
               "then echo \"FAIL (compiled)\"; exit 1; fi\n")
SEP_DIAG = ("\t@grep -q \"out of bounds\" build/s1.err || "
            "{ echo \"FAIL (wrong msg)\"; cat build/s1.err; exit 1; }\n")
NEG_ACCEPT = ("\t@if ! $(COMPILER) -o build/s1 build/s1.goo 2>build/s1.err; "
              "then echo \"FAIL (rejected)\"; cat build/s1.err; exit 1; fi\n")


class OneLineRejectStillRead(unittest.TestCase):
    """The shape that produced the first 19 targets. Batch 1 must not move it."""

    def test_read(self):
        t, why = parse(REJECT_ONE_LINE % "copy: destination must be a slice")
        self.assertIsNone(why)
        self.assertTrue(t["reject"])
        self.assertEqual(t["stderr"], "copy: destination must be a slice")


def _same_line(extra):
    """REJECT_ONE_LINE with one more assertion on the SAME logical line."""
    base = REJECT_ONE_LINE % "wanted"
    assert base.endswith("fi\n")
    return base[:-1] + "; " + extra + "\n"


class OneLineRejectDropsNothing(unittest.TestCase):
    """Review of batch 1: a second assertion on the one logical reject line was
    dropped, and the line was read as a plain `wanted` target. Each case below
    asserts something a stderr_contains target cannot hold, so it is refused."""

    def test_refuse_grep_qv(self):
        refused(self, _same_line('if grep -qv "zzz" build/s1.err; then exit 1; fi'))

    def test_refuse_grep_q_space_v(self):
        refused(self, _same_line('if grep -q -v "zzz" build/s1.err; then exit 1; fi'))

    def test_refuse_grep_qw(self):
        refused(self, _same_line('if grep -qw "zzz" build/s1.err; then exit 1; fi'))

    def test_refuse_grep_c(self):
        refused(self, _same_line('test $$(grep -c "zzz" build/s1.err) -eq 0 || exit 1'))

    def test_refuse_single_quoted_pattern(self):
        refused(self, _same_line("if ! grep -q 'zzz' build/s1.err; then exit 1; fi"))

    def test_refuse_a_grep_of_another_file(self):
        # The SAME text, so only the file check can refuse it (two different
        # texts would be refused as "2 diagnostics" for another reason).
        refused(self, _same_line('if ! grep -q "wanted" build/other.err; then exit 1; fi'))

    def test_refuse_a_fail_branch_with_no_exit(self):
        recipe = (REJECT_ONE_LINE % "wanted").replace(
            'then echo "FAIL (diag)"; cat build/s1.err; exit 1; fi',
            'then echo "FAIL (diag)"; fi')
        self.assertNotEqual(recipe, REJECT_ONE_LINE % "wanted")
        refused(self, recipe)

    def test_refuse_then_colon(self):
        recipe = (REJECT_ONE_LINE % "wanted").replace(
            'then echo "FAIL (diag)"; cat build/s1.err; exit 1; fi', "then :; fi")
        self.assertNotEqual(recipe, REJECT_ONE_LINE % "wanted")
        refused(self, recipe)

    def test_refuse_an_example_reject_with_a_negated_guard(self):
        body = ("\t@$(COMPILER) -o build/x examples/x.goo 2>build/x.err; rc=$$?; "
                "if [ $$rc -eq 0 ]; then exit 1; fi; "
                "if ! grep -qiE \"Module verification failed\\|LLVM ERROR\" build/x.err; "
                "then exit 1; fi; "
                "if ! grep -q \"not allowed\" build/x.err; then exit 1; fi\n")
        t, why = g.parse("x-probe", body)
        self.assertIsNone(t, "a negated guard must not be read: %r" % (t,))


class R139Polarity(unittest.TestCase):
    """`if grep -q X; then FAIL` asserts X ABSENT. A stderr_contains target
    asserts X PRESENT. Reading the first as the second is green and wrong."""

    def test_read_if_not_grep_is_present(self):
        t, why = parse(REJECT_ONE_LINE % "wanted text")
        self.assertIsNone(why)
        self.assertEqual(t["stderr"], "wanted text")

    def test_refuse_if_grep_is_absent(self):
        recipe = REJECT_ONE_LINE.replace("if ! grep -q", "if grep -q")
        refused(self, recipe, "R139")

    def test_refuse_a_not_in_a_position_the_generator_does_not_read(self):
        # `X && ! grep ...` negates the grep, but not in the `if ! grep` form.
        recipe = REJECT_ONE_LINE.replace(
            "if ! grep -q", "if [ -n x ] && ! grep -q") % "x"
        refused(self, recipe, "R139")

    def test_refuse_a_negated_verifier_guard(self):
        # The guard is an ABSENCE check. A `!` on it inverts its meaning.
        recipe = REJECT_ONE_LINE % "wanted text" + (
            "\t@if ! grep -qiE \"Module verification failed|LLVM ERROR\" build/s1.err;"
            " then echo FAIL; exit 1; fi\n")
        refused(self, recipe)

    def test_refuse_a_grep_on_a_line_no_rule_reads(self):
        # The extra line asserts the text ABSENT. A target built from the other
        # lines would drop that assertion.
        recipe = REJECT_ONE_LINE % "wanted text" + (
            "\t@if grep -q \"forbidden\" build/s1.err; then echo FAIL; exit 1; fi\n")
        refused(self, recipe, "R139")

    def test_read_an_example_reject_with_present_grep(self):
        body = ("\t@$(COMPILER) -o build/x examples/x.goo 2>build/x.err; rc=$$?; "
                "if [ $$rc -eq 0 ]; then exit 1; fi; "
                "if ! grep -q \"not allowed\" build/x.err; then exit 1; fi\n")
        t, why = g.parse("x-probe", body)
        self.assertIsNone(why)
        self.assertEqual(t["stderr"], "not allowed")

    def test_refuse_an_example_reject_with_absent_grep(self):
        body = ("\t@$(COMPILER) -o build/x examples/x.goo 2>build/x.err; rc=$$?; "
                "if [ $$rc -eq 0 ]; then exit 1; fi; "
                "if grep -q \"forbidden\" build/x.err; then exit 1; fi\n")
        t, why = g.parse("x-probe", body)
        self.assertIsNone(t)
        self.assertIn("R139", why)


class G3RunLineWithoutDotSlash(unittest.TestCase):
    """`build/S; rc=$$?` and `build/S.out 2>build/S.err; rc=$$?`."""

    def test_read_exit_code_only(self):
        t, why = parse(WRITE + NOSLASH_COMPILE + NOSLASH_RUN)
        self.assertIsNone(why)
        self.assertFalse(t["reject"])
        self.assertEqual(t["exit"], "2")
        self.assertIsNone(t["stderr"])

    def test_read_exit_code_and_one_diagnostic(self):
        t, why = parse(WRITE + NOSLASH_DIAG_COMPILE + NOSLASH_DIAG_RUN)
        self.assertIsNone(why)
        self.assertEqual((t["exit"], t["stderr"]), ("2", "is not Counter"))

    def test_refuse_a_pipe_into_the_run(self):
        refused(self, WRITE + NOSLASH_COMPILE + NOSLASH_RUN.replace(
            "build/s1;", "build/s1 | cat;"))

    def test_refuse_an_argument_to_the_run(self):
        refused(self, WRITE + NOSLASH_COMPILE + NOSLASH_RUN.replace(
            "build/s1;", "build/s1 --flag;"))

    def test_refuse_a_run_whose_binary_is_not_the_compiled_one(self):
        refused(self, WRITE + NOSLASH_DIAG_COMPILE + NOSLASH_DIAG_RUN.replace(
            "build/s1.out", "build/s1"))

    def test_refuse_a_compile_line_with_a_second_check(self):
        refused(self, WRITE + NOSLASH_COMPILE.replace(
            "|| (echo", "&& test -x build/s1 || (echo") + NOSLASH_RUN)

    def test_refuse_a_second_exit_code(self):
        run = NOSLASH_RUN.replace("exit 1; fi\n",
                                  "exit 1; fi; if [ $$rc -ne 3 ]; then exit 1; fi\n")
        refused(self, WRITE + NOSLASH_COMPILE + run)

    def test_refuse_a_diagnostic_that_is_not_captured(self):
        run = NOSLASH_DIAG_RUN.replace(" 2>build/s1.err", "")
        refused(self, WRITE + NOSLASH_DIAG_COMPILE + run)

    def test_refuse_another_line_that_names_the_source(self):
        extra = "\t@test ! -s build/s1.out\n"
        refused(self, WRITE + NOSLASH_COMPILE + NOSLASH_RUN + extra)


class G4EscapedBrackets(unittest.TestCase):
    """In a BRE, `\\[` and `\\]` are the brackets themselves."""

    def test_read_escaped_brackets_become_fixed_text(self):
        t, why = parse(REJECT_ONE_LINE % r"copy: cannot copy \[\]string into \[\]int64")
        self.assertIsNone(why)
        self.assertEqual(t["stderr"], "copy: cannot copy []string into []int64")

    def test_refuse_a_dot(self):
        # A dot is a wildcard in a BRE: a fixed string would be stricter.
        refused(self, REJECT_ONE_LINE % r"cannot copy \[\]int...", "regex")

    def test_refuse_a_star(self):
        refused(self, REJECT_ONE_LINE % r"cannot copy \[\]int*", "regex")

    def test_refuse_a_group(self):
        refused(self, REJECT_ONE_LINE % r"cannot copy \(\[\]int\)", "regex")

    def test_refuse_an_unescaped_bracket(self):
        refused(self, REJECT_ONE_LINE % r"cannot copy []int", "regex")

    def test_refuse_a_backslash_that_is_not_a_bracket(self):
        refused(self, REJECT_ONE_LINE % r"cannot copy \n", "regex")

    def test_refuse_escapes_under_fixed_string_mode(self):
        # With -F the backslash is itself part of the text.
        recipe = REJECT_ONE_LINE.replace("grep -q", "grep -qF") % r"copy \[\]int"
        refused(self, recipe, "regex")


class G2DiagnosticOnItsOwnLine(unittest.TestCase):
    """`if COMPILER ...; then FAIL; fi` then `grep -q "X" err || { FAIL; }`,
    and the accept form `if ! COMPILER ...; then FAIL; fi`."""

    def test_read_separate_line_diagnostic(self):
        t, why = parse(WRITE + SEP_COMPILE + SEP_DIAG)
        self.assertIsNone(why)
        self.assertTrue(t["reject"])
        self.assertEqual(t["stderr"], "out of bounds")

    def test_refuse_a_negated_diagnostic_line(self):
        recipe = WRITE + SEP_COMPILE + (
            "\t@if grep -q \"out of bounds\" build/s1.err; then echo FAIL; exit 1; fi\n")
        refused(self, recipe)

    def test_refuse_a_diagnostic_line_with_a_regex(self):
        refused(self, WRITE + SEP_COMPILE + SEP_DIAG.replace("out of bounds", "out*of"),
                "regex")

    def test_refuse_two_diagnostic_lines(self):
        extra = SEP_DIAG.replace("out of bounds", "also needed")
        refused(self, WRITE + SEP_COMPILE + SEP_DIAG + extra)

    def test_refuse_a_compile_line_with_another_check(self):
        compile_line = SEP_COMPILE.replace("; fi\n", "; fi; test ! -x build/s1\n")
        refused(self, WRITE + compile_line + SEP_DIAG)

    def test_refuse_another_line_that_names_the_source(self):
        refused(self, WRITE + SEP_COMPILE + SEP_DIAG + "\t@test ! -e build/s1\n")

    def test_read_negated_accept(self):
        t, why = parse(WRITE + NEG_ACCEPT)
        self.assertIsNone(why)
        self.assertTrue(t.get("accept"))

    def test_refuse_an_accept_with_a_second_check(self):
        extra = "\t@grep -q \"warning\" build/s1.err || exit 1\n"
        refused(self, WRITE + NEG_ACCEPT + extra)

    def test_refuse_an_accept_that_runs_the_binary(self):
        extra = "\t@build/s1 || exit 1\n"
        refused(self, WRITE + NEG_ACCEPT + extra)

    def test_refuse_an_accept_whose_compile_line_has_other_text(self):
        refused(self, WRITE + NEG_ACCEPT.replace("2>build/s1.err;",
                                                 "2>build/s1.err | cat;"))


# G5: a run source whose stdout the recipe captures and compares to a literal.
# Two compile spellings occur in the Makefile; both are on ONE logical line
# with the rc test and the comparison.
G5_COMPILE_A = ("\t@\"$(COMPILER)\" build/s1.goo -o build/s1.out 2>build/s1.err; rc=$$?; \\\n"
                "\t  if [ $$rc -ne 0 ]; then echo \"FAIL (rejected)\"; cat build/s1.err; exit 1; fi; \\\n")
G5_RUN_A = ("\t  out=$$(./build/s1.out); if [ \"$$out\" != \"42\" ]; "
            "then echo \"FAIL (printed '$$out', want 42)\"; exit 1; fi\n")
G5_COMPILE_B = ("\t@$(COMPILER) -o build/s1 build/s1.goo > build/s1.out 2> build/s1.err; rc=$$?; \\\n"
                "\tif [ $$rc -ne 0 ]; then echo \"FAIL (rejected)\"; cat build/s1.err; exit 1; fi; \\\n")
G5_RUN_B = ("\tout=\"$$(./build/s1)\"; if [ \"$$out\" != \"3 1 2.5\" ]; "
            "then echo \"FAIL (output '$$out')\"; exit 1; fi\n")


class G5CapturedStdout(unittest.TestCase):
    def test_read_unquoted_substitution(self):
        t, why = parse(WRITE + G5_COMPILE_A + G5_RUN_A)
        self.assertIsNone(why)
        self.assertEqual(t["stdout"], "42")
        self.assertFalse(t.get("reject") or t.get("accept"))

    def test_read_quoted_substitution_and_the_other_compile_spelling(self):
        t, why = parse(WRITE + G5_COMPILE_B + G5_RUN_B)
        self.assertIsNone(why)
        self.assertEqual(t["stdout"], "3 1 2.5")

    def test_refuse_a_run_of_a_binary_the_compile_did_not_write(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A.replace("./build/s1.out", "./build/s1"))

    def test_refuse_a_pipe_inside_the_substitution(self):
        refused(self, WRITE + G5_COMPILE_B
                + G5_RUN_B.replace("./build/s1)", "./build/s1 | tr '\\n' ' ')"))

    def test_refuse_an_argument_to_the_binary(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A.replace("s1.out)", "s1.out x)"))

    def test_refuse_stderr_merged_into_the_capture(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A.replace("s1.out)", "s1.out 2>&1)"))

    def test_refuse_an_equality_test(self):
        # `=` fails the recipe when the output MATCHES: the opposite assertion.
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A.replace("!=", "="))

    def test_refuse_a_literal_the_genrule_cannot_spell_exactly(self):
        for lit in ("", "a$$b", "a\\\\b", "it's", "a`b`"):
            with self.subTest(lit=lit):
                refused(self, WRITE + G5_COMPILE_A
                        + G5_RUN_A.replace('!= "42"', '!= "%s"' % lit))

    def test_refuse_a_literal_whose_whitespace_normalising_would_change(self):
        # The recipe line is read with each whitespace run made one space, so
        # the literal must be read from the raw line or the target would
        # expect "a b" where the recipe wants "a  b".
        for lit in ("a  b", "a\tb", "a \t b"):
            with self.subTest(lit=lit):
                refused(self, WRITE + G5_COMPILE_A
                        + G5_RUN_A.replace('!= "42"', '!= "%s"' % lit))

    def test_refuse_a_compile_and_a_run_on_separate_lines(self):
        refused(self, WRITE + G5_COMPILE_A.rstrip("\\\n") + "\n" + G5_RUN_A)

    def test_refuse_a_second_run_of_the_binary(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A + "\t@./build/s1.out\n")

    def test_refuse_a_verifier_guard_on_the_line(self):
        # Run mode does not check for verifier noise, so the target would drop it.
        guard = ("\t  if grep -qiE \"Module verification failed|LLVM ERROR\" build/s1.err; "
                 "then echo \"FAIL (verifier)\"; cat build/s1.err; exit 1; fi; \\\n")
        refused(self, WRITE + G5_COMPILE_A + guard + G5_RUN_A)

    def test_refuse_a_check_after_the_comparison(self):
        refused(self, WRITE + G5_COMPILE_A
                + G5_RUN_A.replace("exit 1; fi\n", "exit 1; fi; test -s build/s1.err\n"))

    def test_refuse_a_comparison_that_does_not_exit(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A.replace("; exit 1; fi\n", "; fi\n"))

    def test_refuse_a_compile_without_the_rc_test(self):
        no_rc = G5_COMPILE_A.split("\\\n")[0] + "\\\n"
        refused(self, WRITE + no_rc + G5_RUN_A)

    def test_refuse_a_second_line_that_names_the_source(self):
        refused(self, WRITE + G5_COMPILE_A + G5_RUN_A + "\t@test ! -s build/s1.err\n")

    def test_read_with_a_line_that_only_removes_stale_binaries(self):
        # A Bazel action starts from an empty output tree, so the rm the Make
        # recipe needs before its compile asserts nothing the target drops.
        rm = "\t@rm -f build/s0 build/s1\n"
        t, why = parse(WRITE + rm + G5_COMPILE_B + G5_RUN_B)
        self.assertIsNone(why)
        self.assertEqual(t["stdout"], "3 1 2.5")

    def test_refuse_an_rm_line_that_does_more(self):
        for rm in ("\t@rm -f build/s1 && test ! -e build/s1\n",
                   "\t@rm -f build/s1; grep -q x build/s1.err || exit 1\n",
                   "\t@rm build/s1\n"):
            with self.subTest(rm=rm):
                refused(self, WRITE + rm + G5_COMPILE_B + G5_RUN_B)

    def test_emit_writes_the_literal_and_one_newline(self):
        t, _ = parse(WRITE + G5_COMPILE_B + G5_RUN_B)
        text = "\n".join(g.emit_stdout_target(t))
        self.assertIn("printf '%s\\\\n' '3 1 2.5' > $@", text)
        self.assertIn('expected = ":%s_expected"' % t["name"], text)
        self.assertIn("goo_fixture(", text)

class PrintfRowRefusal(unittest.TestCase):
    """main() refuses a `printf` census row (Task 9).

    The extractor and its extracted copies are gone, so a printf gate has no
    source to read. A silent skip would look like a migrated gate.
    """

    def run_main(self, census_text):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "census.txt")
            with open(path, "w") as f:
                f.write(census_text)
            os.mkdir(os.path.join(d, "tools"))
            shutil.copy(os.path.join(HERE, "makefiles.py"), os.path.join(d, "tools"))
            with open(os.path.join(d, "Makefile"), "w") as f:
                f.write("some-probe:\n")
            return subprocess.run(
                [sys.executable, "-I", os.path.join(HERE, "gen_probe_targets.py"), path],
                capture_output=True, text=True, cwd=d)

    def test_read_a_census_with_no_printf_row(self):
        r = self.run_main("bespoke some-probe\n")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("def generated_probes():", r.stdout)

    def test_refuse_a_census_with_a_printf_row(self):
        r = self.run_main("bespoke some-probe\nprintf new-printf-probe\n")
        self.assertEqual(r.returncode, 2, r.stderr)
        self.assertIn("new-printf-probe", r.stderr)
        self.assertEqual(r.stdout, "", "no generated.bzl text may come out")


if __name__ == "__main__":
    unittest.main()
