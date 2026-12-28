#!/usr/bin/env python3
"""module_borders.py --nm NM --manifest FILE --known FILE: check the calls between the C targets of //src.

The manifest is the JSON list of tools/module_borders.bzl: for each target its label, its object
files and its deps. The symbols of the object files show the real uses. A target that uses a symbol
of another target must reach that target through deps. Bazel refuses a cycle in deps, so this rule
also refuses a cycle of calls between targets.

layering_check does not do this: it reads #include lines, and one header, for example
include/codegen.h, declares functions of many targets. The linker does not do it either: it gets
the archives of all targets.

--known names the pairs that break the rule and that deps cannot name, because the call makes a
cycle: user, owner, reason, with tabs. A row that is not such a pair fails.

module_borders.py --self-test runs the rule on synthetic symbol tables.
Exit 0: no finding. Exit 1: findings. Exit 2: the input is not usable.
"""
import argparse
import collections
import json
import subprocess
import sys


# ASan puts this common symbol in each object file.
SANITIZER_SYMBOLS = {"___asan_globals_registered"}


class InputError(Exception):
    pass


def parse_symbols(text):
    """The defined and the undefined symbols in the output of nm --extern-only --format=posix."""
    defined, used = set(), set()
    for line in text.splitlines():
        field = line.split()
        if len(field) < 2 or len(field[1]) != 1:
            raise InputError("cannot read the symbol line %r" % line)
        if field[0] in SANITIZER_SYMBOLS:
            continue
        # U is undefined, and w and v are weak and undefined.
        (used if field[1] in "Uwv" else defined).add(field[0])
    return defined, used


def read_symbols(nm, path):
    run = subprocess.run([nm, "--extern-only", "--format=posix", path], capture_output=True, text=True)
    if run.returncode != 0:
        raise InputError("%s failed on %s: %s" % (nm, path, run.stderr.strip()))
    return parse_symbols(run.stdout)


def load_targets(nm, manifest):
    """{label: (deps, defined symbols, used symbols)}"""
    with open(manifest) as handle:
        entries = json.load(handle)
    targets = {}
    for entry in entries:
        defined, used = set(), set()
        for path in entry["objects"]:
            one_defined, one_used = read_symbols(nm, path)
            defined |= one_defined
            used |= one_used
        targets[entry["label"]] = (set(entry["deps"]), defined, used)
    return targets


def load_known(path):
    """{(user, owner)}. Each row needs a reason."""
    known = set()
    with open(path) as handle:
        for number, line in enumerate(handle, 1):
            if line.startswith("#") or not line.strip():
                continue
            field = line.rstrip("\n").split("\t")
            if len(field) != 3 or not all(f.strip() for f in field):
                raise InputError("%s:%d: want user, owner and reason with tabs" % (path, number))
            if (field[0], field[1]) in known:
                raise InputError("%s:%d: this pair is in the list already" % (path, number))
            known.add((field[0], field[1]))
    return known


def reachable(targets, label):
    seen, todo = set(), list(targets[label][0])
    while todo:
        other = todo.pop()
        if other in targets and other not in seen:
            seen.add(other)
            todo.extend(targets[other][0])
    return seen


def hidden_uses(targets):
    """{(user, owner): symbols} for each use that deps does not reach, and the number of all uses."""
    owners = {}
    for label, (_, defined, _) in sorted(targets.items()):
        for symbol in defined:
            if symbol in owners:
                raise InputError("%s and %s define %s" % (owners[symbol], label, symbol))
            owners[symbol] = label
    hidden, uses = collections.defaultdict(set), 0
    for label, (_, defined, used) in targets.items():
        reach = reachable(targets, label)
        for symbol in used - defined:
            owner = owners.get(symbol)  # None: libc, LLVM or a sanitizer
            if owner:
                uses += 1
                if owner not in reach:
                    hidden[label, owner].add(symbol)
    return hidden, uses


