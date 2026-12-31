#!/usr/bin/env bash
# link-cleanup-probe (Makefile recipe, P0-4): a failed link must not leave a
# stray object file behind. Moved from the Make recipe; every assertion kept.
# A build also changes no file except its output (#792): the object file was
# NAME.o beside the output, so a build destroyed the user's own NAME.o.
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
    # The defect of #792, as the compiler had it.
    stub '"$REAL" "$@"; rc=$?
if [ "$rc" -eq 0 ]; then
    while [ $# -gt 0 ]; do [ "$1" = "-o" ] && rm -f "$2.o"; shift; done
fi
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: a build removes NAME.o of the user)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a build removes NAME.o of the user' turns it red"; fi

    stub '"$REAL" "$@"; rc=$?; [ -d "${TMPDIR:-}" ] && : > "$TMPDIR/goo-left.o"; exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: a build leaves a file in TMPDIR)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a build leaves a file in TMPDIR' turns it red"; fi

    # The output must not depend on the name of the temporary file.
    stub '"$REAL" "$@"; rc=$?
if [ "$rc" -eq 0 ]; then
    while [ $# -gt 0 ]; do [ "$1" = "-o" ] && echo "$$" >> "$2"; shift; done
fi
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: two builds differ)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'two builds differ' turns it red"; fi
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
# The linker also uses TMPDIR, and it must be empty after each build.
mkdir tmp || fail "no directory for the temporary files"
export TMPDIR="$W/tmp"
tmp_is_empty() { [ -z "$(ls -A tmp)" ] || fail "$1 left in TMPDIR: $(ls -A tmp)"; }
# The recipe ignores this exit status. STRICTER: the link must really fail,
# else a compiler that never links would pass vacuously (R141; green on the
# plain tree).
GOO_RUNTIME=/nonexistent/libgoo_runtime.a "$COMPILER" cleanup_probe.goo -o cleanup_probe.out 2>/dev/null
rc=$?
[ "$rc" -ne 0 ] || fail "link against a missing runtime succeeded (exit 0)"
[ "$rc" -lt 128 ] || fail "compiler stopped by a signal: exit $rc (R61(a))"
[ -e cleanup_probe.out.o ] && fail ".o left behind"
tmp_is_empty "a failed link"

# With -o and with no -o, the user has an object file with the name that the
# compiler used before #792. $1 = the name of the output, then the arguments.
build_beside_object() {
    local name="$1" dir="with_$1"; shift
    mkdir "$dir" && cp cleanup_probe.goo "$dir" && cd "$dir" || fail "$dir: cannot prepare the directory"
    echo "the object file of the user" > "$name.o"
    "$COMPILER" build cleanup_probe.goo "$@" > ../build.log 2>&1 || { cat ../build.log; fail "$dir: the build failed"; }
    [ "$(cat "$name.o" 2>&1)" = "the object file of the user" ] || fail "$dir: the build changed $name.o"
    [ -x "$name" ] || fail "$dir: no executable $name"
    [ "$(LC_ALL=C ls -A | wc -l)" -eq 3 ] || fail "$dir: the build wrote another file: $(ls -A | tr '\n' ' ')"
    cd .. || fail "cannot leave $dir"
    tmp_is_empty "$dir: a build"
}
build_beside_object app -o app
build_beside_object cleanup_probe

# Each build has a temporary file with another name, and the output is equal.
for run in one two; do
    mkdir "$run"
    "$COMPILER" build cleanup_probe.goo -o "$run/app" > build.log 2>&1 || { cat build.log; fail "$run: the build failed"; }
done
cmp one/app two/app || fail "two builds of one program differ"

# An output that cannot exist gives a message of the compiler, and none of the linker.
"$COMPILER" build cleanup_probe.goo -o absent/app > absent.log 2>&1
rc=$?
[ "$rc" -eq 1 ] || fail "the output directory is absent: exit $rc, expected 1"
[ "$(cat absent.log)" = "goo: error: cannot write absent/app: No such file or directory" ] \
    || { cat absent.log; fail "the output directory is absent: another message"; }

TMPDIR="$W/absent" "$COMPILER" build cleanup_probe.goo -o absent.out > absent.log 2>&1
rc=$?
[ "$rc" -eq 1 ] || fail "TMPDIR is absent: exit $rc, expected 1"
grep -qF "cannot create temporary file $W/absent/" absent.log || { cat absent.log; fail "TMPDIR is absent: no message with its name"; }
echo "link-cleanup-probe: PASS"
