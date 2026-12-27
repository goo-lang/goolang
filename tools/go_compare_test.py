#!/usr/bin/env python3
"""Unit test of tools/go_compare.py. It needs neither Go nor bin/goo."""
import importlib.util
import io
import os
import re
import sys
import tempfile
import unittest
import unittest.mock

HERE = os.path.dirname(os.path.abspath(__file__))
# By path, for the reason given in gen_probe_targets_test.py.
_spec = importlib.util.spec_from_file_location("go_compare", os.path.join(HERE, "go_compare.py"))
g = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(g)


class Grammar(unittest.TestCase):
    def test_each_name_has_a_rule(self):
        templates = [t for table in (g.LEAVES, g.RULES) for ts in table.values() for t in ts]
        names = {name for t in templates for name in re.findall(r"<(\w+)>", t)}
        self.assertEqual(names - set(g.RULES), set())
        self.assertEqual(set(g.LEAVES) - set(g.RULES), set())

    def test_no_name_is_left_in_a_program(self):
        for seed in range(50):
            self.assertNotRegex(g.generate(seed), r"<\w+>")

    def test_a_seed_names_one_program(self):
        self.assertEqual(g.generate(7), g.generate(7))
        self.assertNotEqual(g.generate(7), g.generate(8))

    def test_both_forms_occur(self):
        local = ["\nvar i int" not in g.generate(seed) for seed in range(20)]
        self.assertIn(True, local)
        self.assertIn(False, local)


class SlicesGrammar(unittest.TestCase):
    PROGRAMS = [g.GRAMMARS["slices"](seed) for seed in range(50)]

    def test_a_seed_names_one_program(self):
        self.assertEqual(g.GRAMMARS["slices"](7), self.PROGRAMS[7])
        self.assertEqual(len(set(self.PROGRAMS)), len(self.PROGRAMS))

    def test_each_program_is_complete(self):
        for source in self.PROGRAMS:
            self.assertEqual(source.count("{"), source.count("}"))
            self.assertEqual(source.count("\nfunc f"), g.go_compare_slices.FUNCTIONS + 2)

    def test_each_part_of_an_element_occurs(self):
        # The prelude contains some of the parts too.
        prelude = g.go_compare_slices.PRELUDE
        text = "".join(source.removeprefix(prelude) for source in self.PROGRAMS)
        for element in (g.go_compare_slices.TEXT, g.go_compare_slices.ITEM):
            for part in element.fresh + element.calls:
                self.assertIn(part, text)
            for borrowed in element.borrowed:
                self.assertRegex(text, rf"append\(\w, {borrowed}\)")
                self.assertRegex(text, rf"\[\]{re.escape(element.type)}\{{{borrowed}[,}}]")
            self.assertRegex(text, rf"\b{element.show}\([xy]\)")


GO_PANIC = "panic: runtime error: index out of range [2] with length 3\n"
GOO_PANIC = "bounds check failed at x.goo:5: index 2 >= length 3\npanic: bounds check failed\n"


class Verdict(unittest.TestCase):
    def test_same(self):
        self.assertEqual(g.verdict(g.Run(0, b"a", ""), g.Run(0, b"a", "note")), "same")
        self.assertEqual(g.verdict(g.Run(2, b"a", GO_PANIC), g.Run(2, b"a", GOO_PANIC)), "same")

    def test_different(self):
        for name, go, goo in [
            ("other output", (0, b"a", ""), (0, b"b", "")),
            ("output is cut", (0, b"ab", ""), (0, b"a", "")),
            ("output is longer", (0, b"a", ""), (0, b"ab", "")),
            ("no last newline", (0, b"a\n", ""), (0, b"a", "")),
            ("carriage return", (0, b"a\n", ""), (0, b"a\r\n", "")),
            ("output before a panic", (2, b"a", GO_PANIC), (2, b"ab", GOO_PANIC)),
            ("panic in Goo only", (0, b"a", ""), (2, b"a", GOO_PANIC)),
            ("panic in Go only", (2, b"a", GO_PANIC), (0, b"a", "")),
            ("another index", (2, b"a", GO_PANIC), (2, b"a", GOO_PANIC.replace("x 2", "x 12"))),
            ("another length", (2, b"a", GO_PANIC), (2, b"a", GOO_PANIC.replace("h 3", "h 31"))),
            ("another panic", (2, b"a", GO_PANIC), (2, b"a", "panic: deadlock\n")),
            ("panic that the tool does not know", (2, b"a", "panic: x\n"), (2, b"a", "panic: x\n")),
            ("crash", (0, b"a", ""), (-11, b"a", "")),
            ("crash where Go has a panic", (2, b"a", GO_PANIC), (-11, b"a", GOO_PANIC)),
            ("Goo is too slow", (0, b"a", ""), (None, b"", "")),
            ("both are too slow", (None, b"", ""), (None, b"", "")),
        ]:
            with self.subTest(name):
                self.assertNotEqual(g.verdict(g.Run(*go), g.Run(*goo)), "same")


