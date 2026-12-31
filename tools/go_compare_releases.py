#!/usr/bin/env python3
"""Finds the release of a heap object that makes a Goo program fail.

    python3 tools/go_compare.py releases [--goo-flag=-O2] [--sim-seed N] PROGRAM

A wrong release frees an object that the program still reads. The compiler gives each
release a number, and `goo --arc-releases=A..B` emits only some of them. A release that is
missing is a leak and nothing else, so two binary searches find the guilty ones:

    1. the smallest N such that the program fails with 1..N,
    2. then the largest M such that it fails with M..N.

M = N is one release that is sufficient. M < N is a pair, for example two releases of the
same object. The tool cannot say which one of a pair is wrong.

A search finds errors. It is no proof that a program without a failure is correct.
"""
import collections
import concurrent.futures
import itertools
import os
import re
import resource
import subprocess
import tempfile

# The exit status of the command.
FOUND, NO_ANSWER, ALL_PASS = 0, 1, 3
# How many times the ranges beside the result run again.
PROOF_RUNS = 3
TIMEOUT_S = 60

VALGRIND = [
    "valgrind", "-q",
    # A range that stops early leaks on purpose.
    "--leak-check=no",
    # valgrind forgets a freed block after this volume, and then a read of it can look correct.
    "--freelist-vol=200000000",
]
# Below the 256 KiB stacks of --sim. With the default, valgrind takes a change of the stack
# for one large frame, and reports invalid reads in correct programs. Without --sim it is the
# opposite: a local array larger than this gives the same false reports.
VALGRIND_SIMULATED = ["--max-stackframe=100000"]
VALGRIND_KINDS = {
    r"Invalid read of": "invalid read",
    r"Invalid write of": "invalid write",
    r"Invalid free\(": "invalid free",
    # A print of a freed string: only the kernel reads it.
    r"points to unaddressable byte": "invalid memory in a system call",
}

# status None: more than TIMEOUT_S.
Outcome = collections.namedtuple("Outcome", "status stdout stderr valgrind")


class AllPass(Exception):
    """The program does not fail with all its releases."""


class NoAnswer(Exception):
    """The search cannot name a release. The text says why."""


def valgrind_command(simulated):
    return VALGRIND + VALGRIND_SIMULATED if simulated else VALGRIND


def kinds_of_failure(run, good):
    """What is wrong in `run`, as a set of texts. `good` is the run with no release. An empty
    set is a run that passes."""
    kinds = {kind for pattern, kind in VALGRIND_KINDS.items() if re.search(pattern, run.valgrind)}
    if run.status is None:
        return kinds | {"time limit"}
    if run.status < 0:
        kinds.add(f"signal {-run.status}")
    if "release of an object with reference count 0" in run.stderr:
        kinds.add("reference count 0")
    if run.status != good.status:
        kinds.add("exit status")
    elif run.stdout != good.stdout:
        kinds.add("output")
    return kinds


def check_baseline(first, second):
    """Two runs with GOO_ARC_RELEASE=0. They must pass and be equal, or no later run has a
    meaning."""
    wrong = kinds_of_failure(first, first)
    if wrong:
        raise NoAnswer(f"the program also fails with GOO_ARC_RELEASE=0: {text_of(wrong)}. "
                       "So the cause is not a release")
    if kinds_of_failure(second, first):
        raise NoAnswer("two runs of the program are different, for example because it prints the "
                       "time or a random number")


def border(passes, fails, test):
    """Between a number that passes and one that fails: the number that fails and has a
    neighbour that passes, on the side of `passes`."""
    while abs(fails - passes) > 1:
        middle = (passes + fails) // 2
        if test(middle):
            fails = middle
        else:
            passes = middle
    return fails


def text_of(kinds):
    return ", ".join(sorted(kinds))


def find(total, failure):
    """Returns (M, N, the kinds of the failure). `failure(first, last)` gives the kinds of
    failure of the program with these releases only. first > last means no release."""
    kinds = failure(1, total)
    if not kinds:
        raise AllPass()

    def fails(first, last):
        now = failure(first, last)
        if now and not now & kinds:
            raise NoAnswer(f"with all releases, the program fails with: {text_of(kinds)}. With "
                           f"{first}..{last} it fails with: {text_of(now)}. It can have two defects")
        return bool(now)

    if fails(1, 0):
        raise NoAnswer("the program also fails with no release, but not with GOO_ARC_RELEASE=0. "
                       "So the release plan changes more than the calls. That is a defect of "
                       "--arc-releases")
    last = border(0, total, lambda number: fails(1, number))
    first = border(last + 1, 1, lambda number: fails(number, last))

    # The failure can be absent for a larger range. So the ranges beside the result are the
    # proof, and not the search.
    expected = [((1, last - 1), False), ((1, last), True),
                ((first, last), True), ((first + 1, last), False)] * PROOF_RUNS
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        for (ends, want), got in zip(expected, pool.map(lambda item: fails(*item[0]), expected)):
            if got != want:
                raise NoAnswer(f"the result of {ends[0]}..{ends[1]} is not the same each time")
    return first, last, kinds


