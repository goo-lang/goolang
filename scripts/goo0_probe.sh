#!/usr/bin/env bash
# goo0-probe: the first gate of Goo-0 self-hosting (ADR 0008,
# docs/superpowers/specs/2026-12-12-goo0-language.md). Three checks:
#
#  1. THE SUBSET. tools/goo0_subset.py accepts the conformance program and the
#     walking skeleton, and refuses every fixture in tests/goo0/reject/ with
#     the reason its first line names (`// goo0-reject: REASON`). The checker
#     is an allowlist, so the reject list is what proves it refuses anything.
#  2. THE WALKING SKELETON. tests/goo0/skeleton.goo, compiled by the C
#     compiler, writes LLVM IR; clang turns it into an object, which links
#     against the runtime archive the way bin/goo links (codegen.c: -no-pie,
#     the archive, -lm, -lpthread). The binary must print its one line.
#  3. A MISSING RUNTIME SYMBOL FAILS THE LINK. The same IR with the runtime
#     call renamed must not link, and the linker must name the symbol, so a
#     green step 2 cannot come from a link that tolerates an undefined symbol.
#
# The conformance program's own output is checked by its golden fixture
# (examples/goo0_conformance.goo), whose expected text came from `go run`.
#
# Environment: COMPILER and GOO_RUNTIME (goo_script_probe), HERMETIC_CLANG
# (the pinned clang). The link uses the gcc driver on PATH, as bin/goo does.

set -u

PROBE="goo0-probe"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

: "${COMPILER:?COMPILER is not set}"
: "${GOO_RUNTIME:?GOO_RUNTIME is not set}"
: "${HERMETIC_CLANG:?HERMETIC_CLANG is not set}"
CHECK="tools/goo0_subset.py"
SKELETON="tests/goo0/skeleton.goo"
CONFORMANCE="examples/goo0_conformance.goo"
WANT_LINE="hello from Goo-0"

for f in "$CHECK" "$SKELETON" "$CONFORMANCE"; do
    [ -f "$f" ] || fail "missing $f"
done
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo0.XXXXXX")"
trap 'rm -rf "$W"' EXIT

# --- 1. the subset ---------------------------------------------------------
out="$(python3 -I "$CHECK" --compiler "$COMPILER" "$CONFORMANCE" "$SKELETON" 2>&1)" \
    || { printf '%s\n' "$out"; fail "the subset checker refused Goo-0 source"; }
echo "    ok: $out"

n=0
for f in tests/goo0/reject/*.goo; do
    [ -f "$f" ] || continue
    want="$(sed -n '1s#^// goo0-reject: ##p' "$f")"
    [ -n "$want" ] || fail "$f has no '// goo0-reject: REASON' first line"
    out="$(python3 -I "$CHECK" --compiler "$COMPILER" "$f" 2>&1)"
    rc=$?
    [ "$rc" -eq 1 ] || { printf '%s\n' "$out"; fail "$f: the checker exited $rc, not 1"; }
    printf '%s\n' "$out" | grep -qF ": goo0: $want" \
        || { printf '%s\n' "$out"; fail "$f was refused, but not for '$want'"; }
    n=$((n + 1))
done
# A glob that matched nothing would make the loop prove nothing.
[ "$n" -ge 30 ] || fail "only $n reject fixtures ran; expected at least 30"
echo "    ok: $n reject fixtures, each refused for its named reason"

# --- 2. the walking skeleton -----------------------------------------------
"$COMPILER" -o "$W/skeleton" "$SKELETON" >"$W/compile.log" 2>&1 \
    || { cat "$W/compile.log"; fail "the C compiler could not build the skeleton"; }
"$W/skeleton" >"$W/out.ll" || fail "the skeleton exited non-zero"
grep -q '^define i32 @main' "$W/out.ll" || fail "the skeleton's output defines no main"
"$HERMETIC_CLANG" -Wno-override-module -c "$W/out.ll" -o "$W/out.o" 2>"$W/clang.log" \
    || { cat "$W/clang.log"; fail "clang rejected the skeleton's IR"; }
gcc -no-pie -o "$W/hello" "$W/out.o" "$GOO_RUNTIME" -lm -lpthread 2>"$W/link.log" \
    || { cat "$W/link.log"; fail "the skeleton's object did not link against the runtime"; }
got="$("$W/hello")" || fail "the linked program exited non-zero"
[ "$got" = "$WANT_LINE" ] || fail "the linked program printed '$got', not '$WANT_LINE'"
echo "    ok: Goo-0 source -> IR -> object -> linked binary printed '$got'"

# --- 3. a missing runtime symbol fails the link ----------------------------
sed 's/@goo_os_file_write/@goo0_no_such_runtime_symbol/g' "$W/out.ll" >"$W/bad.ll"
"$HERMETIC_CLANG" -Wno-override-module -c "$W/bad.ll" -o "$W/bad.o" 2>"$W/clang_bad.log" \
    || { cat "$W/clang_bad.log"; fail "clang rejected the renamed IR"; }
if gcc -no-pie -o "$W/bad" "$W/bad.o" "$GOO_RUNTIME" -lm -lpthread 2>"$W/link_bad.log"; then
    fail "IR calling an undefined runtime symbol linked"
fi
grep -q 'goo0_no_such_runtime_symbol' "$W/link_bad.log" \
    || { cat "$W/link_bad.log"; fail "the failed link did not name the missing symbol"; }
echo "    ok: IR calling a missing runtime symbol fails to link, and the linker names it"

echo "$PROBE: PASS"
