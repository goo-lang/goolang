#!/usr/bin/env python3
"""Compare the test verdicts of a cached and an uncached `bazel test` run.

Usage:
  verdict_compare.py [--labels-out FILE] <cached.json> <uncached.json>
  verdict_compare.py --classify LABEL <cached.json> <uncached.json> [RERUN.json...]
  verdict_compare.py --self-test

Both files come from `bazel test --build_event_json_file=FILE`.
"""
import json
import sys

MISSING = "MISSING"


class ToolError(Exception):
    """The input cannot give a verdict. The exit status is 2, never a PASS."""


def read_events(path):
    try:
        with open(path) as f:
            lines = [l for l in f if l.strip()]
    except OSError as exc:
        raise ToolError("cannot read %s: %s" % (path, exc))
    events = []
    for n, line in enumerate(lines, 1):
        try:
            events.append(json.loads(line))
        except ValueError as exc:
            raise ToolError("%s line %d is not JSON: %s" % (path, n, exc))
    return events


def parse(path):
    """Return (verdicts, hits). verdicts: label -> testSummary.overallStatus.
    hits: field name -> count of cache hits that the file shows."""
    verdicts = {}
    hits = {}
    metrics_seen = False

    def hit(field, n=1):
        if n:
            hits[field] = hits.get(field, 0) + n

    for ev in read_events(path):
        ident = ev.get("id", {})
        if "testSummary" in ident:
            label = ident["testSummary"]["label"]
            status = ev["testSummary"]["overallStatus"]
            old = verdicts.get(label)
            # One verdict for each label. A label built in two
            # configurations keeps both, so a difference in either shows.
            verdicts[label] = status if old in (None, status) else "%s+%s" % (old, status)
        elif "testResult" in ident:
            res = ev.get("testResult", {})
            if res.get("cachedLocally"):
                hit("testResult.cachedLocally")
            if res.get("executionInfo", {}).get("cachedRemotely"):
                hit("testResult.executionInfo.cachedRemotely")
        elif "buildMetrics" in ident:
            metrics_seen = True
            summary = ev.get("buildMetrics", {}).get("actionSummary", {})
            hit("buildMetrics.actionSummary.actionCacheStatistics.hits",
                summary.get("actionCacheStatistics", {}).get("hits", 0))
            for r in summary.get("runnerCount", []):
                if "cache hit" in r.get("name", ""):
                    hit("buildMetrics.actionSummary.runnerCount[%s]" % r["name"],
                        r.get("count", 0))
    if not verdicts:
        raise ToolError("%s holds no testSummary event: an empty verdict list is "
                        "a tool failure, not a PASS" % path)
    # Without buildMetrics the action and disk cache hits cannot be counted,
    # and an incomplete "uncached" file would pass the hit check unproved.
    if not metrics_seen:
        raise ToolError("%s holds no buildMetrics event: the file is incomplete, "
                        "so its cache hits cannot be counted" % path)
    return verdicts, hits


def describe_hits(hits):
    return ", ".join("%s=%d" % kv for kv in sorted(hits.items()))


def compare(cached_path, uncached_path, labels_out=None):
    cv, ch = parse(cached_path)
    uv, uh = parse(uncached_path)
    print("cached file: %d hits%s" % (sum(ch.values()), " (%s)" % describe_hits(ch) if ch else ""))
    print("uncached file: %d hits%s" % (sum(uh.values()), " (%s)" % describe_hits(uh) if uh else ""))
    rc = 0
    differing = []
    for label in sorted(set(cv) | set(uv)):
        a, b = cv.get(label, MISSING), uv.get(label, MISSING)
        if a != b:
            differing.append(label)
            print("differ: %s cached=%s uncached=%s" % (label, a, b))
    if differing:
        rc = 1
    else:
        print("verdicts agree: %d labels" % len(cv))
    if uh:
        rc = 1
        print("uncached file is not uncached: %s" % describe_hits(uh))
    if labels_out is not None:
        with open(labels_out, "w") as f:
            f.write("".join(l + "\n" for l in differing))
    return rc