def rows_of(text):
    """The rows of --arc-releases=list. With goo -v, stdout has other lines too."""
    rows = [line for line in text.splitlines() if re.match(r"\d+\t", line)]
    if [int(row.split("\t")[0]) for row in rows] != list(range(1, len(rows) + 1)):
        raise NoAnswer("the numbers of --arc-releases=list are not 1, 2, 3 and so on")
    return rows


def row_text(row):
    number, path, line, *rest = row.split("\t")
    return "  ".join([number, f"{path}:{line}", *rest])


def report(rows, first, last, kinds):
    """The text for the user. `rows` is the output of --arc-releases=list."""
    head = f"The program fails with: {text_of(kinds)}\n"
    if first == last:
        return f"{head}One release is sufficient for that:\n    {row_text(rows[first - 1])}"
    return (f"{head}Two releases together do that. One of them can be correct:\n"
            f"    {row_text(rows[first - 1])}\n    {row_text(rows[last - 1])}")


class Program:
    """A Goo program that the compiler builds again for each range of releases."""

    def __init__(self, options, repo, folder):
        self.goo = options.goo
        self.path = options.program
        self.flags = list(options.goo_flag)
        self.folder = folder
        self.numbers = itertools.count(1)
        self.compile_env = dict(os.environ, GOOROOT=repo)
        self.compile_env.pop("GOO_ARC_RELEASE", None)
        self.run_env = dict(os.environ)
        self.valgrind = valgrind_command(options.sim_seed is not None)
        if options.sim_seed is not None:
            self.flags.append("--sim")
            self.run_env.update(GOO_SIM_SEED=str(options.sim_seed), GOO_SIM_TRACE_DIR=folder,
                                GOO_SIM_WORKERS="8")

    def compile(self, *arguments, env=None):
        try:
            done = subprocess.run([self.goo, *self.flags, *arguments, self.path], check=False,
                                  env=env or self.compile_env, capture_output=True, text=True,
                                  errors="replace", timeout=TIMEOUT_S)
        except subprocess.TimeoutExpired as error:
            raise NoAnswer(f"the compiler needs more than {TIMEOUT_S} s") from error
        if done.returncode != 0:
            raise NoAnswer(f"the compiler refuses the program: {done.stderr.strip()[:500]}")
        return done.stdout

    def base(self):
        """A new name for each build, because the proof builds at the same time."""
        return os.path.join(self.folder, f"build{next(self.numbers)}")

    def rows(self):
        return rows_of(self.compile("--arc-releases=list"))

    def starts_goroutines(self):
        base = self.base()
        self.compile("--emit-llvm", "-o", base)
        with open(base, encoding="utf-8", errors="replace") as file:
            return re.search(r"\bcall\b[^\n]*@goo_go\(", file.read()) is not None

    def run(self, base):
        command = [*self.valgrind, f"--log-file={base}.valgrind", base]
        try:
            done = subprocess.run(command, check=False, env=self.run_env, capture_output=True,
                                  stdin=subprocess.DEVNULL, timeout=TIMEOUT_S)
            status, stdout, stderr = done.returncode, done.stdout, done.stderr
        except subprocess.TimeoutExpired:
            status, stdout, stderr = None, b"", b""
        with open(f"{base}.valgrind", encoding="utf-8", errors="replace") as file:
            return Outcome(status, stdout, stderr.decode(errors="replace"), file.read())

    def without_arc(self):
        base = self.base()
        self.compile("-o", base, env=dict(self.compile_env, GOO_ARC_RELEASE="0"))
        return self.run(base)

    def with_releases(self, first, last):
        base = self.base()
        chosen = "none" if last < first else f"{first}..{last}"
        self.compile(f"--arc-releases={chosen}", "-o", base)
        return self.run(base)


def releases(options, repo):
    """The command. Returns the exit status."""
    options.goo = options.goo or os.path.join(repo, "bin/goo")
    # Many of the runs crash. Without this, each one can leave a vgcore file in the directory
    # of the user.
    resource.setrlimit(resource.RLIMIT_CORE, (0, resource.getrlimit(resource.RLIMIT_CORE)[1]))
    with tempfile.TemporaryDirectory(prefix="go_compare_releases.") as folder:
        program = Program(options, repo, folder)
        try:
            if options.sim_seed is None and program.starts_goroutines():
                raise NoAnswer("the program starts goroutines, so each run can be different. Give "
                               "a seed for the simulator: --sim-seed 1")
            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                good, again = pool.map(lambda _: program.without_arc(), range(2))
            check_baseline(good, again)
            rows = program.rows()
            print(f"Releases in {options.program}: {len(rows)}", flush=True)
            first, last, kinds = find(
                len(rows), lambda a, b: kinds_of_failure(program.with_releases(a, b), good))
        except AllPass:
            print("The program does not fail with all its releases")
            return ALL_PASS
        except FileNotFoundError as error:
            print(f"No answer: cannot run {error.filename}")
            return NO_ANSWER
        except NoAnswer as reason:
            print(f"No answer: {reason}")
            return NO_ANSWER
        print(report(rows, first, last, kinds))
        return FOUND