def check(targets, known):
    """The findings, and the number of uses between targets."""
    hidden, uses = hidden_uses(targets)
    findings = []
    for (user, owner), symbols in sorted(hidden.items()):
        if (user, owner) in known:
            continue
        text = "%s uses %s of %s, and its deps do not reach that target. " % (user, ", ".join(sorted(symbols)), owner)
        if user in reachable(targets, owner):
            text += "That target depends on this one, so the call makes a cycle: move the code, or pass the function in."
        else:
            text += "Add it to deps."
        findings.append(text)
    for user, owner in sorted(known):
        if (user, owner) not in hidden:
            findings.append("%s to %s is in the list of known pairs and does not break the rule now. Remove the row." % (user, owner))
        elif user not in reachable(targets, owner):
            findings.append("%s to %s is in the list of known pairs and is not a cycle. Add it to deps and remove the row." % (user, owner))
    return findings, uses


def self_test():
    base = {
        "a": ({"b"}, {"a1"}, {"b1", "malloc"}),
        "b": (set(), {"b1", "b2"}, {"b2"}),
    }
    group = {**base, "group": ({"b"}, set(), set()), "a": ({"group"}, {"a1"}, {"b1"})}
    undeclared = {**base, "a": (set(), {"a1"}, {"b1"})}
    cycle = {**base, "b": (set(), {"b1"}, {"a1"})}
    cases = [
        ("a use that deps names", base, set(), []),
        ("a use through a target with no objects", group, set(), []),
        ("a use that deps does not reach", undeclared, set(), ["a uses b1 of b, and its deps do not reach that target. Add"]),
        ("the same use as a known pair", undeclared, {("a", "b")}, ["a to b is in the list of known pairs and is not a cycle"]),
        ("a cycle", cycle, set(), ["b uses a1 of a, and its deps do not reach that target. That target depends on this one"]),
        ("the same cycle as a known pair", cycle, {("b", "a")}, []),
        ("a known pair for another target", cycle, {("a", "b")}, ["b uses a1 of a,", "a to b is in the list of known pairs and does not"]),
        ("a known pair that is not necessary", base, {("a", "b")}, ["a to b is in the list of known pairs and does not"]),
    ]
    bad = 0
    for name, targets, known, want in cases:
        got = check(targets, known)[0]
        good = len(got) == len(want) and all(g.startswith(w) for w, g in zip(want, got))
        print("%s: %s" % ("ok" if good else "FAIL", name))
        if not good:
            print("  want %s\n  got  %s" % (want, got))
            bad += 1
    text = "f T 0 4\nd D 0 4\nc C 4 4\nw W 0 4\nu U\nmaybe w\nobject v\n___asan_globals_registered C 8 8\n"
    good = parse_symbols(text) == ({"f", "d", "c", "w"}, {"u", "maybe", "object"})
    print("%s: the symbol classes of nm" % ("ok" if good else "FAIL"))
    bad += not good
    try:
        check({**base, "c": (set(), {"a1"}, set())}, set())
        print("FAIL: two targets that define one symbol are accepted")
        bad += 1
    except InputError:
        print("ok: two targets that define one symbol")
    print("module_borders self-test: %s" % ("FAIL" if bad else "PASS (%d cases)" % (len(cases) + 2)))
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--nm")
    parser.add_argument("--manifest")
    parser.add_argument("--known")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not (args.nm and args.manifest and args.known):
        parser.error("--nm, --manifest and --known are necessary")
    try:
        targets = load_targets(args.nm, args.manifest)
        known = load_known(args.known)
        findings, uses = check(targets, known)
        if not uses:
            raise InputError("no use between the %d targets: the manifest or the symbols are empty" % len(targets))
    except (InputError, OSError, ValueError, KeyError) as error:
        print("module_borders: ERROR: %s" % error)
        return 2
    for finding in findings:
        print("module_borders: %s" % finding)
    print("module_borders: %s: %d targets, %d uses between targets, %d known pairs, %d findings" %
          ("FAIL" if findings else "PASS", len(targets), uses, len(known), len(findings)))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
