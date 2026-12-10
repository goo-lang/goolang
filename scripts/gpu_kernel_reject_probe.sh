#!/usr/bin/env bash
# gpu-kernel-reject-probe (Makefile recipe, P5 rider): gpu_kernel must be a
# HARD COMPILE REJECT in v1. TOKEN_KERNEL is not mapped by lexer_bridge.c, so
# `gpu_kernel` reaches the parser as an identifier and fails to parse. Moved
# from the Make recipe; every assertion kept.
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
# must stay green, and a stub that breaks the behaviour under test (a gpu_kernel source is accepted)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="gpu_kernel_reject_probe --self-test"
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

    stub 'for a in "$@"; do
    case "$a" in *.goo) grep -q gpu_kernel "$a" && exit 0;; esac
done
exec "$REAL" "$@"'
    if run; then echo "$SELF: FAIL (stayed green after: a gpu_kernel source is accepted)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'a gpu_kernel source is accepted' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"

printf 'package main\n\ngpu_kernel add(n int) {\n\tn = n + 1\n}\n\nfunc main() {\n}\n' > gpu_kernel_reject.goo
[ -s gpu_kernel_reject.goo ] || fail "empty fixture"
rm -f gpu_kernel_reject_bin
"$COMPILER" gpu_kernel_reject.goo -o gpu_kernel_reject_bin >gpu_kernel_reject.stdout 2>gpu_kernel_reject.stderr
rc=$?
[ "$rc" -eq 1 ] || fail "exit $rc, want 1"
[ -e gpu_kernel_reject_bin ] && fail "binary produced for gpu_kernel source"
[ -s gpu_kernel_reject.stdout ] && fail "error text on stdout"
if ! grep -q "error" gpu_kernel_reject.stderr; then
    cat gpu_kernel_reject.stderr
    fail "no error text on stderr"
fi
echo "gpu-kernel-reject-probe: PASS (exit 1, no binary, error on stderr)"
