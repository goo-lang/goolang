#!/usr/bin/env python3
"""Random programs that must print the same with Goo and with Go.

    python3 tools/go_compare.py search [--grammar NAME] [--first SEED] [--count N]
                                       [--goo-flag=-O2] [--valgrind] [--jobs N] [--out DIR]
    python3 tools/go_compare.py add [--grammar NAME] SEED...
    python3 tools/go_compare.py releases [--goo-flag=-O2] [--sim-seed N] PROGRAM

There are two grammars:

    state   A program changes its variables in calls, and it uses these calls inside
            assignments and prints. So the output shows the order in which the
            operands were read. Goo follows the Go compiler where the Go specification
            leaves this open. The tables are in this file.
    slices  A program fills slices with elements that other names own too. So it finds
            memory that the compiler frees too early (go_compare_slices.py).

The regression test is a set of stored programs, examples/random_NNN.goo. They
are ordinary golden fixtures, so the gates of examples/ compile and run them, and
those gates need no Go: the expected output, which Go printed, is stored too.

`search` looks for new defects. It makes COUNT programs, runs each one with Go and
with bin/goo, and names the seeds that differ. It keeps their sources in DIR. A
program that takes too long differs too. For the first programs that differ, it also
keeps a smaller program that differs in the same way (go_compare_shrink.py).

`add` stores the program of a seed. Do this for a seed that found a defect, after the
repair. `add` refuses a program that still differs at -O0 or at -O2. nightly.yml runs
`search` with new seeds each night.

`releases` takes a program that fails, for example one that `search` stored, and names the
release of a heap object that causes the failure (go_compare_releases.py). It needs valgrind
and no Go.

A seed gives the same program only while the tables of its grammar stay the same. That is
why the set holds programs and not seeds.
"""
import argparse
import collections
import concurrent.futures
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import go_compare_releases  # noqa: E402  pylint: disable=wrong-import-position
import go_compare_shrink  # noqa: E402  pylint: disable=wrong-import-position
import go_compare_slices  # noqa: E402  pylint: disable=wrong-import-position

REPO = os.path.dirname(HERE)
TIMEOUT_S = 60
# A defect can make many programs differ, and each candidate needs two compilers.
SHRINK_PROGRAMS = 3
SHRINK_S = 120

PRELUDE = """package main

import (
	"fmt"
	"os"
)

type inner struct{ v int }

type node struct {
	f    int
	in   inner
	xs   []int
	ar   [3]int
	next *node
	s    string
}

// bag has a field that takes any value.
type bag struct {
	a any
	n int
}

func (n node) get(v int) int { return n.f*2 + v }

func (n *node) bump(v int) int {
	n.f += v
	return n.f
}

func (n *node) self(v int) *node {
	n.f += v
	return n
}

var out = os.Stdout
var trace int
var ch = make(chan int, 1)

// note shows when an operand runs.
func note(v int) int {
	trace = trace*31 + v
	fmt.Println("note", v)
	return v
}

func twice(v int) int { return v * 2 }

func pick(v int) func(int) int {
	if note(v)%2 == 0 {
		return twice
	}
	return note
}

func sum(a int, b int, c int) int { return a*7 + b*3 + c }

func many(vs ...int) int {
	t := 0
	for _, v := range vs {
		t = t*3 + v
	}
	return t
}

func text(a any, v int) string { return fmt.Sprintf("%v;%d", a, v) }

// at gives an index in 0..n-1.
func at(v int, n int) int {
	if v < 0 {
		v = -v
	}
	if n == 0 {
		return 0
	}
	return v % n
}
"""

