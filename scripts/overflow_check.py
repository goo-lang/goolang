# overflow_check.py - the body of scripts/overflow_check_probe.sh, which holds
# the usage. Python, because the expected values must be exact integers.
import concurrent.futures
import glob
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

SELF = "overflow-check-probe"
JOBS = 6
OVERFLOW = 16
RUN_LIMIT_S = 30

# name -> (width, signed, name in the report). The report uses the name that each
# message of the compiler uses: `int` is the type int64, `byte` is uint8, and so
# on. This is a rule for names and not a conversion. A changed name is red here.
TYPES = {
    "int": (64, True, "int64"),
    "int8": (8, True, "int8"),
    "int16": (16, True, "int16"),
    "int32": (32, True, "int32"),
    "int64": (64, True, "int64"),
    "uint": (64, False, "uint64"),
    "uint8": (8, False, "uint8"),
    "uint16": (16, False, "uint16"),
    "uint32": (32, False, "uint32"),
    "uint64": (64, False, "uint64"),
    "byte": (8, False, "uint8"),
    "rune": (32, True, "int32"),
}


class ToolFailure(Exception):
    pass


def limits(tname):
    width, signed, _ = TYPES[tname]
    if signed:
        return -(1 << (width - 1)), (1 << (width - 1)) - 1
    return 0, (1 << width) - 1


def exact(a, op, b):
    return a + b if op == "+" else a - b if op == "-" else a * b


def wrap(value, tname):
    lo, hi = limits(tname)
    return (value - lo) % (hi - lo + 1) + lo


class Case:
    """One run of one program. `trap` is None when the run must pass."""

    def __init__(self, name):
        self.name = name
        self.trap = None  # (line, column, left, op, right, type names)


class Program:
    """Goo source (also valid Go) and the cases that its argument selects."""

    def __init__(self, stem):
        self.stem = stem
        self.file = stem + ".goo"
        self.decls = []
        self.body = []
        self.cases = []

    def source_and_cases(self):
        head = ["package main", "", "import (", '\t"fmt"', '\t"os"', ")", ""]
        lines = list(head)
        for text in self.decls:
            lines += text.split("\n") + [""]
        lines += ["func main() {", "\twhich := os.Args[1]"]
        cases = []
        for name, stmts, mark in self.body:
            lines.append('\tif which == "all" || which == "%s" {' % name)
            lines.append('\t\tfmt.Println("case %s")' % name)
            case = Case(name)
            first = len(lines) + 1
            lines += ["\t\t" + s for s in stmts]
            if mark is not None and isinstance(mark[0], int):
                index, expr, left, op, right, tnames = mark
                column = len("\t\t") + stmts[index].index(expr) + 1
                case.trap = (first + index, column, left, op, right, tnames)
            lines.append("\t}")
            cases.append(case)
        lines.append("}")
        # A trap inside a declaration has its mark as ("@text", ...).
        for case, (_, _, mark) in zip(cases, self.body):
            if mark is not None and isinstance(mark[0], str):
                key, expr, left, op, right, tnames = mark
                hits = [i for i, t in enumerate(lines) if t.endswith("// @" + key[1:])]
                if len(hits) != 1:
                    raise ToolFailure("%s: marker %s is on %d lines" % (self.file, key, len(hits)))
                case.trap = (hits[0] + 1, lines[hits[0]].index(expr) + 1, left, op, right, tnames)
        return "\n".join(lines) + "\n", cases

    def add(self, name, stmts, mark=None):
        """`mark` is (statement index or "@marker", expression text, left, op,
        right, type names). The column is where the expression starts, as for
        each other diagnostic of an expression in this compiler."""
        self.body.append((name, stmts, mark))


