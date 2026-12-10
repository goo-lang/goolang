#!/usr/bin/env bash
# opt-differs-probe (Makefile recipe, P3.10): -O2 must run optimization passes
# (IR differs from -O0) and must not change program behaviour. Moved from the
# Make recipe; every assertion kept.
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
echo "opt-differs-probe: PASS"