# The state that the calls change: name, type, first value.
VARIABLES = [
    ("i", "int", "1"),
    ("j", "int", "2"),
    ("k", "int", "4"),
    ("ok", "bool", "true"),
    ("t", "string", '"c"'),
    ("xs", "[]int", "[]int{10, 11}"),
    ("xss", "[][]int", "[][]int{[]int{5}}"),
    ("ar", "[3]int", "[3]int{1, 2, 3}"),
    ("n", "node", 'node{f: 9, xs: []int{3}, s: "d"}'),
    ("p", "*node", "&node{f: 7}"),
    ("s", "[]node", '[]node{node{f: 1, xs: []int{1}, next: &node{f: 2}, s: "a"}, '
                    'node{f: 3, xs: []int{2}, next: &node{f: 4}, s: "b"}}'),
    ("ps", "[]*node", "[]*node{&node{f: 1}, &node{f: 2}}"),
    ("m", "map[string]int", 'map[string]int{"a": 1}'),
    ("fs", "[]func(int) int", "[]func(int) int{twice, note}"),
    ("q", "*int", "&k"),
]

# What a call can do to the state before it returns.
CHANGES = [
    "i = i + 1",
    "j = j - 1",
    "ok = !ok",
    't = "w"',
    "*q = *q + 2",
    "xs = append(xs, len(xs))",
    "xs = []int{xs[0], 9}",
    "xss = [][]int{[]int{xss[0][0] + 1}}",
    "ar[1] = ar[1] + 1",
    "n.f = n.f + 4",
    'n = node{f: n.f + 1, xs: []int{4, 5}, s: "y"}',
    "p = &node{f: p.f + 1}",
    "s[0].f = s[0].f + 2",
    "s[0].xs = []int{s[0].xs[0] + 1}",
    "s = []node{s[0]}",
    's = append(s, node{f: 5, xs: []int{6}, next: &node{f: 8}, s: "z"})',
    "ps = append(ps, &node{f: 3})",
    'm["a"] = m["a"] + 1',
    'm = map[string]int{"a": m["a"] + 3}',
]

# Functions that change the state: name, signature, result.
CALLS = [
    ("g0", "() int", "note(10)"),
    ("g1", "() int", "note(21)"),
    ("g2", "() int", "note(32)"),
    ("g3", "() int", "note(43)"),
    ("word", "(v int) string", 'fmt.Sprint("h", note(v))'),
    ("two", "() (int, int)", "note(51), note(52)"),
    ("node_at", "() *node", "p"),
]

SHOW = """	fmt.Println("i", i, j, k, ok, t, xs, xss, ar, *q, m["a"], m["b"], len(m), trace)
	fmt.Println("n", n.f, n.xs, n.ar, n.s, "p", p.f)
	for x := range s {
		fmt.Println("s", x, s[x].f, s[x].in, s[x].xs, s[x].ar, s[x].next.f, s[x].s)
	}
	for x := range ps {
		fmt.Println("ps", ps[x].f)
	}
"""

