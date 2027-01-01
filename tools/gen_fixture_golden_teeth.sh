#!/usr/bin/env bash
# gen_fixture_golden_teeth.sh: write the red controls of the family
# 'fixture probe (golden)' (tools/teeth/fixture-probe-golden/<gate>.patch).
#
# Each control changes ONE byte of the gate's own expected file (the first byte
# becomes 'X'), so the gate must go red and no other gate may. Two gates need
# a note:
#   osargs-probe       the expected file is osargs_probe_args.expected.txt,
#                      which the BUILD target names under another pattern
#   asi-gocompat-probe the suite is red when ONE case is red; the control
#                      changes the case `nosemi`
# Run from the repository root. The files a control touches must be clean. The
# patches are committed. This script is committed so a patch can be made again
# after an expected file moves.
set -euo pipefail
unset GIT_DIR GIT_WORK_TREE
cd "$(dirname "$0")/.."
# TEETH_OUT lets a check write the patches somewhere else and compare them.
OUT="${TEETH_OUT:-tools/teeth/fixture-probe-golden}"
mkdir -p "$OUT"

# The gate list and the Bazel expected file of each gate.
TOUCHED=()
flip() {  # $1 file: first byte becomes X
    local f="$1" first
    git diff --quiet -- "$f" || { echo "gen_fixture_golden_teeth: $f is not clean" >&2; exit 2; }
    TOUCHED+=("$f")
    first="$(head -c1 "$f")"
    [ -n "$first" ] || { echo "gen_fixture_golden_teeth: $f is empty" >&2; exit 2; }
    [ "$first" != X ] || { echo "gen_fixture_golden_teeth: $f starts with X" >&2; exit 2; }
    printf 'X' | dd of="$f" bs=1 count=1 conv=notrunc status=none
}
emit() {  # $1 gate: write the diff of the touched files, restore them
    git diff -- "${TOUCHED[@]}" >"$OUT/$1.patch"
    git checkout -- "${TOUCHED[@]}"
    TOUCHED=()
    [ -s "$OUT/$1.patch" ] || { echo "gen_fixture_golden_teeth: empty patch for $1" >&2; exit 2; }
}

# expected_of GATE: print the expected file path from the Bazel target.
expected_of() {
    python3 - "$1" <<'PY'
import glob, re, sys
gate = sys.argv[1].replace("-", "_")
text = "\n".join(open(f).read() for f in ["tests/probes/BUILD"] + sorted(glob.glob("tests/probes/*.bzl")))
found = re.findall(r'name = "%s",\s+src = "[^"]+",\s+expected = "([^"]+)"' % re.escape(gate), text)
if len(found) != 1:
    sys.exit("%d expected files for %s, and there must be one" % (len(found), gate))
lab = found[0]
if lab.startswith("//"):
    pkg, f = lab[2:].split(":")
    print(pkg + "/" + f)
else:
    print("tests/probes/" + lab)
PY
}

n=0
while IFS= read -r gate; do
    case "$gate" in
    asi-gocompat-probe)
        flip tests/probes/asi_gocompat/gc_nosemi.expected.txt
        ;;
    osargs-probe)
        flip tests/probes/osargs_probe_args.expected.txt
        ;;
    *)
        flip "$(expected_of "$gate")"
        ;;
    esac
    emit "$gate"
    n=$((n + 1))
done < <(awk -F'\t' '$2 == "fixture probe (golden)" {print $1}' tools/families.tsv)
echo "gen_fixture_golden_teeth: wrote $n patches in $OUT"