def classify(label, cached_path, uncached_path, rerun_paths):
    if not rerun_paths:
        raise ToolError("--classify needs at least one rerun file")
    cached = parse(cached_path)[0].get(label, MISSING)
    uncached = [parse(p)[0].get(label, MISSING) for p in [uncached_path] + rerun_paths]
    if cached == uncached[0] and all(u == cached for u in uncached):
        raise ToolError("%s does not differ: cached=%s uncached=%s" % (label, cached, uncached))
    if len(set(uncached)) == 1 and uncached[0] != cached:
        print("STALE")
    else:
        print("FLAKE")
    return 0


def main(argv):
    args = list(argv)
    labels_out = None
    try:
        if args[:1] == ["--classify"]:
            if len(args) < 4:
                raise ToolError("usage: --classify LABEL CACHED UNCACHED [RERUN...]")
            return classify(args[1], args[2], args[3], args[4:])
        if args[:1] == ["--labels-out"]:
            if len(args) < 2:
                raise ToolError("--labels-out needs a file")
            labels_out = args[1]
            args = args[2:]
        if len(args) != 2:
            raise ToolError("usage: verdict_compare.py [--labels-out FILE] CACHED UNCACHED")
        return compare(args[0], args[1], labels_out)
    except ToolError as exc:
        print("verdict_compare: error: %s" % exc, file=sys.stderr)
        return 2