# The grammar. `<name>` in a template is replaced by a template of that name. An
# entry that occurs more often is chosen more often. When the depth is used up, a
# name that has an entry in LEAVES takes one of those.
LEAVES = {
    "int": ["i", "j", "3", "8", "p.f", "n.f", "len(xs)", "len(s)", "len(t)", "xs[0]",
            "s[0].f", "*q", 'm["a"]', "ar[1]"],
    "string": ["t", "n.s", '"k"', "s[0].s"],
    "bool": ["ok", "!ok", "i == 1", "p.f > 3", 't == "c"', "xs[0] != 10", "len(xs) < 3"],
}
RULES = {
    "int": [
        "<call>", "<call>", "<call>", "<place>", "<place>",
        "(<int> + <int>)", "(<int> - <int>)", "(<int> * 3)", "(-<int>)", "note(<int>)",
        "min(<int>, <int>)", "int(int32(<int>))", "len(<string>)", "len(append(xs, <int>))",
        "len(xs[at(<int>, len(xs)):])", "(node{f: <int>, in: inner{v: <int>}}).f",
        "<node>.get(<int>)", "p.bump(<int>)", "node_at().self(<int>).bump(<int>)",
        "p.self(<int>).self(<int>).f", "pick(<int>)(<int>)", "fs[at(<int>, 2)](<int>)",
        "sum(<int>, <int>, <int>)", "sum(<call>, <int>, <call>)", "many(<int>, <int>)",
    ],
    "call": ["g0()", "g1()", "g2()", "g3()"],
    "node": ["n", "s[at(<int>, len(s))]", "node_at()"],
    "string": [
        "(<string> + <string>)", "word(<int>)", "word(<int>)", "s[at(<int>, len(s))].s",
        "text(<arg>, <int>)",
    ],
    "bool": [
        "(<int> == <int>)", "(<int> < <int>)", "(<string> == <string>)", "(p != nil)",
        "(<bool> && <bool>)", "(<bool> || <bool>)", "(!(<bool>))",
    ],
    "place": [
        "i", "j", "*q", "p.f", "(*p).f", "n.f", "n.xs[0]", "n.ar[at(<int>, 3)]",
        "xs[at(<int>, len(xs))]", "xs[at(<int>, len(xs))]", "ar[at(<int>, 3)]", "xss[0][0]",
        "s[at(<int>, len(s))].f", "s[at(<int>, len(s))].in.v", "s[at(<int>, len(s))].xs[0]",
        "s[at(<int>, len(s))].ar[at(<int>, 3)]", "s[at(<int>, len(s))].next.f",
        "ps[at(<int>, len(ps))].f", 'm["a"]', "m[<string>]",
    ],
    "string_place": ["t", "n.s", "s[at(<int>, len(s))].s"],
    "arg": [
        "<int>", "<int>", "<int>", "<int>", "<call>", "<call>", "<string>", "<bool>", "<bool>",
        "xs", "ar", "inner{v: <int>}", "[]int{<int>, <int>}", "[3]int{<int>, <int>, <int>}",
        "float64(<int>)", "xs[at(<int>, len(xs)):]", "xs[at(<int>, len(xs)+1)]",
        "s[at(<int>, len(s))].in", "fmt.Sprint(<int>, <bool>, <call>)",
        'fmt.Sprintf("%d-%v", <int>, <call>)',
    ],
    "args": ["<arg>, <arg>", "<arg>, <arg>, <arg>", "<arg>, <arg>, <arg>, <arg>"],
    "statement": [
        "<place> = <int>", "<place> = <int>", "<place> = <int>",
        "<place> += <int>", "<place> -= <int>",
        "<string_place> = <string>", "<string_place> += <string>",
        "xs = append(xs, <int>)", "s[at(<int>, len(s))].xs = append(s[0].xs, <int>)",
        "s = append(s, node{f: <int>, xs: []int{<int>}, next: &node{f: <int>}, s: <string>})",
        "<place>, <string_place> = <int>, <string>", "<place>, <place> = two()",
        "<place>, <place>, <place> = <int>, <int>, <int>",
        "fmt.Println(<args>)", "fmt.Println(<args>)", "fmt.Println(<args>)",
        'fmt.Print(<args>, "\\n")', 'fmt.Printf("%v %v %v\\n", <arg>, <arg>, <arg>)',
        "fmt.Println(fmt.Sprintln(<args>))", 'fmt.Println(fmt.Errorf("%v %v", <arg>, <arg>))',
        "fmt.Fprintln(out, <args>)",
        # A read and a call in a statement that is not an assignment (#686).
        "if v := <int>; v != 0 {\nfmt.Println(v)\n}",
        "if v, w := <int>, <int>; v != w {\nfmt.Println(v, w)\n}",
        "if <bool> {\nnote(1)\n} else {\nnote(2)\n}",
        "for x := 0; x < 2 && <bool>; x++ {\nnote(x)\n}",
        "switch <int> {\ncase <place>, <call>:\nnote(3)\ndefault:\nnote(4)\n}",
        "fmt.Println(func() int { return <int> }())",
        "if v, w := func() (int, string) { return <int>, <string> }(); v != 0 {\nfmt.Println(w)\n}",
        "ch <- <int>\nfmt.Println(<-ch + <int>)",
        "func() {\ndefer note(<int>)\nnote(<int>)\n}()",
        # A value that goes into an interface, or a map key, before a call.
        "if b := (bag{<arg>, <int>}); b.n != 0 {\nfmt.Println(b.a)\n}",
        "if l := []any{<arg>, <int>, <arg>}; len(l) > 0 {\nfmt.Println(l[0], l[1], l[2])\n}",
        "for x, y := range map[bool]int{<bool>: <int>} {\nfmt.Println(x, y)\n}",
        "for x, y := range map[inner]int{inner{v: <int>}: <int>} {\nfmt.Println(x.v, y)\n}",
        "for x, y := range map[any]int{<int>: <int>} {\nfmt.Println(x, y)\n}",
    ],
}


