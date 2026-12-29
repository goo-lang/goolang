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
            self.assertNotRegex(g.program("state", seed), r"<\w+>")

    def test_a_seed_names_one_program(self):
        self.assertEqual(g.program("state", 7), g.program("state", 7))
        self.assertNotEqual(g.program("state", 7), g.program("state", 8))

    def test_both_forms_occur(self):
        local = ["\nvar i int" not in g.program("state", seed) for seed in range(20)]
        self.assertIn(True, local)
        self.assertIn(False, local)


class SlicesGrammar(unittest.TestCase):
    PROGRAMS = [g.program("slices", seed) for seed in range(50)]

    def test_a_seed_names_one_program(self):
        self.assertEqual(g.program("slices", 7), self.PROGRAMS[7])
        self.assertEqual(len(set(self.PROGRAMS)), len(self.PROGRAMS))

    def test_each_program_is_complete(self):
        for source in self.PROGRAMS:
            self.assertEqual(source.count("{"), source.count("}"))
            functions = source.count("\nfunc f") - 2
            self.assertIn(functions, range(1, g.go_compare_slices.FUNCTIONS + 1))
            self.assertIn(f"\tf{functions - 1}(s, p, one)\n", source)
            self.assertNotIn(f"\tf{functions}(s, p, one)\n", source)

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


class TwoFaultsInATuple(unittest.TestCase):
    """The programs have the statement in line 3."""
    TUPLE = "package main\n\ns[i].f, xs[2] = a, xs[f(1, 2)]\n"
    GO = "panic: runtime error: index out of range [2] with length 3\n\n" \
         "goroutine 1 [running]:\nmain.main()\n\t/tmp/program.go:3 +0x1d\n"
    GOO = "bounds check failed at /tmp/program.goo:3: index 7 >= length 9\n"

    def verdict(self, source=TUPLE, go=GO, goo=GOO, output=b"a"):
        return g.verdict(g.Run(2, b"a", go), g.Run(2, output, goo), source)

    def test_either_fault_is_accepted(self):
        for target in ("s[i].f", "(*p).f", "m[f(1, 2)]", 'm["="]'):
            source = self.TUPLE.replace("s[i].f", target)
            self.assertEqual(self.verdict(source=source), "same", target)

    def test_another_statement_is_strict(self):
        for statement in ("s[i].f = xs[f(1, 2)]", "f(xs[1], xs[2])", "a, b := xs[1], xs[2]",
                          "xs[f(1, 2)] = 3", "xs[1] += xs[2]", 'g(a, "x, y = 1")'):
            source = self.TUPLE.replace("s[i].f, xs[2] = a, xs[f(1, 2)]", statement)
            self.assertNotEqual(self.verdict(source=source), "same", statement)

    def test_the_rest_must_agree(self):
        self.assertNotEqual(self.verdict(output=b"b"), "same")
        self.assertNotEqual(self.verdict(goo=self.GOO.replace("goo:3", "goo:4")), "same")
        self.assertNotEqual(self.verdict(go=self.GO.replace("go:3", "go:1")), "same")
        self.assertNotEqual(self.verdict(goo="panic: nil pointer\n"), "same")
        self.assertNotEqual(self.verdict(go="panic: x\n"), "same")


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

    def test_each_refusal_has_its_own_kind(self):
        place = "# command-line-arguments\n/tmp/a/program.go:5:2:"
        refusals = [
            {"go_build": g.Run(1, b"", f"{place} undefined: y\n")},
            {"go_build": g.Run(1, b"", f"{place} declared and not used: x\n")},
            {"goo_build": g.Run(1, b"", "/tmp/a/program.goo:5:2: error: No x\n")},
            {"goo_build": g.Run(1, b"", "")},
            {"goo_build": g.Run(-11, b"", "")},
            {"goo_build": g.Run(-6, b"", "")},
        ]
        kinds = {g.kind_of(self.compare(**refusal)) for refusal in refusals}
        self.assertEqual(len(kinds), len(refusals))


