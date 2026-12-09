#!/usr/bin/env bash
# comptime-value-reject-matrix probe (Makefile recipe, deleted). One target
# sweeping EVERY safety wall around comptime-param functions. Each of the 19
# sources must FAIL to compile, emit its specific diagnostic, and never leak
# LLVM-verifier noise. The recipe printed `19/19 walls hold`. The single-case
# Bazel target //tests/probes:comptime_value_reject_probe stays as it is (it
# predates this matrix and other docs reference it). This is the breadth net.
# The 19 sources were printf text. They are in
# tests/probes/fixtures/comptime-value-reject-matrix/, with the throwaway
# GOOROOT of the recipe.
#
# The package-runtime-arg case resolves `cpkg` from a throwaway GOOROOT tree
# (same env contract as import_resolver's goo_gooroot_dir): since the P6 M1
# wall lift a comptime-CONST arg into a package function COMPILES, so this
# case pins the surviving wall: a RUNTIME arg across the package boundary
# still rejects with "must be a compile-time constant". The
# package-generic-comptime case is a DIFFERENT wall:
# `cpkg.GenFill[T any](comptime n int, x T) T` called cross-package as
# `cpkg.GenFill(3, 5)` never reaches the comptime machinery at all. Generic
# type-parameter inference for a package-qualified call does not unify `x T`
# against the second argument, so it fails noisily-but-cleanly with a
# generic-inference diagnostic ("argument 2: cannot use int64 as T") rather
# than a comptime-specific one. Pinned as-observed (matches
# expression_checker.c's "argument %zu: cannot use %s as %s"), not as a
# designed error message. Composed generic+comptime across a package boundary
# is simply unimplemented, and this case is the tripwire for it.
#
# Assertion table. Each check of the recipe, and where it lives here:
#   R1 every compile exits non-zero ("compiled -- wall is down")        check_case
#   R2 stdout+stderr of the compile hold neither `Module verification
#      failed` nor `LLVM ERROR`, ignoring case (grep -qiE)              check_case
#   R3 stdout+stderr match the case regex, CASE SENSITIVE (grep -qE),
#      a regex and not a fixed string                                   check_case
#   R4 the two cases that import cpkg find it in a throwaway GOOROOT
#      (GOOROOT=<fixtures>/gooroot, goostd/cpkg/cpkg.go), the way the
#      recipe's GOOROOT=build/cvm_gooroot did. goo_reject_probe has no
#      GOOROOT, and the repo's own goostd/cpkg would shadow a local cpkg
#      (it has no GenFill), which is why this is a script.             GOOROOT export
#   R5 all 19 cases run                                                CASES, final count
# Additions (stricter than the recipe, R141):
#   A1 the compiler does not stop on a signal (exit 128 or more is a crash,
#      not a rejection)
#   A2 no binary is emitted
#   A3 each fixture has a row in CASES and each row has a fixture
#
# --self-test proves THIS script can go red. A stub compiler prints the sample
# message of the case (the third column of CASES, which must match the case
# regex) and exits 1. That control is green. Each mutation breaks one check,
# must turn the script red, and must name the case.
#
# usage: comptime_value_reject_matrix.sh
#        comptime_value_reject_matrix.sh --self-test
#        (COMPILER and GOO_RUNTIME in the env; CVRM_FIXTURES overrides the
#        fixture directory, for the self-test)
set -u

GATE=comptime-value-reject-matrix
SELF_TEST=0
[ "${1:-}" = "--self-test" ] && { SELF_TEST=1; GATE="$GATE --self-test"; }
fail() { echo "$GATE: FAIL ($1)"; exit 1; }

