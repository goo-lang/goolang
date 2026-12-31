#!/usr/bin/env python3
"""Divide a Bazel test suite over several CI jobs, and prove that no test was dropped.

  ci_shard.py plan SUITE --shard I --weights W,W... --out DIR    what this job builds and tests
  ci_shard.py record --shard I --out DIR --events FILE           which tests ran, and their status
  ci_shard.py check DIR                                          judge all shards together

`plan` writes DIR/targets-I.txt for `bazel test --target_pattern_file`. DIR/shard-I.json
is the result that the job uploads. A weight is the share of a shard: 1,4 gives the
first job 20 % of the targets, because it has other work too. `--first TARGET` puts one
target into the first job, next to the work that needs its results.

`check` compares two independent sources: the query says which tests exist, and the
build events of the shards say which tests ran. So a tag filter that changes in .bazelrc
and not here makes the check red. It cannot hide a test.
"""
import argparse
import collections
import glob
import json
import os
import subprocess
import sys

# In a pattern such as //..., Bazel leaves out a target with the tag `manual`, and it
# reads a test_suite as its members. A label that a command names gets neither, so the
# list must do both.
Suite = collections.namedtuple("Suite", "targets skipped_tags")
SUITES = {
    # Its members are named in the BUILD file, so `manual` does not apply.
    "verify-core": Suite("tests(//:verify_core)", ()),
    # The tags of `test:asan --test_tag_filters` in .bazelrc.
    "asan": Suite('//... except kind("test_suite rule", //...) except ' + "{manual}",
                  ("nosan", "noasan", "analysis")),
}
FIELDS = {"suite": str, "weights": list, "shard": int, "all_targets": list, "tests": list,
          "targets": list}
SHOWN = 20


class ToolError(Exception):
    """The tool cannot do its work. This is never a verdict about a test."""


def tagged(tags, targets):
    return f'attr(tags, "[\\[ ]({"|".join(tags)})[,\\]]", {targets})'


def query(expression):
    command = [os.environ.get("BAZEL", "bazel"), "query", expression]
    try:
        done = subprocess.run(command, stdout=subprocess.PIPE, text=True, check=False)
    except OSError as e:
        raise ToolError(f"cannot run {command[0]}: {e}") from e
    labels = sorted(done.stdout.split())
    if done.returncode != 0 or not labels:
        raise ToolError(f"exit status {done.returncode} and {len(labels)} labels from: bazel query '{expression}'")
    return labels


def divide(labels, weights, shard, first=None):
    """The labels of one shard. In sorted order the shards take turns, so each package,
    with its slow or fast tests, is in all of them. The label `first` is in shard 1."""
    turns = [i for i, weight in enumerate(weights, 1) for _ in range(weight)]
    others = sorted(label for label in labels if label != first)
    mine = [label for n, label in enumerate(others) if turns[n % len(turns)] == shard]
    return [first] + mine if first is not None and shard == 1 else mine


def result_path(out, shard):
    return os.path.join(out, f"shard-{shard}.json")


def write_json(path, value):
    # By rename: a job that is stopped must leave a whole file or none.
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(value, f, indent=0)
    os.replace(path + ".tmp", path)


def parse_weights(text):
    try:
        weights = [int(w) for w in text.split(",")]
    except ValueError:
        weights = [0]
    if min(weights) < 1:
        raise ToolError(f"--weights {text}: whole numbers from 1, with commas")
    return weights