class Search(unittest.TestCase):
    """search() with a replaced compare(): seed 11 differs, and seed 12 takes too long."""

    def search(self, *arguments):
        verdicts = {g.program("state", 11): "output", g.program("state", 12): "timeout",
                    g.program("slices", 11): "output"}
        return self.search_with(lambda source, *_: (verdicts.get(source, "same"), None),
                                *arguments)

    def search_with(self, compare, *arguments):
        output = io.StringIO()
        with unittest.mock.patch.object(g, "compare", compare), \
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
            self.assertEqual(sorted(os.listdir(out)), ["state_11.goo", "state_11.small.goo",
                                                       "state_12.goo", "state_12.small.goo"])
            with open(os.path.join(out, "state_12.goo"), encoding="utf-8") as file:
                self.assertEqual(file.read(), g.program("state", 12))

    def test_the_other_grammar(self):
        with tempfile.TemporaryDirectory() as folder:
            status, output = self.search("--grammar=slices", "--first=11", "--count=2",
                                         f"--out={folder}")
            self.assertEqual(status, 1)
            self.assertIn("slices seed 11: output", output)
            self.assertEqual(sorted(os.listdir(folder)), ["slices_11.goo", "slices_11.small.goo"])


    def test_the_first_programs_that_differ_become_smaller(self):
        def compare(source, *_):
            return "output" if "= append(x, keptText)" in source else "same", None
        with tempfile.TemporaryDirectory() as folder:
            status, output = self.search_with(compare, "--grammar=slices", "--first=0",
                                              "--count=60", f"--out={folder}")
            self.assertEqual(status, 1)
            files = sorted(os.listdir(folder))
            whole = [name for name in files if not name.endswith(".small.goo")]
            small = [name for name in files if name.endswith(".small.goo")]
            self.assertGreater(len(whole), g.SHRINK_PROGRAMS)
            self.assertEqual(len(small), g.SHRINK_PROGRAMS)
            for name in small:
                self.assertIn(os.path.join(folder, name), output)
                with open(os.path.join(folder, name), encoding="utf-8") as file:
                    source = file.read()
                self.assertEqual(compare(source)[0], "output")
                self.assertEqual(source.count("append("), 1)

    def test_the_programs_are_stored_before_they_become_smaller(self):
        # A job in the CI can reach its time limit while it makes them smaller.
        with tempfile.TemporaryDirectory() as folder:
            stop = unittest.mock.Mock(side_effect=KeyboardInterrupt)
            with unittest.mock.patch.object(g.go_compare_shrink, "shrink", stop), \
                 self.assertRaises(KeyboardInterrupt):
                self.search("--first=10", "--count=5", f"--out={folder}")
            self.assertEqual(sorted(os.listdir(folder)), ["state_11.goo", "state_12.goo"])

    def test_a_smaller_program_must_differ_in_the_same_way(self):
        def compare(source, *_):
            if "keptItem)" in source:
                return "exit status -11, with Go 0", None
            return "output" if "keptText)" in source else "same", None
        with tempfile.TemporaryDirectory() as folder:
            self.search_with(compare, "--grammar=slices", "--first=0", "--count=30",
                             f"--out={folder}")
            pairs = 0
            for name in os.listdir(folder):
                if name.endswith(".small.goo"):
                    pairs += 1
                    texts = []
                    for file_name in (name, name.replace(".small", "")):
                        with open(os.path.join(folder, file_name), encoding="utf-8") as file:
                            texts.append(file.read())
                    self.assertEqual(compare(texts[0]), compare(texts[1]))
            self.assertGreater(pairs, 0)


class Kind(unittest.TestCase):
    def test_places_and_numbers_do_not_count(self):
        for one, other in [
            ("Goo refuses it: /tmp/go_compare.a1/program.goo:18:7: error: No x\n   18 | x",
             "Goo refuses it: /tmp/go_compare.b2/program.goo:9:12: error: No x\n    9 | x"),
            ("panic, and Go has: index 2 >= length 3", "panic, and Go has: index 0 >= length 0"),
        ]:
            self.assertEqual(g.kind_of(one), g.kind_of(other))

    def test_another_result_is_another_kind(self):
        kinds = ["output", "timeout", "exit status -11, with Go 0", "exit status 2, with Go 0",
                 "with valgrind: exit status 99, with Go 0", "with valgrind: output",
                 "panic, and Go has: index 2 >= length 3",
                 "Goo refuses it: /tmp/go_compare.a1/program.goo:18:7: error: No x",
                 "Goo refuses it: /tmp/go_compare.a1/program.goo:18:7: error: No y"]
        self.assertEqual(len({g.kind_of(result) for result in kinds}), len(kinds))


class RunCommand(unittest.TestCase):
    def test_any_bytes(self):
        code = r"import sys; sys.stdout.buffer.write(b'\xff\r\n'); sys.stderr.buffer.write(b'\xff')"
        done = g.run([sys.executable, "-I", "-c", code])
        self.assertEqual((done.status, done.stdout), (0, b"\xff\r\n"))


if __name__ == "__main__":
    unittest.main()
