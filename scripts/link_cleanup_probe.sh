#!/usr/bin/env bash
# link-cleanup-probe (Makefile recipe, P0-4): a failed link must not leave a
# stray object file behind. Moved from the Make recipe; every assertion kept.
set -u

fail() { echo "FAIL: $1"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# COMPILER is the contract a Bazel sh_test uses to point this probe at the
# compiler it built: bin/goo does not exist inside the sandbox. Unset, this
# behaves as it did under make.
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
# A relative COMPILER (a Bazel rootpath) breaks as soon as a case changes
# directory, so name it absolutely. GOO_RUNTIME gets the same treatment.
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
if [ -n "${GOO_RUNTIME:-}" ]; then
    GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
    export GOO_RUNTIME
fi
# --self-test proves THIS script can go red. A pass-through stub (the control)
# must stay green, and a stub that breaks the behaviour under test (a failed link leaves the object file behind)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="link_cleanup_probe --self-test"
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    REAL="$COMPILER"
    stub() {
        { echo '#!/usr/bin/env bash'; echo "REAL='$REAL'"; printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    run() { COMPILER="$SW/goo" "$0" >"$SW/out.log" 2>&1; }

    stub '"$REAL" "$@"'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi

    stub '"$REAL" "$@"; rc=$?
if [ "$rc" -ne 0 ]; then
    while [ $# -gt 0 ]; do [ "$1" = "-o" ] && : > "$2.o"; shift; done
fi
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: a failed link leaves the object file behind)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a failed link leaves the object file behind' turns it red"; fi

    # The stricter check: a link against a missing runtime must exit nonzero.
    # This stub runs the real compiler and then hides its failure.
    stub '"$REAL" "$@"; exit 0'
    if run; then echo "$SELF: FAIL (stayed green after: a failed link exits 0)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a failed link exits 0' turns it red"; fi
    # R61(a): a compiler stopped by a signal exits 128 or more. This stub
    # turns the real failed link into exit 139, as a crash would.
    stub '"$REAL" "$@"; rc=$?; [ "$rc" -ne 0 ] && exit 139; exit 0'
    if run; then echo "$SELF: FAIL (stayed green after: the failed link is a crash, exit 139)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'the failed link is a crash, exit 139' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"

printf 'package main\nfunc main() {}\n' > cleanup_probe.goo
[ -s cleanup_probe.goo ] || fail "empty fixture"
rm -f cleanup_probe.out.o
# The recipe ignores this exit status. STRICTER: the link must really fail,
# else a compiler that never links would pass vacuously (R141; green on the
# plain tree).
GOO_RUNTIME=/nonexistent/libgoo_runtime.a "$COMPILER" cleanup_probe.goo -o cleanup_probe.out 2>/dev/null
rc=$?
[ "$rc" -ne 0 ] || fail "link against a missing runtime succeeded (exit 0)"
[ "$rc" -lt 128 ] || fail "compiler stopped by a signal: exit $rc (R61(a))"
[ -e cleanup_probe.out.o ] && fail ".o left behind"
echo "link-cleanup-probe: PASS"
