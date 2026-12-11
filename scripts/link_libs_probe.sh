#!/usr/bin/env bash
# link-libs-probe (Makefile recipe, P3.11): the -l flag must reach the link line
# without breaking it. The negative case is the discriminating half: -lm is
# always appended, so the positive case passes even if -l is dropped. A bogus
# library MUST fail the link and the echoed link command must show it.
# Moved from the Make recipe; every assertion kept.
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
# must stay green, and a stub that breaks the behaviour under test (-l flags are dropped before the compiler runs)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="link_libs_probe --self-test"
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

    stub 'args=()
while [ $# -gt 0 ]; do
    if [ "$1" = "-l" ]; then shift 2; continue; fi
    args+=("$1"); shift
done
exec "$REAL" "${args[@]}"'
    if run; then echo "$SELF: FAIL (stayed green after: -l flags are dropped before the compiler runs)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: '-l flags are dropped before the compiler runs' turns it red"; fi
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

printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("linked") }\n' > link_libs_probe.goo
[ -s link_libs_probe.goo ] || fail "empty fixture"
"$COMPILER" link_libs_probe.goo -l m -o link_libs_probe.out >link_libs_probe.log 2>&1 \
    || { cat link_libs_probe.log; fail "compile/link failed with -l m"; }
out="$(./link_libs_probe.out)"
[ "$out" = "linked" ] || fail "got '$out', want 'linked'"

printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("nope") }\n' > link_libs_bogus.goo
rm -f link_libs_bogus.out link_libs_bogus.out.o
"$COMPILER" link_libs_bogus.goo -l totallybogus_xyz -o link_libs_bogus.out >link_libs_bogus.log 2>link_libs_bogus.err
rc=$?
[ "$rc" -ne 0 ] || fail "bogus -l linked fine -- flag not reaching linker argv"
[ "$rc" -lt 128 ] || fail "compiler stopped by a signal: exit $rc (R61(a))"
if ! grep -q -- "-ltotallybogus_xyz" link_libs_bogus.err; then
    cat link_libs_bogus.err
    fail "echoed link command missing -ltotallybogus_xyz"
fi
[ -e link_libs_bogus.out.o ] && fail "failed link left stray .o behind"
echo "link-libs-probe: PASS (positive + negative)"
