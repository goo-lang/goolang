"""Makes a random program that differs smaller, for tools/go_compare.py.

It does not edit the text of the program. It removes some of the random numbers that
made the program, or replaces them with zero, and it calls the grammar again. So each
candidate is a program of the grammar, and Go accepts it.

Zero is the simplest choice: the first entry of a table, and the end of a repeat().
The idea is from Hypothesis, and from std.tape of github.com/anomalyco/blood.
"""
import random
import time


class Draws(random.Random):
    """Random numbers for one program. It keeps each number in `values`."""

    def __init__(self, seed=0):
        super().__init__(seed)
        self.given = None
        self.values = []
        self.spans = []  # the start and the end in `values` of each part of a repeat()

    @classmethod
    def of(cls, values):
        """Gives `values`, and then zeros."""
        draws = cls()
        draws.given = values
        return draws

    def random(self):
        """The base class makes each other kind of number from this one."""
        if self.given is None:
            value = super().random()
        else:
            value = self.given[len(self.values)] if len(self.values) < len(self.given) else 0.0
        self.values.append(value)
        return value

    def repeat(self, least, most, stop):
        """Counts the parts of a program, from `least` to `most` of them. After `least`
        parts it ends with the probability `stop` before each part. Each part owns one
        number for this decision, so a program without the numbers of a part is the same
        program without that part."""
        for index in range(most + 1):
            start = len(self.values)
            ends = self.random() < stop
            if index == most or (index >= least and ends):
                self.values[start] = 0.0  # also the end when an earlier part is gone
                return
            yield index
            self.spans.append((start, len(self.values)))


def shrink(grammar, seed, differs, seconds):
    """The smallest program that it finds in the time limit and for which `differs` is
    true. It starts from the program of `seed`, which must differ."""
    end = time.monotonic() + seconds
    best = Draws(seed)
    source = grammar(best)
    tried = {source}

    def attempt(values):
        nonlocal best, source
        draws = Draws.of(values)
        candidate = grammar(draws)
        if (len(draws.values), draws.values) >= (len(best.values), best.values):
            return False
        if candidate != source:
            if candidate in tried or time.monotonic() >= end:
                return False
            tried.add(candidate)
            if not differs(candidate):
                return False
        best, source = draws, candidate
        return True

    def without_a_part():
        return any(attempt(best.values[:start] + best.values[stop:])
                   for start, stop in sorted(best.spans, key=lambda span: span[0] - span[1]))

    def with_a_zero():
        return any(attempt(best.values[:index] + [0.0] + best.values[index + 1:])
                   for index, value in enumerate(best.values) if value)

    while without_a_part() or with_a_zero():
        pass
    return source