class Compare(unittest.TestCase):
    """compare() with a replaced run(), so that each step can fail."""

    def compare(self, **changed):
        good = g.Run(0, b"a", "")
        steps = {"go_build": good, "go": good, "goo_build": good, "goo": good, "valgrind": good}
        steps.update(changed)

        def fake(command, env=None):
            del env
            program = os.path.basename(command[0])
            return steps[{"go": "go_build", "program.go.bin": "go", "goo": "goo_build",
                          "program.goo.bin": "goo", "valgrind": "valgrind"}[program]]
        with unittest.mock.patch.object(g, "run", fake):
            return g.compare("package main", valgrind=True)[0]

    def test_same(self):
        self.assertEqual(self.compare(), "same")

    def test_each_step_can_fail(self):
        for step in ("go_build", "go", "goo_build", "goo", "valgrind"):
            for status in (1, 99, -11, None):
                with self.subTest(step=step, status=status):
                    self.assertNotEqual(self.compare(**{step: g.Run(status, b"a", "")}), "same")


class Search(unittest.TestCase):
    """search() with a replaced compare(): seed 11 differs, and seed 12 takes too long."""

    def search(self, *arguments):
        verdicts = {g.generate(11): "output", g.generate(12): "timeout",
                    g.GRAMMARS["slices"](11): "output"}
        output = io.StringIO()
        with unittest.mock.patch.object(g, "compare",
                                        lambda source, *_: (verdicts.get(source, "same"), None)), \
             unittest.mock.patch.object(sys, "argv", ["go_compare.py", "search", *arguments]), \
             unittest.mock.patch.object(sys, "stdout", output):
            return g.main(), output.getvalue()

    def test_no_difference(self):
        status, output = self.search("--first=0", "--count=5")
        self.assertEqual(status, 0)
        self.assertIn("state: 5 of 5 programs from seed 0 do the same", output)

    def test_a_difference_and_a_timeout_are_red_and_keep_their_programs(self):
        with tempfile.TemporaryDirectory() as folder:
            out = os.path.join(folder, "new")
            status, output = self.search("--first=10", "--count=5", f"--out={out}")
            self.assertEqual(status, 1)
            self.assertIn("state seed 11: output", output)
            self.assertIn("state seed 12: timeout", output)
            self.assertIn("state: 3 of 5 programs from seed 10 do the same", output)
            self.assertEqual(sorted(os.listdir(out)), ["state_11.goo", "state_12.goo"])
            with open(os.path.join(out, "state_12.goo"), encoding="utf-8") as file:
                self.assertEqual(file.read(), g.generate(12))

    def test_the_other_grammar(self):
        with tempfile.TemporaryDirectory() as folder:
            status, output = self.search("--grammar=slices", "--first=11", "--count=2",
                                         f"--out={folder}")
            self.assertEqual(status, 1)
            self.assertIn("slices seed 11: output", output)
            self.assertEqual(os.listdir(folder), ["slices_11.goo"])


class RunCommand(unittest.TestCase):
    def test_any_bytes(self):
        code = r"import sys; sys.stdout.buffer.write(b'\xff\r\n'); sys.stderr.buffer.write(b'\xff')"
        done = g.run([sys.executable, "-I", "-c", code])
        self.assertEqual((done.status, done.stdout), (0, b"\xff\r\n"))


if __name__ == "__main__":
    unittest.main()
