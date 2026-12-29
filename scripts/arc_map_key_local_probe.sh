#!/usr/bin/env bash
# Does a LOCAL that is used as a map key get its release, and only then?
#
# bench/daemon/daemon.goo writes `counts[f] = counts[f] + 1` with a local, and
# that shape is 180,000 bytes per 2,000 client messages.
#
# HISTORY. ADR 0005 (2026-08-01) let the map take the buffer of `f` and free it
# with the entry. Finding H2 changed the runtime: an entry copies the bytes of a
# string key, and the owning setter then freed the original AT THE STORE. Each
# later read of the local was a use after free (issue #602), and this probe did
# not see it, because no function here read its local after the store. The map
# takes nothing from a local now. The store marks no escape, and `f` gets the
# ordinary release at the end of each pass.
#
# THE ASSERTION IS SCOPED TO `counted`. The other functions keep their local
# alive for a different reason each, and each reads the BYTES afterwards, so a
# wrong release is an invalid read or a double free rather than a silent pass.
# tests/arc_uaf/map_key_reuse.goo holds the reads after the store.
#
# Usage: scripts/arc_map_key_local_probe.sh

set -uo pipefail

# git first, because these probes are normally run from anywhere in a
# checkout. A Bazel sh_test starts with $PWD already AT the runfiles root, but
# $0 and ${BASH_SOURCE[0]} resolve to <runfiles>/_main/tests/probes/<name> --
# a symlink one directory too deep for a dirname-based fallback to find its
# way back to the root. The fallback is $PWD itself: measured, it IS the
# runfiles root there, and the repo root here.
# Resolve COMPILER BEFORE the cd below. A Bazel sh_test passes a path relative
# to the runfiles root, which is the working directory on entry; after `cd
# "$ROOT"` a relative path no longer resolves, and the probe reports "no
# bin/goo" while holding a perfectly good compiler path.
case "${COMPILER:-}" in
    "") ;;
    /*) ;;
    *) COMPILER="$PWD/$COMPILER" ;;
esac

if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$PWD"; else ROOT="$(git rev-parse --show-toplevel 2>/dev/null)" || ROOT="$PWD"; fi
[ -n "$ROOT" ] || ROOT="$PWD"
cd "$ROOT" || exit 2

# COMPILER is the contract a Bazel sh_test uses to point this probe at the
# compiler it built: bin/goo does not exist inside the sandbox. Unset, this
# behaves exactly as it did.
COMPILER="${COMPILER:-$ROOT/bin/goo}"
SRC="examples/arc_map_key_local_probe.goo"
WORK="${ARC_MAPKEY_WORKDIR:-${TEST_TMPDIR:-build}}"
fail=0

# shellcheck source=scripts/prebuilt_fixture.sh
. "$ROOT/scripts/prebuilt_fixture.sh" || exit 2
[ -f "$SRC" ] || { echo "arc-map-key-local-probe: FAIL (no $SRC)"; exit 1; }
mkdir -p "$WORK"

if ! command -v valgrind >/dev/null 2>&1; then
    # Under make, tests.yml greps verify-core.log for the SKIPPED line and
    # fails the job, so the skip is loud there. A Bazel test log is read by
    # nobody: the harness sets GOO_PROBE_NO_SKIP, and the skip is the failure.
    if [ "${GOO_PROBE_NO_SKIP:-0}" = 1 ]; then
        echo "arc-map-key-local-probe: FAIL (valgrind not found, and GOO_PROBE_NO_SKIP forbids a skip)"
        exit 1
    fi
    echo "valgrind not found — SKIPPED"
    exit 0
fi

echo "=== arc-map-key-local-probe: a local that is a map key gets its release ==="

get_fixture_bin mk_off "$WORK/arc_mk_off" "$SRC" off || exit 1
MK_OFF="$FIXTURE_BIN"
get_fixture_bin mk_on "$WORK/arc_mk_on" "$SRC" on || exit 1
MK_ON="$FIXTURE_BIN"

# Bytes and record count NOT RECLAIMED by records whose stack names `counted`.
#
# DEFINITELY *AND* INDIRECTLY LOST, and the second one is not padding. With
# GOO_ARC_RELEASE=0 the map itself leaks, so its keys are reachable from it and
# valgrind calls them INDIRECTLY lost. Releasing the map is what moves them to
# directly lost (#270). Counting only `definitely` made the control read as ZERO,
# and the probe then claimed it measured nothing.
#
# Anchored to the frame line valgrind prints for a call, so a match is a stack
# frame and never a mention elsewhere in the log.
counted_lost() {
    python3 - "$1" <<'PY'
import re, sys
text = open(sys.argv[1], errors="replace").read()
total = 0
records = 0
pending = None
for line in text.splitlines():
    line = re.sub(r"^==\d+==\s?", "", line)
    m = re.match(r"\s*([\d,]+) bytes in [\d,]+ blocks are (?:definitely|indirectly) lost", line)
    if m:
        pending = int(m.group(1).replace(",", ""))
        continue
    if pending is None:
        continue
    if re.search(r"^\s*by 0x[0-9A-Fa-f]+: goo_main\.counted \(", line):
        total += pending
        records += 1
        pending = None
    elif not line.strip():
        pending = None
print(f"{total} {records}")
PY
}

valgrind --leak-check=full --show-leak-kinds=all \
    "$MK_OFF" > "$WORK/arc_mk_off.out" 2> "$WORK/arc_mk_off.vg"
read -r lost_off recs_off <<< "$(counted_lost "$WORK/arc_mk_off.vg")"

# The control keeps TWO records, and the second one is not the keys: with no
# release at all the map's own entry nodes leak too. Releasing the map reclaims
# those, which is why the ON build below is expected to hold the keys ALONE.
if [ "${recs_off:-0}" -lt 1 ] || [ "${lost_off:-0}" -eq 0 ]; then
    echo "  FAIL: with GOO_ARC_RELEASE=0 counted leaked nothing — the probe measures nothing"
    fail=1
else
    echo "  release OFF: $lost_off bytes in $recs_off records (the keys and the map's nodes)"
fi

valgrind --leak-check=full --show-leak-kinds=all --errors-for-leak-kinds=none \
    --error-exitcode=99 \
    "$MK_ON" > "$WORK/arc_mk_on.out" 2> "$WORK/arc_mk_on.vg"
rc=$?
read -r lost_on recs_on <<< "$(counted_lost "$WORK/arc_mk_on.vg")"

# THE REFUSALS. A map that took a buffer another owner still holds shows up
# here, because every refusal function reads its local's bytes afterwards.
if [ $rc -ne 0 ] || grep -qE "Invalid read|Invalid write|Invalid free|double free" "$WORK/arc_mk_on.vg"; then
    echo "  FAIL: A MAP TOOK A BUFFER SOMEBODY ELSE STILL HOLDS (rc=$rc)"
    grep -B2 -A8 -E "Invalid read|Invalid free|double free" "$WORK/arc_mk_on.vg" | head -30
    fail=1
else
    echo "  refusals:    valgrind clean — the returned, two-map and view keys were kept"
fi

if [ "${recs_on:-9}" -ne 0 ] || [ "${lost_on:-1}" -ne 0 ]; then
    echo "  FAIL: counted still loses $lost_on bytes in $recs_on records — the local that is the key has no release"
    fail=1
else
    echo "  reclaimed:   $lost_off -> 0 bytes, each local key is released"
fi

if ! diff -q "$WORK/arc_mk_off.out" "$WORK/arc_mk_on.out" > /dev/null 2>&1; then
    echo "  FAIL: output differs between release OFF and ON"
    diff "$WORK/arc_mk_off.out" "$WORK/arc_mk_on.out" | head -10
    fail=1
else
    echo "  output:      identical with release off and on"
fi

if [ $fail -ne 0 ]; then echo "arc-map-key-local-probe: FAIL"; exit 1; fi
echo "arc-map-key-local-probe: PASS"