def self_test():
    import contextlib
    import io
    import json
    import os
    import tempfile

    here = os.path.dirname(os.path.abspath(__file__))
    fx = os.path.join(here, "verdict_compare_fixtures")
    cached_disk = os.path.join(fx, "cached_disk_hit.json")
    cached_local = os.path.join(fx, "cached_local_hit.json")
    uncached = os.path.join(fx, "uncached.json")
    la = "//tools:gen_probe_targets_test"
    lb = "//tools:run_probe_selftest"
    failures = []

    def run(args):
        out = io.StringIO()
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                rc = main(args)
        except Exception as exc:  # a crash is a failed case, never a pass
            return 99, "crash: %r" % (exc,)
        return rc, out.getvalue()

    def check(name, cond, detail=""):
        print("%s: %s" % ("ok" if cond else "FAIL", name))
        if not cond:
            failures.append(name)
            print("   " + detail.replace("\n", "\n   "))

    tmp = tempfile.mkdtemp(prefix="verdict_compare_")

    def events(path):
        with open(path) as f:
            return [json.loads(l) for l in f if l.strip()]

    def write(name, evs):
        p = os.path.join(tmp, name)
        with open(p, "w") as f:
            for e in evs:
                f.write(json.dumps(e) + "\n")
        return p

    # 1. equal verdicts, cached file has hits, uncached has none.
    rc, out = run([cached_disk, uncached])
    check("equal verdicts exit 0", rc == 0, out)
    check("cached hit count is printed and above 0",
          any(l.startswith("cached file: ") and " 0 hits" not in l and "hits" in l
              for l in out.splitlines()), out)
    check("uncached hit count is printed as 0", "uncached file: 0 hits" in out, out)
    rc, out = run([cached_local, uncached])
    check("equal verdicts exit 0 (local cache fixture)", rc == 0, out)

    # 2. one differing verdict.
    evs = events(uncached)
    for e in evs:
        if "testSummary" in e and e["id"]["testSummary"]["label"] == lb:
            e["testSummary"]["overallStatus"] = "FAILED"
    p = write("diff.json", evs)
    rc, out = run([cached_disk, p])
    check("one differing verdict exits 1", rc == 1, out)
    check("difference names the label and both verdicts",
          lb in out and "PASSED" in out and "FAILED" in out, out)
    check("the equal label is not named as different",
          not any(la in l and "differ" in l for l in out.splitlines()), out)

    # 3. empty verdict list in either file.
    empty = os.path.join(tmp, "empty.json")
    open(empty, "w").close()
    rc, out = run([empty, uncached])
    check("empty cached file exits 2", rc == 2, out)
    rc, out = run([cached_disk, empty])
    check("empty uncached file exits 2", rc == 2, out)
    rc, out = run([cached_disk, os.path.join(tmp, "absent.json")])
    check("missing file exits 2", rc == 2, out)
    junk = os.path.join(tmp, "junk.json")
    with open(junk, "w") as f:
        f.write("not json\n")
    rc, out = run([cached_disk, junk])
    check("unparseable file exits 2", rc == 2, out)

    # 4. a cache hit in the uncached file.
    rc, out = run([cached_disk, cached_local])
    check("cachedLocally in the uncached file exits 1", rc == 1 and "cachedLocally" in out, out)
    rc, out = run([cached_disk, cached_disk])
    check("cachedRemotely in the uncached file exits 1",
          rc == 1 and "cachedRemotely" in out, out)
    evs = events(uncached)
    for e in evs:
        if "buildMetrics" in e:
            e["buildMetrics"]["actionSummary"].setdefault(
                "actionCacheStatistics", {})["hits"] = 3
    p = write("achit.json", evs)
    rc, out = run([cached_disk, p])
    check("an action cache hit exits 1 and names the field",
          rc == 1 and "actionCacheStatistics.hits" in out, out)
    evs = events(uncached)
    for e in evs:
        if "buildMetrics" in e:
            e["buildMetrics"]["actionSummary"]["runnerCount"].append(
                {"name": "remote cache hit", "count": 2, "execKind": "Remote"})
    p = write("runner.json", evs)
    rc, out = run([cached_disk, p])
    check("a runnerCount cache hit exits 1 and names the field",
          rc == 1 and "runnerCount" in out and "remote cache hit" in out, out)
    # A verdict difference and a hit in one run: both reported, still exit 1.
    rc, out = run([cached_disk, cached_local])
    check("hit check does not hide the verdict result", "verdicts agree" in out, out)

    # 5. a label in one file only.
    evs = [e for e in events(uncached)
           if lb not in json.dumps(e["id"])]
    p = write("onlyone.json", evs)
    rc, out = run([cached_disk, p])
    check("a label in one file only exits 1 and names it",
          rc == 1 and lb in out and "MISSING" in out, out)

    # 6. --labels-out and --classify.
    lo = os.path.join(tmp, "labels.txt")
    diff = os.path.join(tmp, "diff.json")
    rc, out = run(["--labels-out", lo, cached_disk, diff])
    check("--labels-out lists the differing label",
          rc == 1 and open(lo).read().split() == [lb], out)
    rc, out = run(["--labels-out", lo, cached_disk, uncached])
    check("--labels-out is empty when verdicts agree",
          rc == 0 and open(lo).read() == "", out)
    rc, out = run(["--classify", lb, cached_disk, diff, diff, diff])
    check("three agreeing uncached results are STALE", rc == 0 and out.strip() == "STALE", out)
    rc, out = run(["--classify", lb, cached_disk, diff, diff, uncached])
    check("disagreeing uncached results are FLAKE", rc == 0 and out.strip() == "FLAKE", out)
    rc, out = run(["--classify", lb, cached_disk, uncached, uncached, uncached])
    check("uncached results equal to the cached one exit 2", rc == 2, out)
    rc, out = run(["--classify", lb, cached_disk, diff])
    check("--classify with no rerun exits 2", rc == 2, out)

    # 7. An incomplete file. The hit count is the only proof that the
    # "uncached" file is uncached, and buildMetrics carries most of it: a file
    # without that event would show 0 hits with no evidence.
    evs = [e for e in events(uncached) if "buildMetrics" not in e["id"]]
    p = write("nometrics.json", evs)
    rc, out = run([cached_disk, p])
    check("an uncached file with no buildMetrics exits 2 and names it",
          rc == 2 and "buildMetrics" in out, out)
    rc, out = run([p, uncached])
    check("a cached file with no buildMetrics exits 2", rc == 2, out)
    with open(uncached) as f:
        text = f.read().rstrip("\n")
    p = os.path.join(tmp, "truncated.json")
    with open(p, "w") as f:
        f.write(text[: len(text) - 10])  # the last event loses its end
    rc, out = run([cached_disk, p])
    check("a truncated last line exits 2", rc == 2 and "not JSON" in out, out)

    if failures:
        print("self-test: %d FAILED" % len(failures))
        return 1
    print("self-test: PASS")
    return 0


if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(self_test())
    sys.exit(main(sys.argv[1:]))