# name|regex|sample. The sample is a real diagnostic of the compiler (measured
# 2026-12-09), used by the self-test only. The order is the recipe's order.
CASES=(
    "runtime-arg|must be a compile-time constant|error: argument to comptime parameter 'n' must be a compile-time constant"
    "assign-as-value|cannot be used as a value|error: function 'fill' has comptime parameters and cannot be used as a value"
    "call-arg|cannot be passed as an argument|error: function 'fill' has comptime parameters and cannot be passed as an argument"
    "generic-call-arg|cannot be passed as an argument|error: function 'fill' has comptime parameters and cannot be passed as an argument"
    "composite-literal|cannot be stored in a composite literal|error: function 'fill' has comptime parameters and cannot be stored in a composite literal"
    "channel-send|cannot be sent on a channel|error: function 'fill' has comptime parameters and cannot be sent on a channel"
    "method-declaration|not yet supported on methods|error: comptime parameters are not yet supported on methods"
    "package-runtime-arg|must be a compile-time constant|error: argument to comptime parameter 'n' must be a compile-time constant"
    "composed-tparam-comptime-type|comptime parameter type cannot be a type parameter|error: comptime parameter type cannot be a type parameter (not yet supported)"
    "composed-runtime-comptime-arg|must be a compile-time constant|error: argument to comptime parameter 'n' must be a compile-time constant"
    "composed-fn-as-value|cannot be used as a value|error: function 'kernel' has comptime parameters and cannot be used as a value"
    "closure-declaration|only supported on named functions|error: comptime parameters are only supported on named functions"
    "negative-length|array length must be non-negative|error: array length must be non-negative"
    "const-index-oob-instance|out of bounds .0:2. in comptime instance|error: array index 3 out of bounds [0:2] in comptime instance 'pick__n2'"
    "array-assign-mismatch-instance|length array in comptime instance|error: cannot assign [2]-length array to [4]-length array in comptime instance 'asgn__n2'"
    "call-arg-mismatch-instance|length array parameter in comptime instance|error: cannot pass [2]-length array to [4]-length array parameter in comptime instance 'f__n2'"
    "var-init-mismatch-instance|length array in comptime instance|error: cannot initialize [4]-length array from [2]-length array in comptime instance 'f__n2'"
    "generic-typeparam-comptime-array|cannot bind a generic type parameter|error: comptime-length array cannot bind a generic type parameter (not yet supported)"
    "package-generic-comptime|argument 2: cannot use int64 as T|error: argument 2: cannot use int64 as T"
)