def expand(rng, name, depth):
    """One random text for `name`. Only a name with an entry in LEAVES uses up depth."""
    templates = LEAVES[name] if (depth <= 0 and name in LEAVES) else RULES[name]
    left = depth - 1 if name in LEAVES else depth
    return re.sub(r"<(\w+)>", lambda m: expand(rng, m[1], left), rng.choice(templates))


def generate(rng):
    """The Go source of one program. In half of the programs the state is global. In the
    other half it is local, and the functions are closures over it."""
    local = rng.random() >= 0.5
    state = "".join(f"{name} := {value}\n" if local else f"var {name} {kind} = {value}\n"
                    for name, kind, value in VARIABLES)
    functions = []
    for name, signature, result in CALLS:
        changes = "".join(f"{rng.choice(CHANGES)}\n" for _ in rng.repeat(1, 4, 0.25))
        functions.append((name, signature, f"{changes}return {result}\n"))
    functions.append(("show", "()", SHOW))
    functions = "".join(
        (f"{name} := func{signature}" if local else f"func {name}{signature}")
        + f" {{\n{body}}}\n\n"
        for name, signature, body in functions)
    depth = rng.randint(1, 3)
    statements = "".join(f"{expand(rng, 'statement', depth)}\nshow()\n"
                         for _ in rng.repeat(1, 8, 0.1))
    if not local:
        return f"{PRELUDE}\n{state}\n{functions}func main() {{\n{statements}}}\n"
    # Go refuses a local that nothing uses.
    used = "".join(f"_ = {name}\n" for name, _, _ in CALLS + VARIABLES)
    return f"{PRELUDE}\nfunc main() {{\n{state}\n{functions}{used}{statements}}}\n"


GRAMMARS = {"state": generate, "slices": go_compare_slices.generate}


def program(grammar, seed):
    """The Go source of the program for `seed`."""
    return GRAMMARS[grammar](go_compare_shrink.Draws(seed))


Run = collections.namedtuple("Run", "status stdout stderr")


def run(command, env=None):
    """Runs a command. A command that takes too long gets the status None. The output
    stays in bytes, because a defect can print anything."""
    try:
        done = subprocess.run(command, capture_output=True, timeout=TIMEOUT_S, env=env,
                              check=False)
        return Run(done.returncode, done.stdout, done.stderr.decode(errors="replace"))
    except subprocess.TimeoutExpired:
        return Run(None, b"", f"more than {TIMEOUT_S} s: {command[0]}")


def panic_text(go):
    """What Goo must say about the panic of the run with Go, or None for a panic that
    the grammar did not make until now."""
    index = re.search(r"index out of range \[(\d+)\] with length (\d+)", go.stderr)
    return f"index {index[1]} >= length {index[2]}" if index else None


