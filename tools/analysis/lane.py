#!/usr/bin/env python3
"""lane.py -- one analyser lane over one source file (gcc, clang-tidy), or
over the whole compile database (cppcheck), as a Bazel action.

tools/analysis.bzl runs this tool. Each lane reproduces a lane of
scripts/analyzer_lanes_probe.sh: the same tool, the same flags, the same
output key, the same SARIF.

    lane.py gcc      --gcc PATH --tool-id-file F --file MAKE_PATH --out SARIF --inputs @LIST [--map S=M ...] -- FLAGS
    lane.py tidy     --tidy PATH --resource-dir DIR --checks CHECKS --file MAKE_PATH
                     --out SARIF --inputs @LIST [--map S=M ...] -- FLAGS
    lane.py cppcheck --db DB --tool-id-file F --out-dir DIR --jobs N --inputs @LIST [--map S=M ...]
    lane.py tool-id  --gcc PATH      print the tool identity (see below)

THE TOOL IDENTITY. gcc and cppcheck are host tools: neither is a declared input,
so Bazel does not hash them, and a cached SARIF from an upgraded tool would
give a PASS that an uncached run could not give. Each gcc and cppcheck action
therefore reads the identity from a FILE, --tool-id-file, an input of those
actions only (tools/analysis.bzl, "THE TOOL IDENTITY"). The file holds the value
of GOO_ANALYSIS_FP, which comes in through --repo_env and so is in no other
action key. The value is
`gcc=<first line of gcc --version> sha256:<hash of the binary>;cppcheck=<the
same for cppcheck>;`, which `lane.py tool-id` prints. The hash is there because
a package revision can change the binary and keep the version line. The gcc and
cppcheck lanes check that the value names the tool they run, so a stale or
invented value stops the action and cannot give a cached PASS. An empty file
stops every lane. The value holds no kernel version and nothing else that
differs between two CI runners, so CI keeps its disk cache.
clang-tidy needs no such value: it is a declared input from the pinned LLVM.

THE STAGE. Each lane runs in a private directory that holds a symbolic link
for each declared input, at the input's execution-root path. A generated
input whose short path is in a --map pair is ALSO written at its Make path,
with every occurrence of its execution-root path (and of the include guard
that bison derives from that path) replaced by the Make path. The bison
output //src/parser/gen:parser.tab.c then appears at src/parser/parser.tab.c,
byte for byte the file that `make` writes there, so:

  - the gcc and clang-tidy findings in it carry the path that the findings
    baseline and docs/misra/findings-suppressions.tsv use;
  - the three all-ID Bison entries of docs/misra/misra-suppressions.txt match
    it in the cppcheck lane, as they do in Make;
  - #include "parser.tab.h" from src/parser/*.c finds the staged header first,
    as in Make (the includer's own directory comes first).

Two other ways were possible. Rewriting the paths in the results afterwards
leaves the cppcheck suppression list unmatched, so cppcheck reports the
generated file. Writing into the execution root itself writes into the
source tree when an action runs without a sandbox. The stage needs neither.
The tool also sees only the declared inputs and the host system directories,
in every spawn strategy.

THE OUTPUT. gcc writes run-specific values into its SARIF: the cc1 command
line with a temporary file name, the working directory, and the stage path
as the PWD base. They are replaced by fixed values, so the same input gives
the same bytes. tools/sarif_merge.py reads none of them.

Exit status: 0 when the tool ran and the output exists. Any other case is a
non-zero exit with the reason on stderr, so Bazel fails the action and no
lane output exists. A missing lane output is a FAIL (analyzer_lanes_probe.sh).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FIXED_ROOT = "file:///goo-analysis-root/"
BAZEL_OUT_RE = re.compile(r"^bazel-out/[^/]+/bin/")
GCC_ANALYZER_FLAGS = ["-Wall", "-Wextra", "-Wpedantic", "-fanalyzer",
                      "-fdiagnostics-format=sarif-file"]


IDENTITY_VAR = "GOO_ANALYSIS_FP"
# The PATH of a Bazel action (use_default_shell_env). `tool-id` runs in the
# caller's shell, so it uses this PATH to find the same cppcheck the action will.
ACTION_PATH = "/bin:/usr/bin:/usr/local/bin"


def die(msg):
    sys.stderr.write("lane.py: %s\n" % msg)
    sys.exit(1)


def find_tool(command, path):
    exe = command if os.path.isabs(command) else shutil.which(command, path=path)
    if not exe or not os.access(exe, os.X_OK):
        die("tool identity: %s is not installed (PATH=%s)" % (command, path))
    return exe


def binary_hash(exe):
    """sha256 of the file that `exe` resolves to. A package revision can change
    the bytes and keep the version line (`Cppcheck 2.13.0`)."""
    h = hashlib.sha256()
    with open(os.path.realpath(exe), "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def version_line(command, path):
    """The first line of `<command> --version`, found on `path`, and the hash
    of the binary: `<line> sha256:<hex>`."""
    exe = find_tool(command, path)
    env = dict(os.environ, PATH=path, LC_ALL="C")
    r = subprocess.run([exe, "--version"], capture_output=True, text=True, env=env)
    lines = r.stdout.splitlines()
    if r.returncode != 0 or not lines or not lines[0].strip():
        die("tool identity: `%s --version` gave no version line (exit %d)" % (exe, r.returncode))
    return "%s sha256:%s" % (lines[0].strip(), binary_hash(exe))


def tool_id(gcc, path=ACTION_PATH):
    return "gcc=%s;cppcheck=%s;" % (version_line(gcc, path), version_line("cppcheck", path))


def check_identity(tools, id_file):
    """Stop unless the file `id_file` names the version line of each tool in
    `tools` ({name: command}), as `tool-id` prints it."""
    with open(id_file, encoding="utf-8") as f:
        fp = f.read().strip()
    if not fp:
        die("tool identity: %s is empty, so %s was not set. The key of this action must "
            "hold the version of gcc and cppcheck. Build through tools/bazel_local.sh, or "
            "pass --repo_env=%s=\"$(python3 tools/analysis/lane.py tool-id --gcc /usr/bin/gcc-14)\""
            % (id_file, IDENTITY_VAR, IDENTITY_VAR))
    for name, command in sorted(tools.items()):
        want = "%s=%s;" % (name, version_line(command, os.environ.get("PATH", ACTION_PATH)))
        if want not in fp:
            die("tool identity: %s is %r, but %s=%r does not name it. The identity is "
                "stale or from another machine: set it again with `lane.py tool-id`."
                % (name, want, IDENTITY_VAR, fp))


def read_inputs(spec):
    if not spec.startswith("@"):
        die("--inputs takes @<file>, got %r" % spec)
    with open(spec[1:], encoding="utf-8") as f:
        return [line.rstrip("\n") for line in f if line.strip()]


def parse_map(pairs):
    out = {}
    for p in pairs or []:
        short, _, make = p.partition("=")
        if not short or not make:
            die("--map takes <short path>=<make path>, got %r" % p)
        out[short] = make
    return out


def guard_token(path):
    """The part of bison's include guard that comes from the output path:
    YY_YY_<this>_INCLUDED, the path upper-cased with every other byte as _."""
    return re.sub(r"[^A-Z0-9]", "_", path.upper())


def stage(inputs, gen_map, root):
    """Link every input into root at its own path. Write each mapped
    generated input again at its Make path, with its own path rewritten.
    Returns {exec path: make path} for the staged copies."""
    staged = {}
    for path in inputs:
        if os.path.isabs(path) or ".." in path.split("/"):
            die("input path is not execution-root relative: %s" % path)
        dst = os.path.join(root, path)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if not os.path.lexists(dst):
            os.symlink(os.path.abspath(path), dst)
        short = BAZEL_OUT_RE.sub("", path)
        if short == path or short not in gen_map:
            continue
        make = gen_map[short]
        with open(path, encoding="utf-8") as f:
            text = f.read()
        text = text.replace(path, make).replace(guard_token(path), guard_token(make))
        if path in text:
            die("the staged copy of %s still names its execution-root path" % path)
        mdst = os.path.join(root, make)
        if os.path.lexists(mdst):
            die("two inputs map to the Make path %s" % make)
        os.makedirs(os.path.dirname(mdst), exist_ok=True)
        with open(mdst, "w", encoding="utf-8") as f:
            f.write(text)
        staged[path] = make
    return staged


def leak_context(text, root):
    """The first line of `text` that names `root`, for the error message."""
    for line in text.splitlines():
        if root in line:
            return line.strip()[:400]
    return "(no line)"


def normalise_gcc_sarif(doc, root):
    """Replace the run-specific values of a gcc SARIF log with fixed ones."""
    root_uri = "file://" + root.rstrip("/") + "/"
    for run in doc.get("runs", []):
        for inv in run.get("invocations", []):
            for k in ("arguments", "commandLine", "workingDirectory", "startTimeUtc",
                      "endTimeUtc", "processId", "machine", "account"):
                inv.pop(k, None)
        for base in run.get("originalUriBaseIds", {}).values():
            if base.get("uri", "").startswith(root_uri):
                base["uri"] = FIXED_ROOT + base["uri"][len(root_uri):]
    text = json.dumps(doc, indent=1, sort_keys=True)
    if root in text:
        die("the gcc SARIF still holds the stage path %s, for example: %s" % (root, leak_context(text, root)))
    return text


def lane_gcc(a, root, staged):
    key = a.file.replace("/", "__")
    ext = os.path.splitext(a.file)[1] or ".c"
    stem = key[: -len(ext)] if key.endswith(ext) else key
    objs = os.path.join(root, ".objs")
    os.makedirs(objs, exist_ok=True)
    obj = os.path.join(objs, stem + ".o")
    # gcc 15 and later write <key>.sarif beside the object; gcc 14 writes it in
    # the working directory. analyzer_lanes_probe.sh reads both places.
    candidates = [os.path.join(objs, key + ".sarif"), os.path.join(root, key + ".sarif")]
    cmd = [a.gcc] + a.flags + ["-c", a.file, "-o", obj] + GCC_ANALYZER_FLAGS
    env = dict(os.environ, CCACHE_DISABLE="1")
    r = subprocess.run(cmd, cwd=root, capture_output=True, text=True, env=env)
    if r.returncode != 0:
        die("gcc lane: %s failed (rc=%d): %s\ncommand: %s"
            % (a.file, r.returncode, r.stderr[-3000:], " ".join(cmd)))
    found = [c for c in candidates if os.path.isfile(c)]
    if not found:
        die("gcc lane: no SARIF at %s" % " or ".join(candidates))
    with open(found[0], encoding="utf-8") as f:
        doc = json.load(f)
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(normalise_gcc_sarif(doc, root))
        f.write("\n")


def lane_tidy(a, root, staged):
    sys.path.insert(0, os.path.dirname(HERE))
    import clang_tidy_to_sarif  # tools/clang_tidy_to_sarif.py, a declared input

    tidy = os.path.abspath(a.tidy)
    v = subprocess.run([tidy, "--version"], capture_output=True, text=True)
    m = re.search(r"LLVM version\s+(\S+)", v.stdout)
    if v.returncode != 0 or not m:
        die("tidy lane: cannot read the version of %s: %s" % (tidy, v.stderr))
    cmd = [tidy, "-checks=" + a.checks, a.file, "--",
           "-resource-dir", os.path.abspath(a.resource_dir)] + a.flags
    r = subprocess.run(cmd, cwd=root, capture_output=True, text=True)
    # A file given after `--` (a fixed compile database) is made absolute, so
    # clang-tidy names the stage in every diagnostic. The Make lane reads a
    # database whose directory is the repository root and prints "src/...".
    text = r.stdout + r.stderr
    for prefix in sorted({root, os.path.realpath(root)}, key=len, reverse=True):
        text = text.replace(prefix + "/", "")
    if root in text or os.path.realpath(root) in text:
        die("tidy lane: the output still names the stage %s" % root)
    txt = os.path.join(root, ".tidy.txt")
    with open(txt, "w", encoding="utf-8") as f:
        f.write(text)
    # clang-tidy exits non-zero on a compile ERROR in the unit, not on a
    # warning. analyzer_lanes_probe.sh counts that as a lane failure.
    if r.returncode != 0:
        die("tidy lane: %s failed (rc=%d):\n%s" % (a.file, r.returncode, (r.stdout + r.stderr)[-3000:]))
    doc = clang_tidy_to_sarif.convert([txt], m.group(1))
    with open(a.out, "w", encoding="utf-8") as f:
        json.dump(doc, f, indent=1, sort_keys=True)
        f.write("\n")


def lane_cppcheck(a, root, staged):
    out_dir = os.path.abspath(a.out_dir)
    work = os.path.join(root, ".cppcheck")
    db = os.path.join(root, "compile_commands.json")
    shutil.copyfile(a.db, db)
    # The SAME function the Make lane runs (scripts/analyzer_lanes_probe.sh,
    # run_cppcheck_lane), so the flags and the conversion cannot drift. It
    # exits 1 when its verdict is red; the verdict belongs to the test that
    # reads the summary, so only a missing summary or SARIF fails here.
    r = subprocess.run(["bash", "scripts/analyzer_lanes_probe.sh", "--cppcheck-lane",
                        "compile_commands.json", work, str(a.jobs)],
                       cwd=root, capture_output=True, text=True)
    summary = [l for l in r.stdout.splitlines() if l.startswith("CPPCHECK_")]
    if r.returncode not in (0, 1) or not any(l.startswith("CPPCHECK_SUMMARY ") for l in summary):
        die("cppcheck lane: no CPPCHECK_SUMMARY line (rc=%d):\n%s%s"
            % (r.returncode, r.stdout[-3000:], r.stderr[-3000:]))
    sarif = os.path.join(work, "cppcheck.sarif")
    if not os.path.isfile(sarif):
        die("cppcheck lane: no SARIF at %s" % sarif)
    with open(sarif, encoding="utf-8") as f:
        text = f.read()
    if root in text:
        die("the cppcheck SARIF holds the stage path %s, for example: %s" % (root, leak_context(text, root)))
    with open(os.path.join(out_dir, "cppcheck.sarif"), "w", encoding="utf-8") as f:
        f.write(text)
    log = os.path.join(work, "cppcheck-run.log")
    with open(log, encoding="utf-8") as f:
        log_text = f.read().replace(root + "/", "").replace(root, ".")
    with open(os.path.join(out_dir, "cppcheck-run.log"), "w", encoding="utf-8") as f:
        f.write(log_text)
    with open(os.path.join(out_dir, "cppcheck-summary.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(l.replace(root + "/", "") for l in summary) + "\n")
    for make in sorted(staged.values()):
        dst = os.path.join(out_dir, "make_paths", make)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(root, make), dst)


def main(argv):
    p = argparse.ArgumentParser(prog="lane.py")
    sub = p.add_subparsers(dest="lane", required=True)
    for name in ("gcc", "tidy", "cppcheck"):
        s = sub.add_parser(name)
        s.add_argument("--inputs", required=True)
        s.add_argument("--map", action="append")
        if name in ("gcc", "tidy"):
            s.add_argument("--file", required=True)
            s.add_argument("--out", required=True)
            s.add_argument("flags", nargs="*")
        if name == "gcc":
            s.add_argument("--gcc", required=True)
            s.add_argument("--tool-id-file", required=True)
        if name == "tidy":
            s.add_argument("--tidy", required=True)
            s.add_argument("--resource-dir", required=True)
            s.add_argument("--checks", required=True)
        if name == "cppcheck":
            s.add_argument("--db", required=True)
            s.add_argument("--tool-id-file", required=True)
            s.add_argument("--out-dir", required=True)
            s.add_argument("--jobs", type=int, default=1)
    t = sub.add_parser("tool-id")
    t.add_argument("--gcc", required=True)
    a = p.parse_args(argv)
    if a.lane == "tool-id":
        print(tool_id(a.gcc))
        return 0
    if a.lane in ("gcc", "cppcheck"):
        check_identity({"gcc": a.gcc} if a.lane == "gcc" else {"cppcheck": "cppcheck"},
                       a.tool_id_file)
    if a.lane in ("gcc", "tidy"):
        a.out = os.path.abspath(a.out)
    inputs = read_inputs(a.inputs)
    gen_map = parse_map(a.map)
    root = tempfile.mkdtemp(prefix="goo-lane-")
    try:
        staged = stage(inputs, gen_map, root)
        if a.lane in ("gcc", "tidy") and not os.path.isfile(os.path.join(root, a.file)):
            die("%s is not in the stage: it is not a declared input" % a.file)
        if a.lane == "cppcheck" and sorted(staged.values()) != sorted(gen_map.values()):
            die("cppcheck lane: staged %s, want every Make path of --map %s"
                % (sorted(staged.values()), sorted(gen_map.values())))
        {"gcc": lane_gcc, "tidy": lane_tidy, "cppcheck": lane_cppcheck}[a.lane](a, root, staged)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
