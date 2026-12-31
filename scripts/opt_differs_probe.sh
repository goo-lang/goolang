#!/usr/bin/env bash
# opt-differs-probe (Makefile recipe, P3.10): -O2 must run optimization passes
# (IR differs from -O0) and must not change program behaviour. Moved from the
# Make recipe; every assertion kept.
# A level that is not one digit from 0 to 3 is refused (#817): `-O=2` gave a
# program without optimization and no message.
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
# must stay green, and a stub that breaks the behaviour under test (-O2 is compiled as -O0)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="opt_differs_probe --self-test"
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
for a in "$@"; do [ "$a" = "-O2" ] && a="-O0"; args+=("$a"); done
exec "$REAL" "${args[@]}"'
    if run; then echo "$SELF: FAIL (stayed green after: -O2 is compiled as -O0)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: '-O2 is compiled as -O0' turns it red"; fi

    # The defect of #817: atoi reads a text that is not a number as 0.
    stub 'args=()
for a in "$@"; do case "$a" in -O[0-3]) ;; -O?*) a="-O0" ;; esac; args+=("$a"); done
exec "$REAL" "${args[@]}"'
    if run; then echo "$SELF: FAIL (stayed green after: a wrong level is compiled as -O0)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a wrong level is compiled as -O0' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"
mkdir -p opt_o0 opt_o2

printf 'package main\n\nimport "fmt"\n\nfunc sum(n int) int {\n\ttotal := 0\n\tfor i := 0; i < n; i++ {\n\t\ttotal = total + i*2 - 1\n\t}\n\treturn total\n}\n\nfunc fib(n int) int {\n\tif n < 2 {\n\t\treturn n\n\t}\n\ta := 0\n\tb := 1\n\tfor i := 2; i <= n; i++ {\n\t\tc := a + b\n\t\ta = b\n\t\tb = c\n\t}\n\treturn b\n}\n\nfunc main() {\n\tx := sum(100)\n\ty := fib(20)\n\ttotal := 0\n\tfor i := 0; i < 50; i++ {\n\t\ttotal = total + x*i - y\n\t}\n\tfmt.Println(x, y, total)\n}\n' > opt_probe.goo
[ -s opt_probe.goo ] || fail "empty fixture"

# --emit-llvm is IR-only (P5.2), so IR and binary are separate compiles.
"$COMPILER" --emit-llvm -O0 opt_probe.goo -o opt_o0/opt_probe.ll >opt_probe_o0.log 2>&1 \
    || { cat opt_probe_o0.log; fail "O0 IR compile failed"; }
"$COMPILER" --emit-llvm -O2 opt_probe.goo -o opt_o2/opt_probe.ll >opt_probe_o2.log 2>&1 \
    || { cat opt_probe_o2.log; fail "O2 IR compile failed"; }
"$COMPILER" -O0 opt_probe.goo -o opt_o0/opt_probe >>opt_probe_o0.log 2>&1 \
    || { cat opt_probe_o0.log; fail "O0 binary compile failed"; }
"$COMPILER" -O2 opt_probe.goo -o opt_o2/opt_probe >>opt_probe_o2.log 2>&1 \
    || { cat opt_probe_o2.log; fail "O2 binary compile failed"; }

[ -s opt_o0/opt_probe.ll ] || fail "O0 IR is empty"
if cmp -s opt_o0/opt_probe.ll opt_o2/opt_probe.ll; then
    fail "O2 IR identical to O0 -- optimizer not running"
fi

./opt_o0/opt_probe > opt_probe_o0.out
./opt_o2/opt_probe > opt_probe_o2.out
[ -s opt_probe_o0.out ] || fail "O0 binary printed nothing"
if ! diff -u opt_probe_o0.out opt_probe_o2.out >/dev/null; then
    diff -u opt_probe_o0.out opt_probe_o2.out
    fail "O0/O2 output mismatch -- miscompile under optimization"
fi

# The other forms of a level. The file has the same name in each directory,
# because the IR contains it.
mkdir opt_forms
for form in "-O 2" "--optimize 2" "--optimize=2"; do
    # shellcheck disable=SC2086 # two words on purpose
    "$COMPILER" --emit-llvm $form opt_probe.goo -o opt_forms/opt_probe.ll > form.log 2>&1 \
        || { cat form.log; fail "$form was refused"; }
    cmp -s opt_o2/opt_probe.ll opt_forms/opt_probe.ll || fail "$form differs from -O2"
done
for level in 1 3; do
    "$COMPILER" "-O$level" opt_probe.goo -o accepted > form.log 2>&1 || { cat form.log; fail "-O$level was refused"; }
done

# $1 = the level in the message, then the arguments.
refused() {
    local level="$1"; shift
    "$COMPILER" "$@" opt_probe.goo -o refused > refused.log 2>&1
    local rc=$?
    [ "$rc" -eq 1 ] || fail "$*: exit $rc, expected 1"
    grep -qxF "goo: error: Invalid optimization level: $level" refused.log || { cat refused.log; fail "$*: no message"; }
    [ ! -e refused ] || fail "$*: the compiler wrote the program"
}
for level in =2 abc 2x 02 +2 " 2" -1 4 7 4294967298 99999999999; do refused "$level" "-O$level"; done
refused "" -O ""
refused abc --optimize=abc
refused 2x --optimize 2x
echo "opt-differs-probe: PASS"