def is_tuple_assignment(statement):
    """True for `a, b[i] = x, y`, but not for `a, b := x, y`."""
    statement = " " + re.sub(r'"(\\.|[^"\\])*"', '""', statement) + " "
    depth, targets = 0, 1
    for before, char, after in zip(statement, statement[1:], statement[2:]):
        depth += (char in "([{") - (char in ")]}")
        if depth == 0 and char == ",":
            targets += 1
        if depth == 0 and char == "=":
            return targets > 1 and before == after == " "
    return False


def stop_in_one_tuple(source, go, goo):
    """True when both runs stop at a bad index in one tuple assignment. The statement can
    have more than one bad index. Which one Go names depends on its escape analysis, so
    Goo does not follow it (docs/reference/language-features.md)."""
    lines = [re.search(pattern, text) for pattern, text in (
        (r"\.go:(\d+)", go.stderr), (r"\.goo:(\d+): index \d+ >= length", goo.stderr))]
    if panic_text(go) is None or None in lines or lines[0][1] != lines[1][1]:
        return False
    return is_tuple_assignment(source.splitlines()[int(lines[0][1]) - 1])


def verdict(go, goo, source=""):
    """"same", or how the run of the Goo program differs from the run with Go. A panic
    is a result too: the output before it and its cause must be the same."""
    if go.status is None or goo.status is None:
        return "timeout"
    if go.status != goo.status:
        return f"exit status {goo.status}, with Go {go.status}"
    if go.stdout != goo.stdout:
        return "output"
    if go.status == 0 or stop_in_one_tuple(source, go, goo):
        return "same"
    text = panic_text(go)
    if text is None:
        return f"panic_text does not know this panic of Go: {go.stderr[:200]}"
    same = any(line.endswith(text) for line in goo.stderr.splitlines())
    return "same" if same else f"panic, and Go has: {text}"


def compare(source, goo_flags=(), valgrind=False):
    """Compiles and runs a program with Go and with Goo. Returns the verdict and the
    run with Go."""
    with tempfile.TemporaryDirectory(prefix="go_compare.") as folder:
        base = os.path.join(folder, "program")
        for suffix in (".go", ".goo"):
            with open(base + suffix, "w", encoding="utf-8") as file:
                file.write(source)
        build = run(["go", "build", "-o", base + ".go.bin", base + ".go"])
        if build.status != 0:
            text = build.stderr.removeprefix("# command-line-arguments\n").strip()[:300]
            return f"Go refuses it, so the grammar is wrong: {text}", None
        go = run([base + ".go.bin"])
        build = run([os.path.join(REPO, "bin/goo"), *goo_flags, "-o", base + ".goo.bin",
                     base + ".goo"], env=dict(os.environ, GOOROOT=REPO))
        if build.status != 0:
            # A crash of the compiler has no text, but its status names the signal.
            return f"Goo refuses it, status {build.status}: {build.stderr.strip()[:300]}", go
        result = verdict(go, run([base + ".goo.bin"]), source)
        if result == "same" and valgrind:
            # The status 99 is never the status of the run with Go.
            result = verdict(go, run(["valgrind", "-q", "--error-exitcode=99",
                                      base + ".goo.bin"]), source)
            result = result if result == "same" else f"with valgrind: {result}"
        return result, go


def kind_of(result):
    """What a smaller program must have in common: the verdict without its places and
    numbers."""
    return re.sub(r"\S*/program\.go\w*:\d+:\d+|index \d+ >= length \d+", "",
                  result).splitlines()[0]