def limit_rows(tname):
    """(label, left, op, right, must it trap) for one type."""
    width, signed, _ = TYPES[tname]
    lo, hi = limits(tname)
    half = 1 << (width - 2)
    if signed:
        rows = [
            ("add_hi_pass", hi - 1, "+", 1), ("add_hi_trap", hi, "+", 1),
            ("add_lo_pass", lo + 1, "+", -1), ("add_lo_trap", lo, "+", -1),
            ("sub_hi_pass", hi - 1, "-", -1), ("sub_hi_trap", hi, "-", -1),
            ("sub_lo_pass", lo + 1, "-", 1), ("sub_lo_trap", lo, "-", 1),
            ("mul_hi_pass", hi, "*", 1), ("mul_hi_trap", half, "*", 2),
            ("mul_lo_pass", -half, "*", 2), ("mul_lo_trap", -half - 1, "*", 2),
            ("mul_neg_pass", hi, "*", -1), ("mul_neg_trap", lo, "*", -1),
            ("mul_neg2_trap", -1, "*", lo),
        ]
    else:
        rows = [
            ("add_hi_pass", hi - 1, "+", 1), ("add_hi_trap", hi, "+", 1),
            ("sub_lo_pass", 1, "-", 1), ("sub_lo_trap", 0, "-", 1),
            ("sub_far_trap", 5, "-", 6),
            ("mul_hi_pass", hi // 3, "*", 3), ("mul_hi_trap", 1 << (width - 1), "*", 2),
        ]
    out = []
    for label, a, op, b in rows:
        trap = not lo <= exact(a, op, b) <= hi
        if trap != label.endswith("trap") or not (lo <= a <= hi and lo <= b <= hi):
            raise ToolFailure("bad row %s %s: %d %s %d" % (tname, label, a, op, b))
        out.append((label, a, op, b, trap))
    return out


def limits_program(tname):
    lo, hi = limits(tname)
    names = TYPES[tname][2]
    p = Program("limit_" + tname)
    for label, a, op, b, trap in limit_rows(tname):
        for form in ("bin", "assign"):
            decl = ["var a %s = %d" % (tname, a), "var b %s = %d" % (tname, b)]
            if form == "bin":
                stmts = decl + ["c := a %s b" % op, "fmt.Println(c)"]
                mark = (2, "a %s b" % op, a, op, b, names)
            else:
                stmts = decl + ["a %s= b" % op, "fmt.Println(a, b)"]
                mark = (2, "a %s= b" % op, a, op, b, names)
            p.add("%s_%s" % (form, label), stmts, mark if trap else None)
    steps = [("inc_pass", hi - 1, "++", "+"), ("inc_trap", hi, "++", "+"),
             ("dec_pass", lo + 1, "--", "-"), ("dec_trap", lo, "--", "-")]
    for label, a, sym, op in steps:
        stmts = ["var a %s = %d" % (tname, a), "a%s" % sym, "fmt.Println(a)"]
        p.add(label, stmts, (1, "a" + sym, a, op, 1, names) if label.endswith("trap") else None)
    return p


M32 = (1 << 31) - 1
L32 = -(1 << 31)


def forms_program():
    p = Program("forms")
    p.decls += [
        "type box struct {\n\tf int32\n}",
        "var total int32",
        "func (b box) plus(v int32) int32 {\n\treturn b.f + v // @method\n}",
        "func (b *box) bump() {\n\tb.f++ // @pmethod\n}",
        "func inGeneric[T any](x T, a int32, b int32) T {\n\tc := a + b // @generic\n\tfmt.Println(c)\n\treturn x\n}",
        "func inGeneric8[T any](x T, a int8, b int8) T {\n\ta *= b // @generic8\n\tfmt.Println(a)\n\treturn x\n}",
        "func show(a int32, b int32) {\n\tfmt.Println(a - b) // @deferred\n}",
        "func deferCall(a int32, b int32) {\n\tdefer show(a, b)\n\tfmt.Println(\"body\")\n}",
        "func deferLit(a int32, b int32) {\n\tdefer func() {\n\t\tfmt.Println(a * b) // @deferlit\n\t}()\n\tfmt.Println(\"body\")\n}",
    ]
    T = "int32"

    def pair(name, a, b, stmts_of, mark_of):
        """stmts_of(a, b) gives the statements. `b` is (pass value, trap value)
        and mark_of(a, b) the mark of the trap."""
        p.add(name + "_pass", stmts_of(a, b[0]))
        p.add(name + "_trap", stmts_of(a, b[1]), mark_of(a, b[1]))

    def v(name, value):
        return "var %s int32 = %d" % (name, value)

    near = M32 - 1
    pair("map_add", near, (1, 2), lambda a, b: ['m := map[string]int32{"k": %d}' % a, v("b", b), 'm["k"] += b', 'fmt.Println(m["k"])'],
         lambda a, b: (2, 'm["k"] += b', a, "+", b, T))
    p.add("map_inc_pass", ['m := map[string]int32{"k": %d}' % near, 'm["k"]++', 'fmt.Println(m["k"])'])
    p.add("map_inc_trap", ['m := map[string]int32{"k": %d}' % M32, 'm["k"]++', 'fmt.Println(m["k"])'],
          (1, 'm["k"]++', M32, "+", 1, T))
    pair("map_read", near, (1, 2), lambda a, b: ['m := map[string]int32{"k": %d}' % a, v("b", b), 'fmt.Println(m["k"] + b)'],
         lambda a, b: (2, 'm["k"] + b', a, "+", b, T))
    pair("field", near, (1, 2), lambda a, b: ["s := box{f: %d}" % a, v("b", b), "s.f += b", "fmt.Println(s.f)"],
         lambda a, b: (2, "s.f += b", a, "+", b, T))
    p.add("field_dec_pass", ["s := box{f: %d}" % (L32 + 1), "s.f--", "fmt.Println(s.f)"])
    p.add("field_dec_trap", ["s := box{f: %d}" % L32, "s.f--", "fmt.Println(s.f)"], (1, "s.f--", L32, "-", 1, T))
    pair("slice", L32 + 1, (1, 2), lambda a, b: ["s := []int32{0, %d}" % a, v("b", b), "s[1] -= b", "fmt.Println(s[1])"],
         lambda a, b: (2, "s[1] -= b", a, "-", b, T))
    p.add("slice_inc_pass", ["s := []int32{%d}" % near, "s[0]++", "fmt.Println(s[0])"])
    p.add("slice_inc_trap", ["s := []int32{%d}" % M32, "s[0]++", "fmt.Println(s[0])"], (1, "s[0]++", M32, "+", 1, T))
    pair("pointer", 1 << 29, (3, 4), lambda a, b: [v("x", a), "q := &x", v("b", b), "*q *= b", "fmt.Println(x)"],
         lambda a, b: (3, "*q *= b", a, "*", b, T))
    # (*q)++ and not *q++: the parser of bin/goo refuses the second form.
    p.add("pointer_inc_pass", [v("x", near), "q := &x", "(*q)++", "fmt.Println(x)"])
    p.add("pointer_inc_trap", [v("x", M32), "q := &x", "(*q)++", "fmt.Println(x)"], (2, "(*q)++", M32, "+", 1, T))
    for name, expr, ok, bad, op, const_left in (
            ("const_add_right", "x + 100", M32 - 100, M32 - 99, "+", None),
            ("const_add_left", "100 + x", M32 - 100, M32 - 99, "+", 100),
            ("const_sub_right", "x - 100", L32 + 100, L32 + 99, "-", None),
            ("const_sub_left", "-100 - x", M32 - 99, M32 - 98, "-", -100),
            ("const_mul_right", "x * 2", M32 // 2, M32 // 2 + 1, "*", None),
            ("const_mul_left", "2 * x", M32 // 2, M32 // 2 + 1, "*", 2)):
        for x, trap in ((ok, False), (bad, True)):
            left, right = (x, 100 if op != "*" else 2) if const_left is None else (const_left, x)
            if (not L32 <= exact(left, op, right) <= M32) != trap:
                raise ToolFailure("bad row %s %d" % (name, x))
            p.add("%s_%s" % (name, "trap" if trap else "pass"), [v("x", x), "c := " + expr, "fmt.Println(c)"],
                  (1, expr, left, op, right, T) if trap else None)
    # An untyped constant beside a narrow unsigned operand is not an overflow.
    p.add("const_narrow_pass", ["var x uint8 = 255", "x = x - 255", "x = 255 - x", "fmt.Println(x)"])
    p.add("const_narrow_trap", ["var x uint8 = 1", "c := 255 + x", "fmt.Println(c)"], (1, "255 + x", 255, "+", 1, "uint8"))
    pair("method", near, (1, 2), lambda a, b: ["s := box{f: %d}" % a, "fmt.Println(s.plus(%d))" % b],
         lambda a, b: ("@method", "b.f + v", a, "+", b, T))
    p.add("pmethod_pass", ["s := box{f: %d}" % near, "s.bump()", "fmt.Println(s.f)"])
    p.add("pmethod_trap", ["s := box{f: %d}" % M32, "s.bump()", "fmt.Println(s.f)"], ("@pmethod", "b.f++", M32, "+", 1, T))
    pair("generic", near, (1, 2), lambda a, b: ['fmt.Println(inGeneric("s", int32(%d), int32(%d)))' % (a, b)],
         lambda a, b: ("@generic", "a + b", a, "+", b, T))
    pair("generic_int8", 63, (2, 3), lambda a, b: ["fmt.Println(inGeneric8(true, int8(%d), int8(%d)))" % (a, b)],
         lambda a, b: ("@generic8", "a *= b", a, "*", b, "int8"))
    pair("closure", near, (1, 2), lambda a, b: [v("x", a), "f := func(y int32) int32 {", "\treturn x + y", "}", "fmt.Println(f(%d))" % b],
         lambda a, b: (2, "x + y", a, "+", b, T))
    pair("goroutine", near, (1, 2), lambda a, b: [v("x", a), v("b", b), "done := make(chan int32)", "go func() {", "\tdone <- x + b", "}()", "fmt.Println(<-done)"],
         lambda a, b: (4, "x + b", a, "+", b, T))
    pair("defer_call", L32 + 1, (1, 2), lambda a, b: ["deferCall(%d, %d)" % (a, b)],
         lambda a, b: ("@deferred", "a - b", a, "-", b, T))
    pair("defer_lit", 1 << 29, (3, 4), lambda a, b: ["deferLit(%d, %d)" % (a, b)],
         lambda a, b: ("@deferlit", "a * b", a, "*", b, T))
    pair("package_add", near, (1, 2), lambda a, b: ["total = %d" % a, v("b", b), "total += b", "fmt.Println(total)"],
         lambda a, b: (2, "total += b", a, "+", b, T))
    p.add("package_inc_pass", ["total = %d" % near, "total++", "fmt.Println(total)"])
    p.add("package_inc_trap", ["total = %d" % M32, "total++", "fmt.Println(total)"], (1, "total++", M32, "+", 1, T))
    pair("two_lines", near, (1, 2), lambda a, b: [v("a", a), v("b", b), "c := a +", "\tb", "fmt.Println(c)"],
         lambda a, b: (2, "a +", a, "+", b, T))
    return p


def first_overflow(data, start, steps, tname):
    """Runs a hash in exact integers. steps(h, c) lists (op, right) in the
    order of the source. Returns the wrapped result and the first overflow."""
    h, first = start, None
    lo, hi = limits(tname)
    for c in data:
        for op, right in steps(h, c):
            r = exact(h, op, right)
            if first is None and not lo <= r <= hi:
                first = (h, op, right)
            h = wrap(r, tname)
    return h, first


HASH_TEXT = "the quick brown fox jumps over the lazy dog"


def wraps_program():
    p = Program("wraps")
    data = HASH_TEXT.encode()
    fnv, fnv_first = first_overflow(data, 2166136261, lambda h, c: [("+", c), ("*", 16777619)], "uint32")
    poly, poly_first = first_overflow(data, 7, lambda h, c: [("*", 31), ("+", c)], "int32")
    if fnv_first is None or poly_first is None:
        raise ToolFailure("a hash never overflows")

    def fnv_func(name, mark, comment):
        return ("%sfunc %s(s string) uint32 {\n\tvar h uint32 = 2166136261\n\tfor i := 0; i < len(s); i++ {\n"
                "\t\th += uint32(s[i])%s\n\t\th *= 16777619%s\n\t}\n\treturn h\n}") % (comment, name, mark[0], mark[1])

    def poly_func(name, mark, comment):
        return ("%sfunc %s(s string) int32 {\n\tvar h int32 = 7\n\tfor i := 0; i < len(s); i++ {\n"
                "\t\th = h*31 + int32(s[i])%s\n\t}\n\treturn h\n}") % (comment, name, mark)

    fnv_key = "@fnvadd" if fnv_first[1] == "+" else "@fnvmul"
    poly_key = "@poly"
    p.decls += [
        fnv_func("fnvMarked", ("", ""), "// A hash wraps on purpose.\n//goo:wraps\n"),
        fnv_func("fnvPlain", (" // @fnvadd", " // @fnvmul"), ""),
        poly_func("polyMarked", "", "//goo:wraps\n"),
        poly_func("polyPlain", " // @poly", ""),
        "type box struct {\n\tf int32\n}",
        "//goo:wraps\nfunc (b box) marked(v int32) int32 {\n\treturn b.f + v\n}",
        "func (b box) plain(v int32) int32 {\n\treturn b.f + v // @method\n}",
        "//goo:wraps\nfunc genMarked[T any](x T, a int32, b int32) int32 {\n\treturn a * b\n}",
        "func genPlain[T any](x T, a int32, b int32) int32 {\n\treturn a * b // @generic\n}",
        "//goo:wraps\nfunc litMarked(a int32, b int32) int32 {\n\tf := func() int32 {\n\t\tg := func() int32 {\n\t\t\treturn a - b\n\t\t}\n\t\treturn g()\n\t}\n\treturn f()\n}",
        "func litPlain(a int32, b int32) int32 {\n\tf := func() int32 {\n\t\treturn a - b // @lit\n\t}\n\treturn f()\n}",
        "//goo:wraps\nfunc stepsMarked(a int32) int32 {\n\ta++\n\ta--\n\ta--\n\ta += 2147483647\n\ta -= -2147483647\n\ta *= 3\n\treturn a\n}",
        "func callee(a int32) int32 {\n\treturn a + 1 // @callee\n}",
        "//goo:wraps\nfunc caller(a int32) int32 {\n\treturn callee(a + 1)\n}",
    ]
    names = TYPES["uint32"][2]

    def call(name, expr, mark=None):
        p.add(name, ["fmt.Println(%s)" % expr], mark)

    q = '"%s"' % HASH_TEXT
    call("fnv_marked_pass", "fnvMarked(%s)" % q)
    call("fnv_plain_trap", "fnvPlain(%s)" % q, (fnv_key, "h %s=" % fnv_first[1], fnv_first[0], fnv_first[1], fnv_first[2], names))
    call("poly_marked_pass", "polyMarked(%s)" % q)
    # h*31 + c is two operations: the report is of the one that overflows.
    call("poly_plain_trap", "polyPlain(%s)" % q, (poly_key, "h*31", poly_first[0], poly_first[1], poly_first[2], "int32"))
    call("method_marked_pass", "box{f: %d}.marked(1)" % M32)
    call("method_plain_trap", "box{f: %d}.plain(1)" % M32, ("@method", "b.f + v", M32, "+", 1, "int32"))
    call("generic_marked_pass", "genMarked(true, int32(%d), int32(2))" % (1 << 30))
    call("generic_plain_trap", "genPlain(true, int32(%d), int32(2))" % (1 << 30), ("@generic", "a * b", 1 << 30, "*", 2, "int32"))
    call("literal_marked_pass", "litMarked(%d, 1)" % L32)
    call("literal_plain_trap", "litPlain(%d, 1)" % L32, ("@lit", "a - b", L32, "-", 1, "int32"))
    call("steps_marked_pass", "stepsMarked(%d)" % M32)
    # The comment is of one function, not of the calls that it makes.
    call("callee_trap", "caller(%d)" % (M32 - 1), ("@callee", "a + 1", M32, "+", 1, "int32"))
    return p, {"fnv_marked_pass": fnv, "poly_marked_pass": poly}


def replay_program():
    p = Program("replayed")
    for name, a in (("replay_pass", M32 - 1), ("replay_trap", M32)):
        p.add(name, ["var a int32 = %d" % a, "a++", "fmt.Println(a)"],
              (1, "a++", a, "+", 1, "int32") if name.endswith("trap") else None)
    return p


TEST_SOURCE = """package ovf

import "testing"

func TestOverflow(t *testing.T) {
\tvar a int32 = 2147483647
\ta++
\tif a == 0 {
\t\tt.Fatal("unreachable")
\t}
}
"""
TEST_LINE = r"overflow: (?:\S*/)?ovf_test\.goo:7:2: 2147483647 \+ 1 does not fit int32"


# ---- the seams of the option with the rest of the compiler and the simulator ----

SEAM_DEP = """package ovfdep

func Grow(a int32) int32 {
\treturn a + 1
}

//goo:wraps
func Mix(a uint32) uint32 {
\treturn a*16777619 + 7
}
"""


class Seam:
    """One program that `goo run --sim --check=overflow` runs. `at` is the file
    and the text at which it must stop, or None."""

    def __init__(self, name, source, status=0, verdict="pass", stdout="", at=None, line=""):
        self.name = name
        self.source = source
        self.status = status
        self.verdict = verdict
        self.stdout = stdout
        self.line = None
        if at is not None:
            path, text = at
            rows = (SEAM_DEP if path == "ovfdep.goo" else source).split("\n")
            row = [i for i, t in enumerate(rows) if text in t]
            if len(row) != 1:
                raise ToolFailure("seam %s: %r is in %d lines" % (name, text, len(row)))
            self.line = "%s:%d:%d: %s" % (path, row[0] + 1, rows[row[0]].index(text) + 1, line)


def seams():
    def main(body, head="", imports=""):
        return "package main\n\n%s%sfunc main() {\n%s}\n" % (imports, head, body)

    ran = '\tprintln("main ran")\n'
    dep = 'import "ovfdep"\n\n'
    fmt = 'import "fmt"\n\n'
    max_plus_1 = "2147483647 + 1 does not fit int32"
    stop = dict(status=OVERFLOW, verdict="overflow")
    lines = "".join("line %d\n" % i for i in range(3000))
    return [
        # A named type has its own name, not the name of its basic type.
        Seam("named", main("\tvar m meters = 2147483647\n\tm++\n", "type meters int32\n\n"),
             at=("named.goo", "m++"), line="2147483647 + 1 does not fit meters", **stop),
        # An initialiser runs before main, and the verdict must not get lost there.
        Seam("init_direct", main(ran, "var top int32 = 2147483647\nvar bad int32 = top + 1\n\n"),
             at=("init_direct.goo", "top + 1"), line=max_plus_1, **stop),
        Seam("init_call", main(ran, "func grow(a int32) int32 {\n\treturn a + 1\n}\n\nvar bad int32 = grow(2147483647)\n\n"),
             at=("init_call.goo", "a + 1"), line=max_plus_1, **stop),
        Seam("init_import", main(ran, "var bad int32 = ovfdep.Grow(2147483647)\n\n", dep),
             at=("ovfdep.goo", "a + 1"), line=max_plus_1, **stop),
        # The comment has its effect in an imported package too.
        Seam("import_marked", main("\tprintln(ovfdep.Mix(4294967295))\n", "", dep),
             stdout="%d\n" % ((4294967295 * 16777619 + 7) % (1 << 32))),
        # Typed constants. Go refuses these programs. This compiler folds the
        # operation, so only the check can show the lost bits.
        Seam("const_named", main("\tx := a + a\n\tprintln(x)\n", "const a int8 = 100\n\n"),
             at=("const_named.goo", "a + a"), line="100 + 100 does not fit int8", **stop),
        Seam("const_conversion", main("\tx := uint8(200) + uint8(100)\n\tprintln(x)\n"),
             at=("const_conversion.goo", "uint8(200) +"), line="200 + 100 does not fit uint8", **stop),
        Seam("const_below_zero", main("\tx := z - 1\n\tprintln(x)\n", "const z uint64 = 0\n\n"),
             at=("const_below_zero.goo", "z - 1"), line="0 - 1 does not fit uint64", **stop),
        Seam("const_int64", main("\tx := m - 2\n\tprintln(x)\n", "const m int64 = -9223372036854775807\n\n"),
             at=("const_int64.goo", "m - 2"), line="-9223372036854775807 - 2 does not fit int64", **stop),
        Seam("const_lowest", main("\tx := lo - 1\n\tprintln(x)\n", "const lo int8 = -128\n\n"),
             at=("const_lowest.goo", "lo - 1"), line="-128 - 1 does not fit int8", **stop),
        Seam("const_product", main("\tx := b * b\n\tprintln(x)\n", "const b int32 = 2000000000\n\n"),
             at=("const_product.goo", "b * b"), line="2000000000 * 2000000000 does not fit int32", **stop),
        # The report comes when the program gets to the operation, as for a variable.
        Seam("const_not_reached", main("\tif len(os.Args) > 5 {\n\t\tprintln(a + a)\n\t}\n",
                                       "const a int8 = 100\n\n", 'import "os"\n\n')),
        Seam("const_marked", main("\tfmt.Println(mix())\n",
                                  "const a uint8 = 200\n\n//goo:wraps\nfunc mix() uint8 {\n\treturn a + a\n}\n\n", fmt),
             stdout="144\n"),
        # At each limit, and where the language needs a constant.
        Seam("const_fits", main("\tvar n [hi - 120]int\n\tswitch int8(len(n)) {\n\tcase lo + 127 + 8:\n\t\tfmt.Println(\"seven\")\n\t}\n"
                                "\tfmt.Println(hi+0, hi-127, lo+0, lo*1, top-0, top*1, hi-1+1)\n",
                                "const hi int8 = 127\nconst lo int8 = -128\nconst top uint64 = 18446744073709551615\n\n", fmt),
             stdout="seven\n127 0 -128 -128 18446744073709551615 18446744073709551615 127\n"),
        Seam("const_case", main("\tvar x int8 = 5\n\tswitch x {\n\tcase a + a:\n\t\tprintln(1)\n\t}\n", "const a int8 = 100\n\n"),
             at=("const_case.goo", "a + a"), line="100 + 100 does not fit int8", **stop),
        Seam("const_package", main(ran, "const a int8 = 100\n\nvar bad = a + a\n\n"),
             at=("const_package.goo", "a + a"), line="100 + 100 does not fit int8", **stop),
        # os.Exit(16) has the status of the verdict. The trace tells them apart.
        Seam("exit16", main("\tos.Exit(16)\n", "", 'import "os"\n\n'), status=OVERFLOW, verdict="exit"),
        # The output before the stop must be complete, also a line without its end.
        Seam("buffered", main('\tfor i := 0; i < 3000; i++ {\n\t\tfmt.Println("line", i)\n\t}\n'
                              '\tfmt.Print("no end")\n\tvar a int32 = 2147483647\n\ta++\n', "", fmt),
             stdout=lines + "no end", at=("buffered.goo", "a++"), line=max_plus_1, **stop),
    ]


DRAW_SEEDS = 20
DRAW_START = 2147480000
# Three goroutines draw and add under one mutex, so the order of the draws comes
# from the schedule, and the sum overflows after about 18 draws.
DRAW_SOURCE = """package main

import (
\t"fmt"
\t"sync"
\t"testing/fault"
)

var mu sync.Mutex

func main() {
\tdone := make(chan bool)
\tvar total int32 = %d
\tfor i := 0; i < 3; i++ {
\t\tgo func() {
\t\t\tfor k := 0; k < 40; k++ {
\t\t\t\tmu.Lock()
\t\t\t\tv := fault.Int(0, 400)
\t\t\t\tfmt.Println("draw", v)
\t\t\t\ttotal = total + int32(v)
\t\t\t\tmu.Unlock()
\t\t\t}
\t\t\tdone <- true
\t\t}()
\t}
\tfor i := 0; i < 3; i++ {
\t\t<-done
\t}
}
""" % DRAW_START
DRAW_ROW = [i for i, text in enumerate(DRAW_SOURCE.split("\n"), 1) if "total + int32(v)" in text][0]
DRAW_COLUMN = DRAW_SOURCE.split("\n")[DRAW_ROW - 1].index("total + int32(v)") + 1


def draws_problem(out, err, trace):
    """The program, the report and the trace must give the same values."""
    said = [int(v) for v in re.findall(r"(?m)^draw (-?\d+)$", out)]
    kept = [(int(n), int(v)) for v, n in re.findall(r" fault_int a=(\d+) b=(\d+)", trace)]
    told = [(int(n), int(v)) for n, v in re.findall(r"fault\.Int draw (\d+): (-?\d+)", err)]
    if len(said) < 5 or kept != list(enumerate(said, 1)):
        return "the values of the program and of the trace differ: %s / %s" % (said[-5:], kept[-5:])
    if told != kept[-4:]:
        return "the values of the report and of the trace differ: %s / %s" % (told, kept[-4:])
    want = "overflow: draws.goo:%d:%d: %d + %d does not fit int32" % (
        DRAW_ROW, DRAW_COLUMN, DRAW_START + sum(said[:-1]), said[-1])
    if [t for t in err.split("\n") if t.startswith("overflow:")] != [want]:
        return "want the line %r: %r" % (want, err[:300])
    return None


def all_programs():
    return [limits_program(t) for t in TYPES] + [forms_program(), wraps_program()[0]]


def line_pattern(prog, trap):
    line, column, left, op, right, names = trap
    return "overflow: %s:%d:%d: %d %s %d does not fit (?:%s)" % (
        re.escape(prog.file), line, column, left, re.escape(op), right, names)


class Probe:
    def __init__(self, root, compiler, work, quiet=False):
        self.root = root
        self.compiler = compiler
        self.work = work
        self.quiet = quiet
        self.failures = []
        self.env = dict(os.environ)
        self.env.setdefault("GOOROOT", root)
        for key in list(self.env):
            if key.startswith("GOO_SIM_"):
                del self.env[key]

    def fail(self, text):
        self.failures.append(text)

    def run(self, argv, cwd, env=None, limit=RUN_LIMIT_S):
        try:
            r = subprocess.run(argv, cwd=cwd, env=env or self.env, stdin=subprocess.DEVNULL,
                               capture_output=True, timeout=limit)
        except subprocess.TimeoutExpired:
            return None, "", "time limit of %d s" % limit
        except OSError as e:
            raise ToolFailure("cannot run %s: %s" % (argv[0], e))
        out = r.stdout.decode("utf-8", "replace")
        err = r.stderr.decode("utf-8", "replace")
        # ASan writes a notice at a goroutine switch (scripts/strip_asan_notice.sh).
        err = re.sub(r"(?m)^==\d+==WARNING: ASan (doesn't fully|is ignoring).*\n|^False positive error reports.*\n|^For details see https://github.com/google/sanitizers.*\n", "", err)
        return r.returncode, out, err

    def build(self, prog, source, flags, suffix=""):
        with open(os.path.join(self.work, prog.file), "w") as f:
            f.write(source)
        out = os.path.join(self.work, prog.stem + suffix)
        rc, so, se = self.run([self.compiler, "build"] + flags + ["-o", out, prog.file], self.work, limit=180)
        if rc != 0 or not os.access(out, os.X_OK):
            self.fail("%s: build %s failed, status %s: %s" % (prog.file, " ".join(flags), rc, (so + se).strip()[:300]))
            return None
        return out

    def sim_env(self, tag):
        trace = os.path.join(self.work, "trace", tag)
        os.makedirs(trace, exist_ok=True)
        return dict(self.env, GOO_SIM_SEED="1", GOO_SIM_TRACE_DIR=trace)

    def check_case(self, prog, case, binary, want_value=None):
        rc, out, err = self.run([binary, case.name], self.work, self.sim_env(prog.stem + "." + case.name))
        label = "%s %s" % (prog.stem, case.name)
        head = "case %s\n" % case.name
        shown = "status %s, stdout %r, stderr %r" % (rc, out[:200], err[:300])
        reports = [t for t in err.split("\n") if t.startswith("overflow:")]
        if case.trap is None:
            body = out[len(head):] if out.startswith(head) else None
            if rc != 0 or reports or body is None:
                return "%s: must pass: %s" % (label, shown)
            if want_value is not None and body.split("\n")[-2:] != [want_value, ""]:
                return "%s: want the last line %s: %s" % (label, want_value, shown)
            return None
        pattern = line_pattern(prog, case.trap)
        if rc != OVERFLOW:
            return "%s: want status %d: %s" % (label, OVERFLOW, shown)
        if len(reports) != 1 or re.fullmatch(pattern, reports[0]) is None:
            return "%s: want the line /%s/: %s" % (label, pattern, shown)
        # The program must stop at the operation. "body" is what a function with
        # a deferred operation prints before it returns.
        if out not in (head, head + "body\n"):
            return "%s: output after the operation, or output lost: %s" % (label, shown)
        return None

    def check_checked(self, programs, values):
        """Builds each program with the option and runs each case. `values`
        maps (program, case) to the last line of a case that passes."""
        total = sum(len(p.source_and_cases()[1]) for p in programs)
        if total == 0:
            self.fail("the list of cases is empty")
            return

        def one(prog):
            source, cases = prog.source_and_cases()
            binary = self.build(prog, source, ["--sim", "--check=overflow"])
            return [] if binary is None else [(prog, c, binary) for c in cases]

        with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
            jobs = [j for found in pool.map(one, programs) for j in found]
            for problem in pool.map(lambda j: self.check_case(*j, values.get((j[0].stem, j[1].name))), jobs):
                if problem:
                    self.fail(problem)
        self.say("%d cases in %d programs, %d ran" % (total, len(programs), len(jobs)))

    def say(self, text):
        if not self.quiet:
            print("    " + text)

    # ---- modes -------------------------------------------------------------

    def mode_limits(self, empty=False):
        programs = [] if empty else [limits_program(t) for t in TYPES]
        values = {}
        for prog, tname in zip(programs, TYPES):
            for label, a, op, b, trap in limit_rows(tname):
                if not trap:
                    values[(prog.stem, "bin_" + label)] = str(exact(a, op, b))
                    values[(prog.stem, "assign_" + label)] = "%d %d" % (exact(a, op, b), b)
            lo, hi = limits(tname)
            values[(prog.stem, "inc_pass")] = str(hi)
            values[(prog.stem, "dec_pass")] = str(lo)
        self.check_checked(programs, values)

    def mode_forms(self, empty=False):
        self.check_checked([] if empty else [forms_program()], {})

    def mode_wraps(self, empty=False):
        prog, hashes = wraps_program()
        values = {(prog.stem, k): str(v) for k, v in hashes.items()}
        values[(prog.stem, "method_marked_pass")] = str(L32)
        values[(prog.stem, "generic_marked_pass")] = str(L32)
        values[(prog.stem, "literal_marked_pass")] = str(M32)
        self.check_checked([] if empty else [prog], values)

    def mode_off(self, empty=False):
        programs = [] if empty else all_programs()
        if not programs:
            self.fail("the list of cases is empty")
            return

        def one(job):
            prog, flags, suffix = job
            source, cases = prog.source_and_cases()
            expected = os.path.join(self.root, "tests", "overflow_check", "go_%s.out" % prog.stem)
            try:
                with open(expected) as f:
                    want = f.read()
            except OSError as e:
                return "%s: no stored output of Go (run the record mode): %s" % (prog.stem, e)
            # A case that the stored file does not have makes the file stale.
            missing = [c.name for c in cases if "case %s\n" % c.name not in want]
            if not cases or missing:
                return "%s: the stored output of Go is stale, no case %s" % (prog.stem, missing[:3])
            binary = self.build(prog, source, flags, suffix)
            if binary is None:
                return None
            env = self.sim_env(prog.stem + suffix) if flags else None
            rc, out, err = self.run([binary, "all"], self.work, env)
            if rc == 0 and err == "" and out == want:
                return None
            got, exp = out.split("\n"), want.split("\n")
            at = next((i for i in range(min(len(got), len(exp))) if got[i] != exp[i]), min(len(got), len(exp)))
            return "%s %s: status %s, stderr %r, output differs from Go at line %d: %r, want %r" % (
                prog.stem, flags or "no --sim", rc, err[:300], at + 1, got[at:at + 2], exp[at:at + 2])

        # Each program builds twice, without --sim and with it, so each pair
        # shares a source file and must not run at the same time.
        with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
            for flags, suffix in (([], ".plain"), (["--sim"], ".sim")):
                for problem in pool.map(one, [(p, flags, suffix) for p in programs]):
                    if problem:
                        self.fail(problem)
        self.say("%d programs, without --sim and with it" % len(programs))

    def mode_replay(self, empty=False):
        if empty:
            self.fail("the list of cases is empty")
            return
        prog = replay_program()
        source, cases = prog.source_and_cases()
        trap = [c for c in cases if c.trap is not None][0]
        with open(os.path.join(self.work, prog.file), "w") as f:
            f.write(source)
        self.replay_one(
            [self.compiler, "run", "--sim", "--check=overflow", "--seed=7", "--trace-dir=tr-run", prog.file, "--", trap.name],
            "goo run", line_pattern(prog, trap.trap), r"goo: sim: seed 7 ended overflow; replay: (goo run --sim .*)",
            lambda rc: rc == OVERFLOW)
        os.makedirs(os.path.join(self.work, "ovf"), exist_ok=True)
        with open(os.path.join(self.work, "ovf", "ovf_test.goo"), "w") as f:
            f.write(TEST_SOURCE)
        self.replay_one(
            [self.compiler, "test", "--sim", "--check=overflow", "--trace-dir=tr-test", "ovf"],
            "goo test", TEST_LINE, r" *replay: (goo test --sim .*)", lambda rc: rc not in (0, None) and rc > 0,
            "sim: seed 1 overflow")
        self.say("2 replay lines, of goo run and of goo test")

    def replay_one(self, argv, label, line, replay, status_ok, also=None):
        def once(args):
            rc, out, err = self.run(args, self.work, limit=180)
            text = out + err
            shown = "status %s: %r" % (rc, text[:600])
            found = re.findall("(?m)^" + replay + "$", text)
            if not status_ok(rc):
                self.fail("%s: wrong status, %s" % (label, shown))
            elif re.search("(?m)^" + line + "$", text) is None:
                self.fail("%s: no line /%s/, %s" % (label, line, shown))
            elif also is not None and also not in text.split("\n"):
                self.fail("%s: no line %r, %s" % (label, also, shown))
            elif not found:
                self.fail("%s: no replay line /%s/, %s" % (label, replay, shown))
            else:
                return found[-1]
            return None

        first = once(argv)
        if first is None:
            return
        words = shlex.split(first)
        if "--check=overflow" not in words:
            self.fail("%s: the replay line has no --check=overflow: %s" % (label, first))
            return
        again = once([self.compiler] + words[1:])
        if again is not None and again != first:
            self.fail("%s: the pasted line gives a different replay line: %s / %s" % (label, first, again))

    def run_traced(self, name, seed, tag):
        """Runs a program of the work directory. Returns status, stdout, stderr, trace."""
        trace = "tr-%s-%d-%s" % (name, seed, tag)
        rc, out, err = self.run([self.compiler, "run", "--sim", "--check=overflow", "--seed=%d" % seed,
                                 "--trace-dir=" + trace, name + ".goo"], self.work, limit=180)
        files = glob.glob(os.path.join(self.work, trace, "*.trace"))
        if len(files) != 1:
            return rc, out, err, ""
        with open(files[0]) as f:
            return rc, out, err.replace(trace, "TRACE"), f.read()

    def check_seam(self, seam):
        rc, out, err, trace = self.run_traced(seam.name, 1, "a")
        shown = "status %s, stdout %r, stderr %r, trace %r" % (rc, out[-200:], err[:300], trace[:300])
        reports = [t for t in err.split("\n") if t.startswith("overflow:")]
        want = [] if seam.line is None else [seam.line]
        if rc != seam.status:
            return "%s: want status %d: %s" % (seam.name, seam.status, shown)
        if [re.sub(r"^overflow: (?:\S*/)?", "", t) for t in reports] != want:
            return "%s: want the lines %r: %s" % (seam.name, want, shown)
        if out != seam.stdout:
            return "%s: want %d bytes on stdout, got %d: %s" % (seam.name, len(seam.stdout), len(out), shown)
        if " verdict=%s " % seam.verdict not in trace.split("\n")[0] + " ":
            return "%s: want the verdict %s in the trace: %s" % (seam.name, seam.verdict, shown)
        return None

    def check_draws(self, seed):
        first = self.run_traced("draws", seed, "a")
        if first[0] != OVERFLOW:
            return "draws, seed %d: want status %d: %s" % (seed, OVERFLOW, first[:3])
        problem = draws_problem(*first[1:])
        if problem is None and self.run_traced("draws", seed, "b") != first:
            problem = "a second run is not the same"
        return problem and "draws, seed %d: %s" % (seed, problem)

    def mode_seams(self, empty=False):
        cases = [] if empty else seams()
        if not cases:
            self.fail("the list of cases is empty")
            return
        os.makedirs(os.path.join(self.work, "ovfdep"), exist_ok=True)
        files = {s.name: s.source for s in cases}
        files["draws"] = DRAW_SOURCE
        files["ovfdep/ovfdep"] = SEAM_DEP
        for name, source in files.items():
            with open(os.path.join(self.work, name + ".goo"), "w") as f:
                f.write(source)
        with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
            found = list(pool.map(self.check_seam, cases)) + list(pool.map(self.check_draws, range(1, DRAW_SEEDS + 1)))
        for problem in found:
            if problem:
                self.fail(problem)
        self.say("%d programs, and %d seeds with values of fault.Int, each two times" % (len(cases), DRAW_SEEDS))

    def mode_survey(self, empty=False):
        sources = [] if empty else sorted(glob.glob(os.path.join(self.root, "examples", "*.goo")))
        if not sources:
            self.fail("the list of cases is empty")
            return

        def one(src):
            stem = os.path.basename(src)[:-4]
            out = os.path.join(self.work, stem + ".bin")
            rc, so, se = self.run([self.compiler, "build", "--sim", "--check=overflow", "-o", out, src], self.work, limit=180)
            if rc != 0 or not os.access(out, os.X_OK):
                return stem, "nobuild", (so + se).strip().split("\n")[0][:200]
            cwd = os.path.join(self.work, "cwd", stem)
            os.makedirs(cwd, exist_ok=True)
            rc, so, se = self.run([out], cwd, self.sim_env(stem), limit=10)
            os.remove(out)
            lines = [t for t in se.split("\n") if t.startswith("overflow:")]
            if rc is None:
                return stem, "timeout", ""
            if (rc == OVERFLOW) != bool(lines):
                return stem, "broken", "status %s with %d overflow lines" % (rc, len(lines))
            if lines:
                return stem, "report", lines[0]
            return stem, "passed" if rc == 0 else "other", ""

        with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
            results = list(pool.map(one, sources))
        count = {k: sum(1 for r in results if r[1] == k) for k in ("passed", "report", "other", "timeout", "nobuild", "broken")}
        for stem, kind, text in results:
            if kind in ("report", "broken", "timeout"):
                self.say("%s %s: %s" % (kind, stem, text))
        refused = [r for r in results if r[1] == "nobuild"]
        for stem, _, text in refused:
            self.say("nobuild %s: %s" % (stem, text))
        self.say("survey: %d programs: %d passed, %d reports, %d other status, %d time limit, %d not built" % (
            len(results), count["passed"], count["report"], count["other"], count["timeout"], count["nobuild"]))
        if len(refused) == len(results):
            raise ToolFailure("no program builds: %s" % refused[0][2])
        if count["broken"]:
            self.fail("%d programs: status %d and the line do not agree" % (count["broken"], OVERFLOW))
        if count["passed"] == 0:
            self.fail("no program passes")


def record(root, work):
    if shutil.which("go") is None:
        raise ToolFailure("no go")
    env = dict(os.environ, GOTOOLCHAIN="local")
    for prog in all_programs():
        source, _ = prog.source_and_cases()
        path = os.path.join(work, prog.stem + ".go")
        with open(path, "w") as f:
            f.write(source)
        r = subprocess.run(["go", "run", path, "all"], cwd=work, env=env, capture_output=True, text=True, timeout=300)
        if r.returncode != 0 or r.stderr:
            raise ToolFailure("go run %s: status %d: %s" % (path, r.returncode, r.stderr[:600]))
        with open(os.path.join(root, "tests", "overflow_check", "go_%s.out" % prog.stem), "w") as f:
            f.write(r.stdout)
        print("    go_%s.out: %d lines" % (prog.stem, r.stdout.count("\n")))


# ---- self-test ---------------------------------------------------------------

# The stub stands in for goo. It answers from the same tables as the checks, so
# the fault "none" must be green, and each other fault must be red.
# "crash" is SIGKILL and not SIGSEGV: the self-test has more than 1,000 of these
# deaths, and a core dump of each one made it slow enough to disturb other tests.
STUB_FAULTS = ("status", "column", "value", "noline", "crash")


def sh_quote(text):
    return "'" + text.replace("'", "'\\''") + "'"


def one_line(prog, trap):
    line, column, left, op, right, names = trap
    return "overflow: %s:%d:%d: %d %s %d does not fit %s" % (prog, line, column, left, op, right, names.split("|")[0])


def bump(text):
    return re.sub(r"\d(?=\D*$)", lambda m: str((int(m.group()) + 1) % 10), text)


def stub_answers(root, fault, checked):
    """{program: {case: (status, stdout, stderr)}} with `fault` in it."""
    probe = Probe(root, "", "")
    out = {}
    values = {}
    # The values of the passing cases, as the modes know them.
    probe.check_checked = lambda programs, found: values.update(found)
    probe.mode_limits()
    probe.mode_wraps()
    for prog in all_programs() + [replay_program()]:
        _, cases = prog.source_and_cases()
        table = out[prog.stem] = {}
        for case in cases:
            head = "case %s\n" % case.name
            if case.trap is None:
                value = values.get((prog.stem, case.name), "1")
                rc, so, se = 0, head + value + "\n", ""
                if fault == "value":
                    so = head + bump(value) + "\n"
            else:
                line, column, left, op, right, names = case.trap
                if fault == "column":
                    column += 1
                if fault == "value":
                    left += 1
                rc, so, se = OVERFLOW, head, one_line(prog.file, (line, column, left, op, right, names)) + "\n"
                if fault == "status":
                    rc = 0
                if fault == "noline":
                    se = ""
            table[case.name] = (rc, so, se)
        if not checked:
            with open(os.path.join(root, "tests", "overflow_check", "go_%s.out" % prog.stem) if prog.stem != "replayed" else os.devnull) as f:
                want = f.read()
            rc, so, se = 0, want, ""
            if fault == "status":
                rc = OVERFLOW
            if fault == "column":
                se = "overflow: %s:1:1: 1 + 1 does not fit int8\n" % prog.file
            if fault == "value":
                so = bump(want)
            if fault == "noline":
                so = ""
            table["all"] = (rc, so, se)
    return out


def stub_binary(path, table, fault):
    lines = ["#!/usr/bin/env bash", 'case "$1" in']
    for name, (rc, so, se) in table.items():
        action = "kill -KILL $$" if fault == "crash" else "printf %%s %s; printf %%s %s >&2; exit %d" % (sh_quote(so), sh_quote(se), rc)
        lines.append("%s) %s ;;" % (name, action))
    lines += ["*) exit 99 ;;", "esac"]
    with open(path, "w") as f:
        f.write("\n".join(lines) + "\n")
    os.chmod(path, 0o755)


def stub_seam(args, fault):
    """goo run of a program of the mode seams. The answer comes from the same table."""
    name = args[-1][:-4]
    trace = [a.split("=", 1)[1] for a in args if a.startswith("--trace-dir=")][0]
    if fault == "crash":
        os.kill(os.getpid(), 9)
    if name == "draws":
        seed = int([a.split("=", 1)[1] for a in args if a.startswith("--seed=")][0])
        said = [seed, 400, 0, 399, 1, 400]
        kept = ["9 9 1 fault_int a=%d b=%d" % (v, n) for n, v in enumerate(said, 1)]
        told = ["goo: sim: step 9: fault.Int draw %d: %d" % (n, v) for n, v in enumerate(said, 1)][-4:]
        if fault == "value":
            told[-1] = bump(told[-1])
        line = "draws.goo:%d:%d: %d + 400 does not fit int32" % (
            DRAW_ROW, DRAW_COLUMN + (1 if fault == "column" else 0), DRAW_START + sum(said[:-1]))
        status, verdict, out = OVERFLOW, "overflow", "".join("draw %d\n" % v for v in said)
        if fault == "drift" and trace.endswith("-b"):
            kept.append("9 9 1 other a=1 b=1")
    else:
        seam = [s for s in seams() if s.name == name][0]
        status, verdict, out, line, kept, told = seam.status, seam.verdict, seam.stdout, seam.line, [], []
        if fault == "column" and line:
            line = re.sub(r":(\d+): ", lambda m: ":%d: " % (int(m.group(1)) + 1), line, count=1)
        if fault == "value":
            out = out[:-1] if out else "x"
    if fault == "verdict":
        verdict = "exit" if verdict == "overflow" else "overflow"
    os.makedirs(trace, exist_ok=True)
    with open(os.path.join(trace, "1.trace"), "w") as f:
        f.write("\n".join(["# stub verdict=%s detail=x" % verdict] + kept) + "\n")
    sys.stdout.write(out)
    if line and fault != "noline":
        sys.stderr.write("overflow: " + line + "\n")
    sys.stderr.write("".join(t + "\n" for t in told))
    return 0 if fault == "status" else status


def stub_main(argv):
    """argv: tables file, fault, then the arguments of goo."""
    import json
    with open(argv[0]) as f:
        tables = json.load(f)
    fault, args = argv[1], argv[2:]
    if args[0] == "run" and tables.get("seams"):
        return stub_seam(args, fault)
    if args[0] == "build":
        out, src = args[args.index("-o") + 1], args[-1]
        stem = os.path.basename(src)[:-4]
        # The survey builds programs of examples/, which no table has.
        table = tables["tables"].get(stem, {"": None})
        if stem in tables["tables"]:
            stub_binary(out, table, fault)
        else:
            stub_survey_binary(out, stem, fault)
        return 0
    name = args[-1] if args[0] == "run" else None
    check = [] if fault == "noopt" else ["--check=overflow"]
    if args[0] == "run":
        prog = tables["replay"]
        rc, so, se = tables["tables"][prog]["replay_trap"]
        if fault == "crash":
            os.kill(os.getpid(), 9)
        replay = "goo run --sim --seed=7 --sim-workers=8 %s --trace-dir=tr-run %s.goo -- %s" % (" ".join(check), prog, name)
        sys.stdout.write(so)
        sys.stderr.write(se + "goo: sim: seed 7 ended overflow; replay: %s\n" % replay)
        return rc
    if fault == "crash":
        os.kill(os.getpid(), 9)
    column, left = (3 if fault == "column" else 2), (2147483646 if fault == "value" else 2147483647)
    if fault != "noline":
        print("overflow: ovf/ovf_test.goo:7:%d: %d + 1 does not fit int32" % (column, left))
    print("sim: seed 1 overflow")
    print("      replay: goo test --sim --seeds=1 --first-seed=1 --sim-workers=8 %s ovf" % " ".join(check))
    return 0 if fault == "status" else 1


def stub_survey_binary(path, stem, fault):
    """The first program of the list reports; each other one passes."""
    rc, line = (OVERFLOW, "overflow: x.goo:1:1: 1 + 1 does not fit int8") if stem == "first" else (0, "")
    if fault == "status" and stem == "first":
        rc = 0
    if fault == "noline":
        line = ""
    stub_binary(path, {'""': (rc, "", line + "\n" if line else "")}, fault)


def self_test(root, work):
    import json
    bad = []

    def expect(label, want, got, detail):
        if want == got:
            print("    ok: " + label)
        else:
            bad.append(label)
            print("%s --self-test: FAIL: %s: status %s, want %s: %s" % (SELF, label, got, want, detail[:500]))

    # A root with two fake examples for the survey, and the real stored outputs.
    fake = os.path.join(work, "root")
    os.makedirs(os.path.join(fake, "examples"))
    shutil.copytree(os.path.join(root, "tests", "overflow_check"), os.path.join(fake, "tests", "overflow_check"))
    for name in ("first", "second"):
        open(os.path.join(fake, "examples", name + ".goo"), "w").close()

    def prepare(job):
        mode, fault = job
        here = os.path.join(work, mode + "-" + fault)
        os.makedirs(here)
        if fault == "empty":
            return here, "/bin/false"
        tables = os.path.join(here, "tables.json")
        with open(tables, "w") as f:
            json.dump({"replay": "replayed", "seams": mode == "seams", "tables": stub_answers(fake, fault, mode != "off")}, f)
        stub = os.path.join(here, "goo")
        with open(stub, "w") as f:
            f.write("#!/usr/bin/env bash\nexec python3 -I %s --stub %s %s \"$@\"\n" % (
                sh_quote(os.path.abspath(__file__)), sh_quote(tables), fault))
        os.chmod(stub, 0o755)
        return here, stub

    def stubbed(item):
        (mode, fault), (here, compiler) = item
        return run_mode(fake, compiler, here, mode, quiet=True, empty=fault == "empty")

    # Each job has its own directory, so two can run at the same time. Each one
    # starts up to JOBS processes itself.
    more = {"replay": ("noopt",), "seams": ("verdict", "drift")}
    jobs = [(mode, fault) for mode in ("limits", "off", "forms", "wraps", "replay", "seams")
            for fault in ("none",) + STUB_FAULTS + more.get(mode, ()) + ("empty",)]
    # The survey has no expected position or value, so it cannot see those two.
    jobs += [("survey", fault) for fault in ("none", "status", "noline", "crash", "empty")]
    ready = [prepare(job) for job in jobs]
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        for (mode, fault), (rc, detail) in zip(jobs, pool.map(stubbed, zip(jobs, ready))):
            expect("%s, %s" % (mode, fault if fault == "empty" else "stub " + fault), 0 if fault == "none" else 1, rc, detail)
    print("%s --self-test: %s" % (SELF, "FAIL" if bad else "PASS"))
    return 1 if bad else 0


def run_mode(root, compiler, work, mode, quiet=False, empty=False):
    probe = Probe(root, compiler, work, quiet)
    try:
        getattr(probe, "mode_" + mode)(empty)
    except ToolFailure as e:
        return 2, str(e)
    if not quiet:
        for text in probe.failures[:25]:
            print("%s: FAIL: %s" % (SELF, text))
        if len(probe.failures) > 25:
            print("%s: ... and %d more failures" % (SELF, len(probe.failures) - 25))
    return (1 if probe.failures else 0), (probe.failures[0] if probe.failures else "")


def main(argv):
    if argv and argv[0] == "--stub":
        return stub_main(argv[1:])
    if len(argv) != 2 or argv[1] not in ("limits", "off", "forms", "wraps", "replay", "seams", "survey", "record", "--self-test"):
        print("usage: overflow_check_probe.sh limits|off|forms|wraps|replay|seams|survey|record|--self-test", file=sys.stderr)
        return 2
    root, mode = os.path.abspath(argv[0]), argv[1]
    with tempfile.TemporaryDirectory(prefix="goo.") as work:
        try:
            if mode == "record":
                record(root, work)
                return 0
            if mode == "--self-test":
                return self_test(root, work)
            compiler = os.path.abspath(os.environ.get("COMPILER") or os.path.join(root, "bin", "goo"))
            if not os.access(compiler, os.X_OK):
                raise ToolFailure("no compiler at " + compiler)
            # The compiler runs in the work directory, and Bazel gives relative paths.
            for key in ("GOO_RUNTIME", "GOO_RUNTIME_SIM"):
                if os.environ.get(key):
                    os.environ[key] = os.path.abspath(os.environ[key])
            rc, detail = run_mode(root, compiler, work, mode)
        except ToolFailure as e:
            rc, detail = 2, str(e)
        if rc == 2:
            print("%s: TOOL FAILURE: %s" % (SELF, detail), file=sys.stderr)
        else:
            print("%s %s: %s" % (SELF, mode, "PASS" if rc == 0 else "FAIL"))
        return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
