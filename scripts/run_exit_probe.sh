#!/usr/bin/env bash
# run-exit-probe (Makefile recipe, P5.1): `goo -r` must propagate the child
# program exit code as its own. Moved from the Make recipe; every assertion kept.
set -u

fail() { echo "FAIL: $1"; exit 1; }

# Under Bazel $0 is the test wrapper, so the root of the runfiles comes from TEST_SRCDIR.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
# The programs import os, which has Goo source.
export GOOROOT="${GOOROOT:-$ROOT}"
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
# must stay green, and a stub that breaks the behaviour under test (goo -r drops the child exit code)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="run_exit_probe --self-test"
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
for a in "$@"; do [ "$a" = "-r" ] && [ "$rc" -ne 1 ] && exit 0; done
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: goo -r drops the child exit code)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'goo -r drops the child exit code' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"
mkdir -p run_exit_subdir

printf 'package main\nimport "os"\nfunc main() { os.Exit(7) }\n' > run_exit_probe.goo
[ -s run_exit_probe.goo ] || fail "empty fixture"
"$COMPILER" -r run_exit_probe.goo -o run_exit_subdir/run_exit_probe >run_exit_probe.log 2>&1
rc=$?
[ "$rc" -eq 7 ] || { cat run_exit_probe.log; fail "goo -r exited $rc, want 7 -- child exit code not propagated"; }

printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("ran ok") }\n' > run_exit_zero.goo
"$COMPILER" -r run_exit_zero.goo -o run_exit_zero_probe >run_exit_zero.log 2>&1
rc=$?
[ "$rc" -eq 0 ] || { cat run_exit_zero.log; fail "successful run exited $rc, want 0"; }

# absolute -o path must compile AND run (no unconditional "./" prefix)
printf 'package main\nimport "os"\nfunc main() { os.Exit(3) }\n' > run_exit_abs.goo
"$COMPILER" -r run_exit_abs.goo -o "$W/run_exit_abs_probe" >run_exit_abs.log 2>&1
rc=$?
[ "$rc" -eq 3 ] || { cat run_exit_abs.log; fail "absolute -o: goo -r exited $rc, want 3"; }

# a compile error under -r must still exit exactly 1 (never a run code)
printf 'package main\nfunc main() { this is not goo }\n' > run_exit_bad.goo
"$COMPILER" -r run_exit_bad.goo -o run_exit_bad_probe >run_exit_bad.log 2>&1
rc=$?
[ "$rc" -eq 1 ] || fail "compile error under -r exited $rc, want 1"
echo "run-exit-probe: PASS (nonzero + zero propagation, absolute -o, compile-error=1)"