def search(options):
    """Compares many programs. Returns 1 when one of them differs."""
    seeds = range(options.first, options.first + options.count)

    def result_of(source):
        return compare(source, options.goo_flag, options.valgrind)[0]

    def smaller(item):
        seed, result = item
        return go_compare_shrink.shrink(
            GRAMMARS[options.grammar], seed,
            lambda source: kind_of(result_of(source)) == kind_of(result), SHRINK_S)

    def store(name, source):
        path = os.path.join(folder, f"{options.grammar}_{name}.goo")
        with open(path, "w", encoding="utf-8") as file:
            file.write(source)
        print(f"    {path}: {len(source.splitlines())} lines")

    with concurrent.futures.ThreadPoolExecutor(options.jobs) as pool:
        results = pool.map(lambda seed: result_of(program(options.grammar, seed)), seeds)
        different = [item for item in zip(seeds, results) if item[1] != "same"]
        if different:
            folder = options.out or tempfile.mkdtemp(prefix="go_compare.")
            os.makedirs(folder, exist_ok=True)
        for seed, result in different:
            print(f"{options.grammar} seed {seed}: {result}")
            store(seed, program(options.grammar, seed))
        first = different[:SHRINK_PROGRAMS]
        for (seed, _), source in zip(first, pool.map(smaller, first)):
            store(f"{seed}.small", source)
    same = len(seeds) - len(different)
    print(f"{options.grammar}: {same} of {len(seeds)} programs from seed {options.first} "
          "do the same with Goo and with Go")
    return 1 if different else 0


def add(options):
    """Stores programs as fixtures in examples/."""
    # The first stored programs came from `state`, and their names do not hold it.
    kind = "" if options.grammar == "state" else f"{options.grammar}_"
    for seed in options.seed:
        header = (f"// Made by tools/go_compare.py, {kind}seed {seed}. Do not edit. The expected "
                  "output is\n// the output of Go.\n")
        source = subprocess.run(["gofmt"], input=header + program(options.grammar, seed),
                                capture_output=True, text=True, check=True).stdout
        base = os.path.join(REPO, "examples", f"random_{kind}{seed:03}")
        if os.path.exists(base + ".goo"):
            with open(base + ".goo", encoding="utf-8") as file:
                if file.read() != source:
                    print(f"seed {seed}: not stored: {base}.goo is another program")
                    return 1
        for flags in ((), ("-O2",)):
            result, go = compare(source, flags)
            if result != "same":
                print(f"seed {seed}: not stored: {' '.join(flags)} {result}")
                return 1
        files = {".goo": source.encode(), ".expected.txt": go.stdout}
        if go.status != 0:
            files[".exit"] = f"{go.status}\n".encode()
            files[".stderr.txt"] = f"{panic_text(go)}\n".encode()
        for suffix, content in files.items():
            with open(base + suffix, "wb") as file:
                file.write(content)
        print(f"stored {base}.goo")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n", maxsplit=1)[0])
    commands = parser.add_subparsers(required=True)
    command = commands.add_parser("search", help="look for programs that differ")
    command.add_argument("--grammar", choices=GRAMMARS, default="state")
    command.add_argument("--first", type=int, default=random.randrange(10**6), help="first seed")
    command.add_argument("--count", type=int, default=100)
    command.add_argument("--jobs", type=int, default=4)
    command.add_argument("--goo-flag", action="append", default=[], help="for example -O2")
    command.add_argument("--valgrind", action="store_true")
    command.add_argument("--out", help="folder for the programs that differ")
    command.set_defaults(run=search)
    command = commands.add_parser("add", help="store programs as fixtures")
    command.add_argument("--grammar", choices=GRAMMARS, default="state")
    command.add_argument("seed", type=int, nargs="+")
    command.set_defaults(run=add)
    command = commands.add_parser("releases", help="name the release that makes a program fail",
                                  epilog="exit status: 0 a release was found, 1 no answer, "
                                         "3 the program does not fail")
    command.add_argument("--goo", help="the compiler (default: bin/goo)")
    command.add_argument("--goo-flag", action="append", default=[], help="for example -O2")
    command.add_argument("--sim-seed", type=int,
                         help="run in the simulator, for a program with goroutines")
    command.add_argument("program", help="a .goo file or the directory of a package")
    command.set_defaults(run=lambda options: go_compare_releases.releases(options, REPO))
    options = parser.parse_args()
    return options.run(options)


if __name__ == "__main__":
    sys.exit(main())
