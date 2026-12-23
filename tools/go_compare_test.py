#!/usr/bin/env python3
"""Unit test of tools/go_compare.py. It needs neither Go nor bin/goo."""
import importlib.util
import os
import re
import sys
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


class RunCommand(unittest.TestCase):
    def test_any_bytes(self):
        code = r"import sys; sys.stdout.buffer.write(b'\xff\r\n'); sys.stderr.buffer.write(b'\xff')"
        done = g.run([sys.executable, "-I", "-c", code])
        self.assertEqual((done.status, done.stdout), (0, b"\xff\r\n"))


if __name__ == "__main__":
    unittest.main()
