#!/usr/bin/env bash
# --arc-releases: a number for each release, a list of them, and a range that
# selects which ones the compiler emits (docs/reference/memory-model.md).
#
# THE POINT IS WHICH CALL A NUMBER NAMES, not that the flag parses. A search
# for a wrong release trusts the numbers, so this gate compares the IR of
# 1..K-1 and 1..K for each K: exactly one call that releases must appear, and
# nothing else may change. That also proves that a number does not depend on
# the range.
#
# --self-test proves THIS script can go red, against stub compilers that damage
# the flag, with a pass-through stub as the control.

set -u

# To stderr, because a caller can redirect the output of a function that fails.
fail() { echo "FAIL: $1" >&2; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
FIXTURE="${RELEASE_RANGE_FIXTURE:-$ROOT/tests/release_range/all_kinds.goo}"
EXPECTED="${RELEASE_RANGE_LIST:-$ROOT/tests/release_range/all_kinds.list}"

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
[ -f "$FIXTURE" ] || fail "fixture not found at $FIXTURE"
[ -f "$EXPECTED" ] || fail "list not found at $EXPECTED"

W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT

if [ "${1:-}" = "--self-test" ]; then
    SELF="release-range-probe --self-test"
    bad_self=0
    # A stub compiler: $1 rewrites one argument, then the real goo runs.
    stub() {
        cat > "$W/goo" <<STUB
#!/usr/bin/env bash
args=()
for a in "\$@"; do
$1
done
exec "$COMPILER" "\${args[@]}"
STUB
        chmod +x "$W/goo"
    }
    run() { COMPILER="$W/goo" "$0" >"$W/out.log" 2>&1; }

    stub '    args+=("$a")'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$W/out.log"; exit 1; fi

    check() {
        stub "$2"
        if run; then echo "$SELF: FAIL (stayed green after: $1)"
             sed 's/^/        /' "$W/out.log"; bad_self=1
        else echo "    ok: '$1' turns it red"; fi
    }
    check "each range means all" '    case "$a" in --arc-releases=list) args+=("$a") ;; --arc-releases=*) ;; *) args+=("$a") ;; esac'
    check "a range starts one too late" '    case "$a" in --arc-releases=1..[1-9]*) args+=("--arc-releases=2..${a#*..}") ;; *) args+=("$a") ;; esac'
    check "a reversed range means none" '    case "$a" in --arc-releases=5..2) args+=("--arc-releases=none") ;; *) args+=("$a") ;; esac'
    [ "$bad_self" -eq 0 ] || exit 1
    echo "release-range-probe --self-test: PASS"
    exit 0
fi

# The IR of the fixture with the options in $2 and more, in $W/$1/ir. The base
# name of the output is in the IR, so it is the same for each build.
ir() {
    local dir="$W/$1"; shift
    mkdir -p "$dir"
    "$COMPILER" "$@" --emit-llvm -o "$dir/ir" "$FIXTURE" >"$dir/log" 2>&1 \
        || { sed 's/^/    /' "$dir/log"; fail "--emit-llvm $* failed"; }
}

# 1. The list. The file column holds the path of the command line, so it is cut
# to the base name before the compare.
list() {
    "$COMPILER" "$@" --arc-releases=list "$FIXTURE" >"$W/list.raw" 2>"$W/list.log" \
        || { sed 's/^/    /' "$W/list.log" >&2; fail "--arc-releases=list $* failed"; }
    awk -F'\t' -v OFS='\t' '{ sub(/.*\//, "", $2); print }' "$W/list.raw"
}
list > "$W/list"
diff "$EXPECTED" "$W/list" || fail "the list differs from $EXPECTED"
N=$(wc -l < "$W/list")
awk -F'\t' '$1 != NR || NF != 6 { bad = 1 } END { exit bad }' "$W/list" \
    || fail "the rows are not numbered 1, 2, 3 with six columns"
for kind in "scope exit" "end of iteration" "before a store" "replaced buffer" "slice elements" \
            "string operand" "error message" "goroutine box" "map key"; do
    cut -f6 "$W/list" | grep -qxF "$kind" || fail "no release of the kind '$kind' in the list"
done
echo "    ok: the list has $N releases of nine kinds"
list -O2 | cmp -s - "$W/list" || fail "the list of -O2 differs"
echo "    ok: -O2 has the same numbers"

# 2. The two ends.
ir all
ir full "--arc-releases=1..$N"
cmp -s "$W/all/ir" "$W/full/ir" || fail "1..$N differs from a build without the option"
ir none --arc-releases=none
ir 0 --arc-releases=1..0
cmp -s "$W/none/ir" "$W/0/ir" || fail "'none' differs from 1..0"
RELEASE='call void @goo_(release|release_with|slice_release_elems|map_set_sv_owning)\('
# goo_map_dtor and the other destructors are in the runtime, not in the IR.
if grep -nE "$RELEASE" "$W/0/ir"; then fail "1..0 still has a release"; fi
echo "    ok: 1..$N is the normal build, and 1..0 has no release"

# 3. Release K, and only release K, is the difference between 1..K-1 and 1..K.
for ((k = 1; k <= N; k++)); do
    ir "$k" "--arc-releases=1..$k"
    diff "$W/$((k - 1))/ir" "$W/$k/ir" | grep '^[<>]' > "$W/diff"
    added=$(grep -cE "^> +$RELEASE" "$W/diff")
    [ "$added" -eq 1 ] || { cat "$W/diff"; fail "release $k adds $added calls, want 1"; }
    # The map key swaps the setter. Each other release adds one line.
    want=1
    [ "$(sed -n "${k}p" "$W/list" | cut -f6)" = "map key" ] && want=2
    [ "$(wc -l < "$W/diff")" -eq "$want" ] || { cat "$W/diff"; fail "release $k changes more than its call"; }
done
echo "    ok: each number is one call, and nothing else changes"

# 4. The program does the same with all releases and with none: a missing
# release is a leak, and never a different result.
for range in none "1..$N"; do
    "$COMPILER" "--arc-releases=$range" -o "$W/prog" "$FIXTURE" >"$W/log" 2>&1 \
        || { sed 's/^/    /' "$W/log"; fail "the build with $range failed"; }
    "$W/prog" > "$W/out.$range" || fail "the program built with $range exited $?"
done
cmp "$W/out.none" "$W/out.1..$N" || fail "the output changes with the range"
echo "    ok: the program prints the same with each release and with none"

# 5. A wrong text must never compile, because it could mean "all" or "none".
for text in "" 5..2 0..3 0..0 2..0 1 1.. ..3 1...3 1..3x +1..3 "1.. 3" -1..3 all LIST \
            1..99999999999999999999; do
    if "$COMPILER" "--arc-releases=$text" -o "$W/wrong" "$FIXTURE" >"$W/log" 2>&1; then
        fail "--arc-releases='$text' was accepted"
    fi
    [ ! -e "$W/wrong" ] || fail "--arc-releases='$text' wrote a program"
    [ "$(cat "$W/log")" = "goo: error: --arc-releases needs 'list', 'none' or a range A..B from 1, got '$text'" ] \
        || { sed 's/^/    /' "$W/log"; fail "--arc-releases='$text' gave a different message"; }
done
echo "    ok: each wrong text is refused"

# 6. `list` writes no program, so there is nothing to run.
for mode in run test; do
    if "$COMPILER" "$mode" --arc-releases=list "$FIXTURE" >"$W/log" 2>&1; then
        fail "goo $mode --arc-releases=list was accepted"
    fi
    grep -qxF "goo: error: --arc-releases=list writes no program, so 'goo $mode' cannot run it" "$W/log" \
        || { sed 's/^/    /' "$W/log"; fail "goo $mode --arc-releases=list gave a different message"; }
done
echo "    ok: goo run and goo test refuse the list"

echo "release-range-probe: PASS"
