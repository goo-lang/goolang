#!/usr/bin/env python3
"""function_length.py --known FILE SOURCE...: refuse a C function that is too long or that grows.

A function has at most LIMIT lines of code. A line that holds only a comment, or nothing, does not
count: a rule that counts comments gives a reason to delete them.

--known lists the functions that were longer when the gate arrived: function, ceiling, with a tab.
A ceiling is a multiple of STEP, so a small repair in a long function stays possible. It can only go
down: the gate fails on a function above its ceiling, and also on a ceiling that is SLACK or more
above the function, and on a row that is not necessary. The key is the name of the function and not
the file, so a function can move to another file with no change of the list.

function_length.py --known FILE --tighten SOURCE... prints the list with the lowest ceilings. It
never raises one and never adds a row.
function_length.py --self-test runs the parser and the rule on synthetic sources.
Exit 0: no finding. Exit 1: findings. Exit 2: the input is not usable.
"""
import argparse
import re
import sys

LIMIT = 100
STEP = 10
SLACK = 2 * STEP

COMMENT = r"//(?:\\\n|[^\n])*|/\*.*?\*/"
STRING = r'"(?:\\.|[^"\\\n])*"' + r"|'(?:\\.|[^'\\\n])*'"
DIRECTIVE = r"^[ \t]*\#(?:\\\n|/\*.*?\*/|[^\n])*"
TOKEN = re.compile("(?P<comment>%s)|(?P<string>%s)|(?P<directive>%s)|(?P<word>[A-Za-z_]\\w*)|(?P<newline>\\n)|(?P<mark>\\S)"
                   % (COMMENT, STRING, DIRECTIVE), re.S | re.M)
NOT_A_NAME = {"__attribute__", "alignas", "_Alignas", "typeof", "__typeof__"}


class InputError(Exception):
    pass


def functions(text):
    """(name, first line, lines of code) of each function in the text of a C file."""
    found, code = [], set()
    line, braces, parens = 1, 0, 0
    first = name = previous = body = None
    for match in TOKEN.finditer(text):
        kind, token = match.lastgroup, match.group()
        last_line = line + token.count("\n")
        if kind not in ("comment", "newline"):
            code.update(range(line, last_line + 1))
        if kind in ("word", "mark"):
            if braces == 0:
                if first is None and token not in ";}":
                    first = line
                if token == "(":
                    # The declarator: the first name before a parenthesis.
                    if parens == 0 and name is None and previous and previous not in NOT_A_NAME:
                        name = previous
                    parens += 1
                elif token == "[":  # an attribute, [[gnu::format(printf, 1, 2)]]
                    parens += 1
                elif token in ")]":
                    parens -= 1
                elif parens == 0 and token in ";=":
                    first = name = None
            if token == "{" and parens == 0:
                if braces == 0:
                    body = name
                braces += 1
            elif token == "}" and parens == 0:
                braces -= 1
                if braces < 0:
                    raise InputError("line %d: a closing brace with no opening brace" % line)
                if braces == 0:
                    if body:
                        found.append((body, first, sum(n in code for n in range(first, line + 1))))
                    first = name = body = None
            previous = token if kind == "word" else None
        elif kind in ("string", "directive"):
            previous = None
        line = last_line
    if braces or parens:
        raise InputError("the braces or the parentheses are not balanced")
    return found


def load_known(path):
    """{function: ceiling}"""
    known = {}
    with open(path) as handle:
        for number, line in enumerate(handle, 1):
            if line.startswith("#") or not line.strip():
                continue
            field = line.rstrip("\n").split("\t")
            if len(field) != 2 or not field[1].isdigit():
                raise InputError("%s:%d: want function and ceiling with a tab" % (path, number))
            name, ceiling = field[0], int(field[1])
            if name in known:
                raise InputError("%s:%d: %s is in the list already" % (path, number, name))
            if ceiling % STEP or ceiling <= LIMIT:
                raise InputError("%s:%d: a ceiling is a multiple of %d above %d" % (path, number, STEP, LIMIT))
            known[name] = ceiling
    return known


