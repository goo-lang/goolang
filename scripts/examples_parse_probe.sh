#!/usr/bin/env bash
# examples/ holds what Goo is: every top-level examples/*.goo must parse with
# today's grammar. 22 sketches from June 2025 that did not parse sat there for
# 18 months, read by no gate, and read as features to anyone browsing the
# directory. They moved to attic/examples/ on 2026-12-12; this gate stops the
# next ones collecting.
#
# A file that is MEANT to be a parse error (a reject fixture) is listed with
# its reason in tests/examples_parse/reject-allowlist.txt. An entry that
# parses, or names a file that is gone, fails the gate: a stale allowlist
# would let a broken sketch hide under an old name.
#
# --self-test proves the gate goes red on a new unparseable file, on a stale
# entry and on a missing entry, and stays green on a clean tree.

set -u

fail() { echo "FAIL: $1"; exit 1; }

# Under Bazel, $0 is the test in tests/probes/, so its parent is not the
# repository: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
EXAMPLES="${EXAMPLES_DIR:-$ROOT/examples}"
ALLOW="${EXAMPLES_ALLOWLIST:-$ROOT/tests/examples_parse/reject-allowlist.txt}"

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
[ -d "$EXAMPLES" ] || fail "examples directory not found at $EXAMPLES"
[ -f "$ALLOW" ] || fail "allowlist not found at $ALLOW"

if [ "${1:-}" = "--self-test" ]; then
    SELF="examples-parse-probe --self-test"
    W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
    mkdir -p "$W/ex"
    printf 'package main\n\nfunc main() {}\n' > "$W/ex/good.goo"
    printf 'package main\n\nfunc main() {\n\tvar a, b int = 1\n}\n' > "$W/ex/reject.goo"
    printf 'reject.goo\tself-test reject fixture\n' > "$W/allow.txt"
    run() { EXAMPLES_DIR="$W/ex" EXAMPLES_ALLOWLIST="$1" "$0" > "$W/out.log" 2>&1; }

    if run "$W/allow.txt"; then echo "    ok: control (clean tree) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$W/out.log"; exit 1; fi

    bad_self=0
    expect_red() {
        if run "$2"; then echo "$SELF: FAIL (stayed green: $1)"
             sed 's/^/        /' "$W/out.log"; bad_self=1
        else echo "    ok: '$1' turns it red"; fi
    }
    printf 'package main\n\nfunc main( {\n' > "$W/ex/sketch.goo"
    expect_red "a new unparseable example" "$W/allow.txt"
    rm -f "$W/ex/sketch.goo"
    printf 'reject.goo\tself-test reject fixture\ngood.goo\tparses, so a stale entry\n' > "$W/stale.txt"
    expect_red "an allowlisted file that parses" "$W/stale.txt"
    printf 'reject.goo\tself-test reject fixture\ngone.goo\tno such file\n' > "$W/gone.txt"
    expect_red "an allowlisted file that is gone" "$W/gone.txt"
    : > "$W/empty.txt"
    expect_red "a reject fixture missing from the allowlist" "$W/empty.txt"
    [ "$bad_self" -eq 0 ] || exit 1
    echo "examples-parse-probe --self-test: PASS"
    exit 0
fi

# name -> reason, from the allowlist (comments and blank lines skipped).
declare -A allowed=()
while IFS=$'\t' read -r name reason; do
    case "$name" in ''|'#'*) continue ;; esac
    [ -n "${reason:-}" ] || fail "allowlist entry '$name' has no reason"
    allowed["$name"]=1
done < "$ALLOW"

W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
total=0
bad=0
for f in "$EXAMPLES"/*.goo; do
    [ -f "$f" ] || continue
    total=$((total + 1))
    name="$(basename "$f")"
    if "$COMPILER" --emit-ast-json "$f" > /dev/null 2> "$W/err"; then
        if [ -n "${allowed[$name]:-}" ]; then
            echo "  stale allowlist entry: $name parses now; remove it from $(basename "$ALLOW")"
            bad=$((bad + 1))
        fi
    elif [ -z "${allowed[$name]:-}" ]; then
        echo "  does not parse: $name: $(head -1 "$W/err")"
        bad=$((bad + 1))
    fi
done
for name in "${!allowed[@]}"; do
    [ -f "$EXAMPLES/$name" ] || { echo "  stale allowlist entry: $name does not exist"; bad=$((bad + 1)); }
done

# An empty directory would pass every check above and prove nothing.
[ "$total" -gt 0 ] || fail "no examples/*.goo found in $EXAMPLES"
[ "$bad" -eq 0 ] || fail "$bad problem(s) in $total examples; move a sketch to attic/examples/, or list a deliberate reject with its reason"
echo "examples-parse-probe: PASS ($total examples parse, ${#allowed[@]} allowlisted reject(s))"