if [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
GOO_RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
[ -r "$GOO_RUNTIME" ] || fail "runtime archive not found at $GOO_RUNTIME"
GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
export GOO_RUNTIME
FIX="${CVRM_FIXTURES:-$ROOT/tests/probes/fixtures/comptime-value-reject-matrix}"
[ -d "$FIX" ] || fail "no fixture directory at $FIX"
FIX="$(cd "$FIX" && pwd)"
# R4. An absolute path, because the compiler runs in the scratch directory.
export GOOROOT="$FIX/gooroot"
[ -r "$GOOROOT/goostd/cpkg/cpkg.go" ] || fail "no throwaway GOOROOT at $GOOROOT"

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/cvrm.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT

# check_case NAME REGEX: prints one line and returns 0 or 1.
check_case() {
    local name="$1" pat="$2" rc=0
    rm -f "$W/cvm_bin"
    "$COMPILER" "$FIX/$name.goo" -o "$W/cvm_bin" >"$W/cvm.err" 2>&1 || rc=$?
    if [ "$rc" -eq 0 ]; then
        echo "$GATE: FAIL ($name compiled -- wall is down)"; cat "$W/cvm.err"; return 1
    fi
    if [ "$rc" -ge 128 ]; then
        echo "$GATE: FAIL ($name: compiler stopped by a signal, exit $rc)"; cat "$W/cvm.err"; return 1
    fi
    if [ -e "$W/cvm_bin" ]; then
        echo "$GATE: FAIL ($name: emitted a binary despite the error)"; return 1
    fi
    if grep -qiE "Module verification failed|LLVM ERROR" "$W/cvm.err"; then
        echo "$GATE: FAIL ($name: invalid IR reached the verifier)"; cat "$W/cvm.err"; return 1
    fi
    if ! grep -qE "$pat" "$W/cvm.err"; then
        echo "$GATE: FAIL ($name: missing diagnostic /$pat/)"; cat "$W/cvm.err"; return 1
    fi
    echo "  PASS $name"
}

# A3: each fixture has a row, each row has a fixture.
check_fixtures() {
    local row name f listed bad=0
    for f in "$FIX"/*.goo; do
        name="$(basename "$f" .goo)"; listed=0
        for row in "${CASES[@]}"; do [ "${row%%|*}" = "$name" ] && listed=1; done
        if [ "$listed" -eq 0 ]; then echo "$GATE: FAIL (fixture $name.goo has no row in CASES)"; bad=1; fi
    done
    for row in "${CASES[@]}"; do
        name="${row%%|*}"
        if [ ! -r "$FIX/$name.goo" ]; then echo "$GATE: FAIL (row $name has no fixture)"; bad=1; fi
    done
    return "$bad"
}

if [ "$SELF_TEST" -eq 1 ]; then
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/cvrm-selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$W" "$SW"' EXIT
    # The stub reads, for the case of its source: $SW/rc.NAME (the exit code,
    # default 1), $SW/msg.NAME (what it prints, default the sample), and
    # $SW/bin.NAME (when present, it also writes a file at -o). A package case
    # needs the throwaway GOOROOT, as the real compiler does.
    cat > "$SW/goo" <<'STUB'
#!/usr/bin/env bash
sw="$(dirname "$0")"
out=; src=
while [ $# -gt 0 ]; do case "$1" in -o) out="$2"; shift 2 ;; *) src="$1"; shift ;; esac; done
name="$(basename "$src" .goo)"
case "$name" in package-*)
    [ -r "$GOOROOT/goostd/cpkg/cpkg.go" ] || { echo "stub: no cpkg under GOOROOT" >&2; exit 2; } ;;
esac
[ -e "$sw/bin.$name" ] && : > "$out"
if [ -e "$sw/stdout.$name" ]; then cat "$sw/msg.$name"; else cat "$sw/msg.$name" >&2; fi
rc=1; [ -e "$sw/rc.$name" ] && rc="$(cat "$sw/rc.$name")"
exit "$rc"
STUB
    chmod +x "$SW/goo"
    reset_stub() {
        rm -f "$SW"/rc.* "$SW"/msg.* "$SW"/bin.* "$SW"/stdout.*
        local row name rest
        for row in "${CASES[@]}"; do
            name="${row%%|*}"; rest="${row#*|}"
            printf '%s\n' "${rest#*|}" > "$SW/msg.$name"
            # The sample must match its own regex, or the control proves nothing.
            grep -qE "${rest%%|*}" "$SW/msg.$name" || fail "sample of $name does not match its regex"
        done
    }
    run() { COMPILER="$SW/goo" CVRM_FIXTURES="${1:-}" "$0" >"$SW/out.log" 2>&1; }
    expect_red() {  # expect_red WHAT NAME TEXT [FIXTURES]
        if run "${4:-}"; then echo "$GATE: FAIL (stayed green after: $1)"; sed 's/^/        /' "$SW/out.log"; exit 1; fi
        if ! grep -qF -- "$3" "$SW/out.log"; then
            echo "$GATE: FAIL (red after '$1', but not on '$3')"; sed 's/^/        /' "$SW/out.log"; exit 1
        fi
        echo "    ok: '$1' turns it red on '$3'"
        reset_stub
    }
    expect_green() {  # expect_green WHAT
        if run; then echo "    ok: $1 stays GREEN"
        else echo "$GATE: FAIL ($1 turned red)"; sed 's/^/        /' "$SW/out.log"; exit 1; fi
    }
    msg() { grep -F "$1|" <<<"$(printf '%s\n' "${CASES[@]}")" | head -1 | cut -d'|' -f3; }

    reset_stub
    if run; then echo "    ok: control (every sample message, exit 1) is GREEN"
    else echo "$GATE: FAIL (control already red -- the harness is broken, not the tree)"; sed 's/^/        /' "$SW/out.log"; exit 1; fi
    grep -q "PASS package-generic-comptime" "$SW/out.log" || fail "the control did not run the last case"

    echo 0 > "$SW/rc.runtime-arg"
    expect_red 'a compile that succeeds' runtime-arg 'runtime-arg compiled -- wall is down'
    echo 139 > "$SW/rc.negative-length"
    expect_red 'a compiler killed by a signal after the right message' negative-length 'negative-length: compiler stopped by a signal'
    : > "$SW/bin.channel-send"
    expect_red 'a binary emitted despite the error' channel-send 'channel-send: emitted a binary'
    { msg closure-declaration; echo 'LLVM ERROR: bad'; } > "$SW/msg.closure-declaration"
    expect_red 'LLVM ERROR beside the right message' closure-declaration 'closure-declaration: invalid IR reached the verifier'
    { msg method-declaration; echo 'module verification FAILED'; } > "$SW/msg.method-declaration"
    expect_red 'a verifier line in lower case beside the right message (grep -i)' method-declaration 'method-declaration: invalid IR reached the verifier'
    echo 'error: something else' > "$SW/msg.package-generic-comptime"
    expect_red 'a wrong diagnostic' package-generic-comptime 'package-generic-comptime: missing diagnostic /argument 2'
    msg call-arg | tr 'a-z' 'A-Z' > "$SW/msg.call-arg"
    expect_red 'the right diagnostic in capitals (grep -E is case sensitive)' call-arg 'call-arg: missing diagnostic'
    echo "error: array index 3 out of bounds 0:2 in comptime instance 'pick__n2'" > "$SW/msg.const-index-oob-instance"
    expect_red 'a message without a character where the regex has a dot' const-index-oob-instance 'const-index-oob-instance: missing diagnostic'
    msg runtime-arg > "$SW/msg.composed-fn-as-value"
    expect_red 'a message that is the right one for another case' composed-fn-as-value 'composed-fn-as-value: missing diagnostic'
    # The recipe read the compile output with 2>&1, so a message on stdout counts.
    : > "$SW/stdout.call-arg"
    expect_green 'the right message on stdout (the recipe merged both streams)'
    reset_stub
    # The sources and the rows must agree (A3).
    rm -rf "$SW/fx"; cp -r "$FIX" "$SW/fx"
    cp "$SW/fx/call-arg.goo" "$SW/fx/extra-case.goo"
    expect_red 'a fixture with no row' extra-case 'fixture extra-case.goo has no row in CASES' "$SW/fx"
    rm -f "$SW/fx/extra-case.goo" "$SW/fx/call-arg.goo"
    expect_red 'a row with no fixture' call-arg 'row call-arg has no fixture' "$SW/fx"
    rm -rf "$SW/fx"; cp -r "$FIX" "$SW/fx"; rm -rf "$SW/fx/gooroot"
    expect_red 'no throwaway GOOROOT' gooroot 'no throwaway GOOROOT' "$SW/fx"
    echo "$GATE: PASS"
    exit 0
fi

check_fixtures || exit 1
echo "=== $GATE: every comptime-param safety wall rejects cleanly ==="
n=0; bad=0
for row in "${CASES[@]}"; do
    name="${row%%|*}"; rest="${row#*|}"; pat="${rest%%|*}"
    n=$((n + 1))
    check_case "$name" "$pat" || bad=$((bad + 1))
done
if [ "$bad" -ne 0 ]; then fail "$bad of $n walls are down"; fi
echo "$GATE: PASS ($n/$n walls hold)"