def lowest_ceiling(length):
    return -(-length // STEP) * STEP


def measure(sources):
    """{function: (lines of code, place)} of the functions above LIMIT, and the number of all functions."""
    long, count = {}, 0
    for path, text in sources:
        try:
            found = functions(text)
        except InputError as error:
            raise InputError("%s: %s" % (path, error))
        count += len(found)
        for name, line, length in found:
            if length <= LIMIT:
                continue
            place = "%s:%d" % (path, line)
            if name in long:
                raise InputError("%s and %s are two long functions with one name, %s" % (long[name][1], place, name))
            long[name] = (length, place)
    return long, count


def check(long, known):
    findings = []
    for name, (length, place) in sorted(long.items()):
        text = "%s: %s has %d lines of code" % (place, name, length)
        if name not in known:
            findings.append("%s, and the limit is %d. Divide it: give each step its own function." % (text, LIMIT))
        elif length > known[name]:
            findings.append("%s, and its ceiling is %d. Move a step of it to its own function." % (text, known[name]))
        elif known[name] - length >= SLACK:
            findings.append("%s, and its ceiling is %d. Lower the ceiling to %d." % (text, known[name], lowest_ceiling(length)))
    for name in sorted(set(known) - set(long)):
        findings.append("%s is in the list and has at most %d lines of code now, or it is gone. Remove the row." % (name, LIMIT))
    return findings


def tighten(long, known):
    return {name: min(ceiling, lowest_ceiling(long[name][0])) for name, ceiling in known.items() if name in long}


def self_test():
    bad = 0

    def expect(name, got, want):
        nonlocal bad
        good = got == want
        print("%s: %s" % ("ok" if good else "FAIL", name))
        if not good:
            print("  want %s\n  got  %s" % (want, got))
            bad += 1

    def lengths(text):
        return [(name, length) for name, _, length in functions(text)]

    expect("comments and empty lines do not count",
           lengths("int f(void) {\n  // a\n\n  /* b\n     c */\n  return 1; // d\n}\n"), [("f", 3)])
    expect("a signature on two lines counts", lengths("static int\nf(int a,\n  int b) {\n  return a;\n}\n"), [("f", 5)])
    expect("a brace in a string, a character or a comment is no brace",
           lengths("void f(void) {\n  g(\"}{{\");\n  h('}'); // }\n}\nvoid k(void) {}\n"), [("f", 4), ("k", 1)])
    expect("a declaration, a table, a struct and an enum are not functions",
           lengths("int f(int);\nstatic const T t[] = {\n  R(1),\n};\nstruct S {\n  int a;\n};\nenum E { A = X(1), B };\n"), [])
    expect("an attribute and a parameter that is a function are not the name",
           lengths("__attribute__((cold)) void f(int (*g)(int)) {\n}\n[[gnu::format(printf, 1, 2)]]\nvoid h(P p, ...) {\n}\n"),
           [("f", 2), ("h", 3)])
    expect("a directive with a brace is no code brace",
           lengths("#define B(x) do { \\\n  x\nint f(void) {\n#if A\n  g();\n#endif\n}\n"), [("f", 5)])
    expect("a macro after a function and before the next one", lengths("int f(void) {\n}\nASSERT(1);\nint g(void) {\n}\n"), [("f", 2), ("g", 2)])
    for name, text in (("an open brace", "int f(void) {\n"), ("a brace too many", "int f(void) {\n}\n}\n")):
        try:
            functions(text)
            expect("%s is refused" % name, "accepted", "refused")
        except InputError:
            expect("%s is refused" % name, "refused", "refused")

    def source(name, length):
        return "void %s(void) {\n%s}\n" % (name, "  g();\n" * (length - 2))

    def verdict(parts, known):
        long, _ = measure([("a.c", "".join(source(*part) for part in parts))])
        return [re.sub(r".*(Divide|Move|Lower the ceiling to \d+|Remove).*", r"\1", f) for f in check(long, known)]

    expect("a function at the limit", verdict([("f", LIMIT)], {}), [])
    expect("a function above the limit", verdict([("f", LIMIT + 1)], {}), ["Divide"])
    expect("a function in the list at its ceiling", verdict([("f", 200)], {"f": 200}), [])
    expect("a function above its ceiling", verdict([("f", 201)], {"f": 200}), ["Move"])
    expect("a function a little below its ceiling", verdict([("f", 200 - SLACK + 1)], {"f": 200}), [])
    expect("a function far below its ceiling", verdict([("f", 200 - SLACK)], {"f": 200}), ["Lower the ceiling to 180"])
    expect("a row for a short function", verdict([("f", LIMIT)], {"f": 200}), ["Remove"])
    expect("a row for a function that is gone", verdict([("g", 5)], {"f": 200}), ["Remove"])
    expect("tighten lowers, removes, and never raises or adds",
           tighten({"a": (151, ""), "b": (190, ""), "new": (300, "")}, {"a": 200, "b": 180, "gone": 120}), {"a": 160, "b": 180})
    try:
        measure([("a.c", source("f", 200)), ("b.c", source("f", 200))])
        expect("two long functions with one name are refused", "accepted", "refused")
    except InputError:
        expect("two long functions with one name are refused", "refused", "refused")
    print("function_length self-test: %s" % ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--known")
    parser.add_argument("--tighten", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("source", nargs="*")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    try:
        sources = []
        for path in args.source:
            if path.endswith(".c"):
                with open(path, encoding="utf-8") as handle:
                    sources.append((path, handle.read()))
        known = load_known(args.known) if args.known else parser.error("--known is necessary")
        long, count = measure(sources)
        if not count:
            raise InputError("no function in the sources")
    except (InputError, OSError, ValueError) as error:
        print("function_length: ERROR: %s" % error)
        return 2
    if args.tighten:
        with open(args.known) as handle:
            sys.stdout.writelines(line for line in handle if line.startswith("#"))
        for name, ceiling in sorted(tighten(long, known).items()):
            print("%s\t%d" % (name, ceiling))
        return 0
    findings = check(long, known)
    for finding in findings:
        print("function_length: %s" % finding)
    print("function_length: %s: %d files, %d functions, %d longer than %d lines of code, %d findings" %
          ("FAIL" if findings else "PASS", len(sources), count, len(long), LIMIT, len(findings)))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
