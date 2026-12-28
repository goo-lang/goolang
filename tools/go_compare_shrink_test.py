#!/usr/bin/env python3
"""Unit test of tools/go_compare_shrink.py. It needs neither Go nor bin/goo."""
import importlib.util
import os
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
# By path, for the reason given in gen_probe_targets_test.py.
_spec = importlib.util.spec_from_file_location("go_compare", os.path.join(HERE, "go_compare.py"))
g = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(g)
s = g.go_compare_shrink


def words(draws):
    """A small grammar: 1 to 9 words, and each one has 0 to 3 marks."""
    return " ".join(draws.choice(["a", "b", "c"]) + "".join("!" for _ in draws.repeat(0, 3, 0.3))
                    for _ in draws.repeat(1, 9, 0.05))


class Draws(unittest.TestCase):
    def test_the_same_numbers_give_the_same_program(self):
        for name, grammar in g.GRAMMARS.items():
            for seed in range(20):
                with self.subTest(grammar=name, seed=seed):
                    first = s.Draws(seed)
                    source = grammar(first)
                    second = s.Draws.of(first.values)
                    self.assertEqual(grammar(second), source)
                    self.assertEqual(second.values, first.values)

    def test_after_its_numbers_it_gives_zeros(self):
        draws = s.Draws.of([0.5])
        self.assertEqual([draws.random(), draws.random(), draws.randint(3, 9), draws.choice("ab")],
                         [0.5, 0.0, 3, "a"])

    def test_zeros_give_a_complete_small_program(self):
        for name, grammar in g.GRAMMARS.items():
            with self.subTest(grammar=name):
                smallest = grammar(s.Draws.of([]))
                self.assertEqual(smallest.count("{"), smallest.count("}"))
                self.assertTrue(all(len(smallest) <= len(grammar(s.Draws(seed)))
                                    for seed in range(20)))

    def test_repeat_keeps_its_limits(self):
        lengths = [len(list(s.Draws(seed).repeat(2, 5, 0.3))) for seed in range(200)]
        self.assertEqual(set(lengths), {2, 3, 4, 5})

    def test_without_its_span_exactly_one_part_is_gone(self):
        for seed in range(50):
            draws = s.Draws(seed)
            text = words(draws).split(" ")
            whole = [span for span in draws.spans if not any(
                a <= span[0] and span[1] <= b and (a, b) != span for a, b in draws.spans)]
            self.assertEqual(len(whole), len(text))
            for index, (start, end) in enumerate(whole if len(whole) > 1 else []):
                with self.subTest(seed=seed, index=index):
                    less = s.Draws.of(draws.values[:start] + draws.values[end:])
                    self.assertEqual(words(less).split(" "), text[:index] + text[index + 1:])


class Shrink(unittest.TestCase):
    def test_it_finds_the_smallest_program(self):
        found = 0
        for seed in range(60):
            if "c!" in words(s.Draws(seed)):
                found += 1
                self.assertEqual(s.shrink(words, seed, lambda text: "c!" in text, 60), "c!")
        self.assertGreater(found, 10)

    def test_each_result_still_differs(self):
        # Not monotone: a part of a program that differs can be the same.
        def differs(text):
            return text.count("b") % 2 == 1 and len(text) > 4
        for seed in range(60):
            if differs(words(s.Draws(seed))):
                self.assertTrue(differs(s.shrink(words, seed, differs, 60)))

    def test_it_runs_no_program_twice(self):
        seen = []
        s.shrink(words, 3, lambda text: seen.append(text) or len(seen) % 3 == 0, 60)
        self.assertEqual(len(seen), len(set(seen)))
        self.assertGreater(len(seen), 3)

    def test_it_takes_no_program_that_needs_more_numbers(self):
        def grammar(draws):
            return "short" if draws.random() else "long" + draws.choice("ab")
        self.assertEqual(s.shrink(grammar, 0, lambda _: True, 60), "short")

    def test_it_stops_at_the_time_limit(self):
        seen = []
        self.assertEqual(s.shrink(words, 3, seen.append, 0), words(s.Draws(3)))
        self.assertEqual(seen, [])

    def test_the_first_grammar(self):
        def differs(source):
            return "two()" in source.partition("func main()")[2]
        grammar = g.GRAMMARS["state"]
        seeds = [n for n in range(100) if differs(grammar(s.Draws(n)))][:5]
        self.assertEqual(len(seeds), 5)
        for seed in seeds:
            with self.subTest(seed=seed):
                small = s.shrink(grammar, seed, differs, 60)
                self.assertTrue(differs(small))
                self.assertEqual(small.count("\nshow()\n"), 1)
                self.assertIn("\nvar i int = 1\n", small)  # the shorter form

    def test_the_grammar_of_slices(self):
        def differs(source):
            return "= append(x, keptText)" in source
        grammar = g.GRAMMARS["slices"]
        seed = next(n for n in range(100) if differs(grammar(s.Draws(n))))
        small = s.shrink(grammar, seed, differs, 60)
        self.assertTrue(differs(small))
        self.assertEqual(small.count("append("), 1)
        self.assertEqual(small.count("\nfunc f0("), 1)
        self.assertNotIn("\nfunc f1(", small)


if __name__ == "__main__":
    unittest.main()
