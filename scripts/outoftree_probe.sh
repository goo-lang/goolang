#!/usr/bin/env bash
# outoftree-probe (Makefile recipe, port-unblockers #1): goostd resolution
# (GOOROOT) must be cwd-independent. A program with `import "strings"` is
# compiled from a directory that is not the repo root, in two passes:
#   pass 1: GOOROOT is empty, so the compiler must find goostd next to its own
#           executable (<exe-dir>/../goostd, the dev-tree layout);
#   pass 2: GOOROOT names the root that holds goostd/ (the env override).
# See src/package/import_resolver.c: goo_gooroot_dir().
#
# Moved from the Make recipe. Every assertion is kept:
#   - each pass compiles with exit 0 (the recipe: `rc -ne 0` is a FAIL);
#   - each pass prints "3" ($(...) drops trailing newlines, as the recipe's
#     own comparison did).
# One addition: the program must exit 0 (the recipe read only the output).
#
# Under make, bin/goo sits beside goostd/, so the recipe ran the binary in
# place. Under Bazel the compiler sits in runfiles, where no goostd/ is its
# sibling. Pass 1 therefore builds the dev-tree layout in a scratch directory:
# a COPY of the compiler (never a symlink: the compiler reads /proc/self/exe,
# which resolves a symlink to the real file) in <scratch>/bin, and a symlink
# <scratch>/goostd to the stdlib in runfiles.
#
# --self-test proves THIS script can go red. A stub compiler that passes the
# work to the real one must stay green (the control), and a stub that breaks
# one thing the probe checks must turn the script red. Without the control, a
# broken harness reads as success.
#
# usage: outoftree_probe.sh [--self-test] [PROG.goo]
#        (COMPILER and GOO_RUNTIME in the env)
set -u

fail() { echo "outoftree-probe: FAIL ($1)"; exit 1; }

# Under Bazel $0 is the test wrapper (tests/probes/outoftree_probe), so the
# root of the runfiles comes from TEST_SRCDIR. Under make it is above scripts/.
if [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
# Both paths are used after a cd, so a relative one (a Bazel rootpath) would break.
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
GOO_RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
[ -r "$GOO_RUNTIME" ] || fail "runtime archive not found at $GOO_RUNTIME"
GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
export GOO_RUNTIME
[ -d "$ROOT/goostd" ] || fail "no goostd/ under $ROOT"

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then SELF_TEST=1; shift; fi
PROG="${1:-$ROOT/tests/probes/fixtures/outoftree-probe/prog.goo}"
[ -r "$PROG" ] || fail "fixture $PROG is not readable"
PROG="$(cd "$(dirname "$PROG")" && pwd)/$(basename "$PROG")"

if [ "$SELF_TEST" -eq 1 ]; then
    SELF="outoftree_probe --self-test"
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    REAL="$COMPILER"
    # stub BODY: a compiler that runs BODY. The probe copies it to <scratch>/bin/goo
    # for pass 1, and runs it in place for pass 2.
    stub() {
        { echo '#!/usr/bin/env bash'; echo "REAL='$REAL'"; echo "ROOT='$ROOT'"; printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    run() { COMPILER="$SW/goo" "$0" "$PROG" >"$SW/out.log" 2>&1; }

    # The stub names the stdlib root itself, so goostd is found with no help
    # from the executable path: both passes go through the real compiler.
    stub 'GOOROOT="$ROOT" exec "$REAL" "$@"'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi

    stub 'exit 1'
    if run; then echo "$SELF: FAIL (stayed green after: a compiler that always fails)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a compiler that always fails' turns it red"; fi

    # A compile that succeeds and leaves a program that prints 4, not 3.
    stub 'while [ $# -gt 0 ]; do [ "$1" = "-o" ] && out="$2"; shift; done
printf "#!/bin/sh\necho 4\n" > "$out"; chmod +x "$out"'
    if run; then echo "$SELF: FAIL (stayed green after: a program that prints 4)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a program that prints 4' turns it red"; fi

    # Pass 1 (no GOOROOT) resolves goostd, pass 2 (GOOROOT set) does not: the
    # GOOROOT env override is the only thing that differs, so this one proves
    # that pass 2 reads its own result.
    stub 'if [ -z "${GOOROOT:-}" ]; then GOOROOT="$ROOT" exec "$REAL" "$@"; fi
unset GOOROOT; exec "$REAL" "$@"'
    if run; then echo "$SELF: FAIL (stayed green after: a compiler that ignores GOOROOT)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a compiler that ignores GOOROOT' turns it red"; fi

    # Pass 1 cannot resolve goostd: the exe-relative tier is broken.
    stub 'GOOROOT=/nonexistent exec "$REAL" "$@"'
    if run; then echo "$SELF: FAIL (stayed green after: a compiler that cannot find goostd)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a compiler that cannot find goostd' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/oot.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/bin" "$W/oot"
cp "$COMPILER" "$W/bin/goo" || fail "cannot copy the compiler"
ln -s "$ROOT/goostd" "$W/goostd" || fail "cannot link goostd"
cp "$PROG" "$W/oot/prog.goo" || fail "cannot copy the fixture"
# The scratch cwd must hold no goostd/, or the cwd fallback would hide the tier under test.
[ ! -e "$W/oot/goostd" ] || fail "scratch cwd holds a goostd"

echo "--- pass 1: dev-tree exe-relative resolution (no GOOROOT) ---"
( cd "$W/oot" && GOOROOT="" "$W/bin/goo" prog.goo -o prog.out 2>prog.err )
rc=$?
if [ "$rc" -ne 0 ]; then cat "$W/oot/prog.err"; fail "exe-relative compile rc=$rc"; fi
"$W/oot/prog.out" >"$W/oot/prog.stdout"; rc=$?
[ "$rc" -eq 0 ] || fail "exe-relative program exited $rc"
out="$(cat "$W/oot/prog.stdout")"
[ "$out" = "3" ] || fail "exe-relative got '$out' want 3"
echo "outoftree-probe: PASS (exe-relative)"

echo "--- pass 2: GOOROOT env override (set to the root that holds goostd/) ---"
# The runfiles compiler is used here, not the copy. Its executable has no
# goostd/ beside it, so only the env var can resolve the import.
( cd "$W/oot" && GOOROOT="$ROOT" "$COMPILER" prog.goo -o prog_env.out 2>prog_env.err )
rc=$?
if [ "$rc" -ne 0 ]; then cat "$W/oot/prog_env.err"; fail "GOOROOT-env compile rc=$rc"; fi
"$W/oot/prog_env.out" >"$W/oot/prog_env.stdout"; rc=$?
[ "$rc" -eq 0 ] || fail "GOOROOT-env program exited $rc"
out="$(cat "$W/oot/prog_env.stdout")"
[ "$out" = "3" ] || fail "GOOROOT env got '$out' want 3"
echo "outoftree-probe: PASS (GOOROOT env)"