def cmd_plan(args):
    suite, weights = SUITES[args.suite], parse_weights(args.weights)
    if not 1 <= args.shard <= len(weights):
        raise ToolError(f"--shard must be 1 to {len(weights)}")
    targets = suite.targets.format(manual=tagged(["manual"], "//..."))
    tests = f"tests({targets})"
    if suite.skipped_tags:
        tests += " except " + tagged(suite.skipped_tags, "//...")
    result = {"suite": args.suite, "weights": weights, "shard": args.shard,
              "all_targets": query(targets), "tests": query(tests)}
    if args.first is not None and args.first not in result["all_targets"]:
        raise ToolError(f"--first {args.first} is not a target of {args.suite}")
    result["targets"] = divide(result["all_targets"], weights, args.shard, args.first)
    os.makedirs(args.out, exist_ok=True)
    write_json(result_path(args.out, args.shard), result)
    with open(os.path.join(args.out, f"targets-{args.shard}.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(result["targets"]) + "\n")
    print(f"{args.suite}, shard {args.shard} of {len(weights)}: {len(result['targets'])} of "
          f"{len(result['all_targets'])} targets")
    return 0


def read_events(path):
    """test label -> status, from a build event file."""
    ran = {}
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                event = json.loads(line)
                summary = event.get("id", {}).get("testSummary")
                if summary is not None:
                    label = summary["label"].removeprefix("@@")
                    ran[label] = event.get("testSummary", {}).get("overallStatus", "NO_STATUS")
    except (OSError, ValueError, KeyError) as e:
        raise ToolError(f"cannot read the build events {path}: {e!r}") from e
    return ran


def cmd_record(args):
    path = result_path(args.out, args.shard)
    result = read_result(path)
    result["ran"] = read_events(args.events)
    write_json(path, result)
    print(f"{result['suite']}, shard {args.shard}: {len(result['ran'])} tests have a status")
    return 0


def read_result(path):
    try:
        with open(path, encoding="utf-8") as f:
            result = json.load(f)
    except (OSError, ValueError) as e:
        raise ToolError(f"cannot read {path}: {e}") from e
    if not isinstance(result, dict) or not all(isinstance(result.get(k), t) for k, t in FIELDS.items()):
        raise ToolError(f"{path} is not the result of a shard")
    return result


def listed(labels):
    labels = sorted(labels)
    more = f" and {len(labels) - SHOWN} more" if len(labels) > SHOWN else ""
    return ", ".join(labels[:SHOWN]) + more


def problems_of(results):
    """What is wrong with the shards together. Empty when they are equal to one whole run."""
    if not results:
        return ["no shard gave a result"]
    first, problems = results[0], []
    for key in ("suite", "weights", "all_targets", "tests"):
        if any(r[key] != first[key] for r in results):
            problems.append(f"the shards have different values for '{key}', so they are not one run")
    shards = len(first["weights"])
    for shard in range(1, shards + 1):
        found = [r for r in results if r["shard"] == shard]
        if len(found) != 1:
            problems.append(f"shard {shard} of {shards} gave {len(found) or 'no'} result" + "s" * (len(found) > 1))
        elif not isinstance(found[0].get("ran"), dict):
            problems.append(f"shard {shard} of {shards} recorded no tests")

    held = collections.Counter(t for r in results for t in r["targets"])
    ran = collections.Counter(t for r in results for t in (r.get("ran") or {}))
    expected = set(first["tests"])
    for text, labels in (
            ("in more than one shard", [t for t, n in held.items() if n > 1]),
            ("in no shard", set(first["all_targets"]) - set(held)),
            ("not a target of the suite", set(held) - set(first["all_targets"])),
            ("did not run", expected - set(ran)),
            ("ran, but the query does not expect it", set(ran) - expected),
            ("ran in more than one shard", [t for t, n in ran.items() if n > 1])):
        if labels:
            problems.append(f"{len(labels)} {text}: {listed(labels)}")
    red = [f"{t} ({s})" for r in results for t, s in (r.get("ran") or {}).items() if s != "PASSED"]
    if red:
        problems.append(f"{len(red)} did not pass: {listed(red)}")
    return problems


def cmd_check(args):
    results, problems = [], []
    for path in sorted(glob.glob(os.path.join(args.dir, "shard-*.json"))):
        try:
            results.append(read_result(path))
        except ToolError as e:
            problems.append(str(e))
    problems += problems_of(results)
    for problem in problems:
        print(f"::error::{problem}")
    if problems:
        return 1
    tests = results[0]["tests"]
    text = (f"{results[0]['suite']}: {sum(len(r['ran']) for r in results)} of {len(tests)} tests ran and passed, "
            f"each one once, in {len(results)} shards ({' + '.join(str(len(r['ran'])) for r in results)}). "
            f"The shards built all {len(results[0]['all_targets'])} targets.")
    print(text)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as f:
            f.write(text + "\n")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("plan")
    p.add_argument("suite", choices=sorted(SUITES))
    p.add_argument("--shard", type=int, required=True)
    p.add_argument("--weights", required=True)
    p.add_argument("--first", metavar="TARGET")
    p.add_argument("--out", required=True)
    p.set_defaults(func=cmd_plan)
    p = sub.add_parser("record")
    p.add_argument("--shard", type=int, required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--events", required=True)
    p.set_defaults(func=cmd_record)
    p = sub.add_parser("check")
    p.add_argument("dir")
    p.set_defaults(func=cmd_check)
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except ToolError as e:
        print(f"::error::ci_shard: {e}")
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
