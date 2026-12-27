"""Random programs about who owns the elements of a slice, for tools/go_compare.py.

Each function fills local slices with two kinds of elements. A fresh element has no
other owner. A borrowed one also belongs to a parameter, a global or another local.
The compiler decides from the source if the function may free the elements when it
returns. If it frees a borrowed one, the caller prints freed memory.

#698 was such a defect. The grammar in go_compare.py did not find it in 400 programs,
because it has no slice of strings or of pointers.
"""
import collections
import random

FUNCTIONS = 8  # in one program

PRELUDE = """package main

import (
	"fmt"
	"strings"
)

type item struct{ n int }

var keptText string
var keptItem *item

func globalTexts() []string          { return []string{keptText} }
func textsOf(s string) []string      { return []string{s} }
func freshTexts(s string) []string   { return []string{strings.ToUpper(s), s + "g"} }
func globalItems() []*item           { return []*item{keptItem} }
func itemsOf(p *item) []*item        { return []*item{p} }
func freshItems(n int) []*item       { return []*item{&item{n: n}} }

func texts(xs []string) string { return strings.Join(xs, ",") }

func items(xs []*item) int {
	total := 0
	for _, x := range xs {
		total = total*3 + x.n
	}
	return total
}

// churn uses freed memory again, so that a wrong free changes the output.
func churn() int {
	total := 0
	for i := 0; i < 8; i++ {
		text := fmt.Sprint("ch", i)
		p := &item{n: 50 + i}
		total += len(text) + p.n
	}
	return total
}

"""

# What a function can do with elements of one type.
Element = collections.namedtuple("Element", "type fresh borrowed calls show own own_value")
TEXT = Element(
    type="string",
    fresh=['s + "a"', 'fmt.Sprint("n", n)', 'strings.Repeat("r", n+1)'],
    borrowed=["s", "keptText", "own"],
    calls=["globalTexts()", "textsOf(s)", "freshTexts(s)", 'strings.Split(s, "-")'],
    show="texts",
    own='s + "own"',
    own_value="own",
)
ITEM = Element(
    type="*item",
    fresh=["&item{n: n}", "new(item)"],
    borrowed=["p", "keptItem", "own"],
    calls=["globalItems()", "itemsOf(p)", "freshItems(n)"],
    show="items",
    own="&item{n: 77}",
    own_value="own.n",
)


class Function:
    """Writes the body of one function."""

    def __init__(self, rng):
        self.rng = rng
        self.element = TEXT if rng.random() < 0.6 else ITEM
        self.lines = []

    def write(self, depth, text):
        self.lines.append("\t" * depth + text)

    def one(self, fresh):
        """One element. It is fresh with the probability `fresh`."""
        kind = self.element.fresh if self.rng.random() < fresh else self.element.borrowed
        return self.rng.choice(kind)

    def slice(self):
        """A whole slice."""
        choice = self.rng.random()
        if choice < 0.4:
            return f"[]{self.element.type}{{}}"
        if choice < 0.7:
            elements = ", ".join(self.one(0.75) for _ in range(self.rng.randint(1, 2)))
            return f"[]{self.element.type}{{{elements}}}"
        return self.rng.choice(self.element.calls)

    def declare(self, depth, name):
        if self.rng.random() < 0.3:
            self.write(depth, f"var {name} []{self.element.type}")
        else:
            self.write(depth, f"{name} := {self.slice()}")

    def block(self, depth, names):
        """An inner block. In half of them, a new slice hides an outer one or adds one."""
        self.write(depth, self.rng.choice(["for i := 0; i < 2; i++ {", "if n > 1 {", "{"]))
        if self.rng.random() < 0.5:
            inner = self.rng.choice(["x", "z"])
            self.declare(depth + 1, inner)
            self.statements(depth + 1, [inner] + [name for name in names if name != inner][:1])
            self.write(depth + 1, f"n += len({inner})")
        else:
            self.statements(depth + 1, names)
        self.write(depth, "}")

    def statements(self, depth, names):
        for _ in range(self.rng.randint(2, 5)):
            name = self.rng.choice(names)
            choice = self.rng.random()
            if choice < 0.5:
                self.write(depth, f"{name} = append({name}, {self.one(0.9)})")
            elif choice < 0.75:
                value = "nil" if self.rng.random() < 0.1 else self.slice()
                self.write(depth, f"{name} = {value}")
            elif choice < 0.8 and len(names) > 1:
                self.write(depth, f"{names[0]}, {names[1]} = {self.slice()}, {self.slice()}")
            elif depth < 3:
                self.block(depth, names)

    def source(self, index):
        names = ["x", "y"][:self.rng.randint(1, 2)]
        self.write(1, f"own := {self.element.own}")
        for name in names:
            self.declare(1, name)
        self.statements(1, names)
        self.write(1, "churn()")
        # A slice that goes to a call is freed less often, so few functions show the
        # elements.
        show = self.element.show if self.rng.random() < 0.2 else "len"
        values = ", ".join(f"{show}({name})" for name in names)
        self.write(1, f"fmt.Println(n, {values}, {self.element.own_value})")
        body = "\n".join(self.lines)
        return f"func f{index}(s string, p *item, n int) {{\n{body}\n}}\n\n"


def generate(seed):
    """The Go source of the program for `seed`."""
    rng = random.Random(seed)
    functions = "".join(Function(rng).source(index) for index in range(FUNCTIONS))
    calls = "".join(
        f"\tf{index}(s, p, one)\n"
        f"\tfmt.Println({index}, keptText, keptItem.n, s, p.n, churn())\n"
        for index in range(FUNCTIONS))
    return (f"{PRELUDE}{functions}func main() {{\n"
            "\tone := 1\n"
            '\tkeptText = fmt.Sprint("ke-pt", one)\n'
            "\tkeptItem = &item{n: 7}\n"
            '\ts := fmt.Sprint("ar-g", one)\n'
            "\tp := &item{n: 8}\n"
            f"{calls}}}\n")
