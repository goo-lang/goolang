#!/usr/bin/env bash
# link-spaces-probe (Makefile recipe, P3.11): an output path containing a space
# must link and run. Pre-fork/execvp, system(link_command) word-split unquoted
# paths. Moved from the Make recipe; every assertion kept.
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
# must stay green, and a stub that breaks the behaviour under test (the output path is cut at its first space)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="link_spaces_probe --self-test"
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
    if [ "$1" = "-o" ]; then args+=("-o" "${2%% *}"); shift 2; continue; fi
    args+=("$1"); shift
done
exec "$REAL" "${args[@]}"'
    if run; then echo "$SELF: FAIL (stayed green after: the output path is cut at its first space)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'the output path is cut at its first space' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"
mkdir -p 'dir with space'

printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("hello") }\n' > link_spaces_probe.goo
[ -s link_spaces_probe.goo ] || fail "empty fixture"
"$COMPILER" link_spaces_probe.goo -o 'dir with space/hello_probe' >link_spaces_probe.log 2>&1 \
    || { cat link_spaces_probe.log; fail "compile/link failed"; }
out="$('dir with space/hello_probe')"
[ "$out" = "hello" ] || fail "got '$out', want 'hello'"
echo "link-spaces-probe: PASS"
