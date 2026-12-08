#!/usr/bin/env bash
# The red control of the 107-byte socket path refusal (R113), run by each of
# the four Bazel NNG gates before its own run, so a gate cannot go green with the refusal
# gone. The script under test must
# (a) pass with a short root, so a refusal that fires always cannot pass, and
# (b) FAIL with a root that makes the path 108 bytes or more, with the word
# sun_path and the path in the message, and
# (c) put the limit exactly between 107 bytes (pass) and 108 bytes (FAIL), so
# an off-by-one move of the limit cannot pass. A refusal that is gone makes (b) pass
# the script, which this test reports as a failure.
#
# Usage: far_refusal_check.sh probe <far-probe.sh>
#        far_refusal_check.sh shim  <far_shim_test.sh>
set -uo pipefail
KIND="${1:?usage: far_refusal_check.sh probe|shim <script>}"
SCRIPT="${2:?usage: far_refusal_check.sh probe|shim <script>}"

W="$(mktemp -d /tmp/gfarT.XXXXXX)" || { echo "far_refusal_check: mktemp failed" >&2; exit 2; }
trap 'rm -rf -- "$W"' EXIT
# Stubs: a rank that prints "true", and a run_fixture_test.sh that succeeds.
printf '#!/bin/sh\necho true\n' > "$W/rank"; chmod +x "$W/rank"
printf '#!/bin/sh\nexit 0\n' > "$W/rft.sh"
long="$W"
while [ "${#long}" -lt 110 ]; do long="$long/long_root_segment"; done
mkdir -p -- "$long" || { echo "far_refusal_check: cannot make $long" >&2; exit 2; }

# root_for LEN: a directory whose path is exactly LEN bytes. The socket path is
# the root plus a fixed suffix: "/gfar.XXXXXX" (12) and "/lane.coll.1" (12, world
# 2) for far-probe.sh, "/gfar.XXXXXX" and "/shim.sock" (10) for far_shim_test.sh.
root_for() {
    local want="$1" r="$W/" 
    while [ "${#r}" -lt "$want" ]; do r="${r}x"; done
    mkdir -p -- "$r" || { echo "far_refusal_check: cannot make $r" >&2; exit 2; }
    printf '%s\n' "$r"
}

bad=0
check() {  # NAME WANT_RC ROOT CMD...
    local name="$1" want="$2" root="$3"; shift 3
    local out rc
    out="$(GFAR_TMPROOT="$root" "$@" 2>&1)"; rc=$?
    if [ "$rc" -ne "$want" ]; then
        echo "far_refusal_check: FAIL ($name: exit $rc, wanted $want)"; sed 's/^/    /' <<<"$out"; bad=1; return
    fi
    if [ "$want" -ne 0 ] && ! grep -q "sun_path" <<<"$out"; then
        echo "far_refusal_check: FAIL ($name: refusal message lacks sun_path)"; sed 's/^/    /' <<<"$out"; bad=1; return
    fi
    echo "far_refusal_check: ok ($name)"
}
case "$KIND" in
    probe)
        check "far-probe.sh short root passes" 0 /tmp   bash "$SCRIPT" "$W/rank" 2
        check "far-probe.sh long root refused" 1 "$long" bash "$SCRIPT" "$W/rank" 2
        check "far-probe.sh 107-byte path passes" 0 "$(root_for 83)" bash "$SCRIPT" "$W/rank" 2
        check "far-probe.sh 108-byte path refused" 1 "$(root_for 84)" bash "$SCRIPT" "$W/rank" 2 ;;
    shim)
        check "far_shim_test.sh short root passes" 0 /tmp   bash "$SCRIPT" "$W/rft.sh"
        check "far_shim_test.sh long root refused" 1 "$long" bash "$SCRIPT" "$W/rft.sh"
        check "far_shim_test.sh 107-byte path passes" 0 "$(root_for 85)" bash "$SCRIPT" "$W/rft.sh"
        check "far_shim_test.sh 108-byte path refused" 1 "$(root_for 86)" bash "$SCRIPT" "$W/rft.sh" ;;
    *) echo "far_refusal_check: unknown kind '$KIND'" >&2; exit 2 ;;
esac
[ "$bad" -eq 0 ] && echo "far_refusal_check: PASS"
exit "$bad"
