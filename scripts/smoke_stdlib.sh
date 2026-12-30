#!/usr/bin/env bash
# smoke-stdlib: examples/stdlib_smoke.goo uses one function from each of fmt,
# strings, math and os. It must compile, and the program must print
# "hello, world" (M7-stdlib-expansion completion gate).
#
# Bazel runs the gate in two parts (tools/goo_probe.bzl, goo_corpus_results):
#   --build-one FIXTURE REL RES BIN   compile ONE fixture. RES holds the
#       compiler exit status; BIN is the program or an empty file. The mode
#       exits 0 whatever the verdict. A compile that passes
#       SMOKE_BUILD_TIMEOUT (default 60 s) is a failed action that names the
#       fixture and the limit, never a result (ruling R16).
#   --aggregate DIR                   read the results and run each program
#       (limit 10 s). A missing result is a FAIL that names the fixture, and
#       no result at all is exit 2. The program RUN stays here, in the test,
#       because a run is a timing dependence that an action does not control.
#   --self-test                       prove each of those with a fake compiler.
set -u
# Under Bazel this script runs as <runfiles>/_main/<path>, so the directory of
# $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then cd "$TEST_SRCDIR/${TEST_WORKSPACE:-_main}" || exit 2; else cd "$(dirname "$0")/.." || exit 2; fi
GOO=${COMPILER:-./bin/goo}
EXPECTED="hello, world"
# The fixtures of the gate. The self-test sets its own list.
FIXTURES=${SMOKE_FIXTURES:-examples/stdlib_smoke.goo}

build_one() {
    local fx=$1 rel=$2 res=$3 bin=$4 limit=${SMOKE_BUILD_TIMEOUT:-60} w rc
    w=$(mktemp -d "${TMPDIR:-/tmp}/smoke.XXXXXX") || return 2
    mkdir -p "$(dirname "$res")" "$(dirname "$bin")"
    timeout "$limit" "$GOO" -o "$w/prog" "$fx" >/dev/null 2>"$w/cerr"
    rc=$?
    if [ "$rc" -eq 124 ]; then
        echo "smoke-stdlib --build-one: $rel timed out (limit $limit s)" >&2
        rm -rf "$w"; return 1
    fi
    : > "$bin"
    if [ "$rc" -eq 0 ] && [ -s "$w/prog" ]; then cp "$w/prog" "$bin"; fi
    { echo "$rc"; head -n 1 "$w/cerr"; } > "$res"
    rm -rf "$w"
    return 0
}

# aggregate DIR: judge the result of each fixture. DIR holds <name>.res and
# <name>.bin, where <name> is the basename of the fixture.
aggregate() {
    local dir=$1 fails=0 n=0 fx name res rc actual w
    if [ -z "$(find "$dir" -name '*.res' -print -quit 2>/dev/null)" ]; then
        echo "smoke-stdlib: no result files in $dir (the build actions did not run)" >&2
        return 2
    fi
    w=$(mktemp -d "${TMPDIR:-/tmp}/smoke.XXXXXX") || return 2
    for fx in $FIXTURES; do
        n=$((n+1))
        name=$(basename "$fx")
        res="$dir/$name.res"
        if [ ! -s "$res" ]; then echo "  FAIL  $fx (result file missing)"; fails=$((fails+1)); continue; fi
        read -r rc < "$res"
        if [ "$rc" != 0 ]; then echo "  FAIL  $fx (compile failed: $(sed -n 2p "$res"))"; fails=$((fails+1)); continue; fi
        if [ ! -s "$dir/$name.bin" ]; then echo "  FAIL  $fx (compiled program missing)"; fails=$((fails+1)); continue; fi
        cp "$dir/$name.bin" "$w/prog" && chmod +x "$w/prog"
        actual=$(cd "$w" && timeout 10 ./prog </dev/null 2>/dev/null)
        if [ "$actual" != "$EXPECTED" ]; then
            echo "  FAIL  $fx (expected: $EXPECTED; got: $actual)"; fails=$((fails+1))
        fi
    done
    rm -rf "$w"
    if [ "$n" -eq 0 ]; then echo "smoke-stdlib: FAIL (the fixture list is empty)"; return 1; fi
    if [ "$fails" -ne 0 ]; then echo "smoke-stdlib: FAIL ($fails of $n)"; return 1; fi
    echo "smoke-stdlib: PASS"
}

self_test() {
    local T bad=0 fake slow o rc
    # "bad" is in the folder name, as a random name of mktemp had it once: only the
    # name of a file decides what the fake compiler does.
    T=$(mktemp -d "${TMPDIR:-/tmp}/smoke-bad.XXXXXX") || return 2
    fake=$T/fakegoo; slow=$T/slowgoo
    # The fake compiler writes a program that prints the first line of its
    # source, so a fixture chooses its own output. A source named bad* fails.
    printf '%s\n' '#!/bin/sh' 'out=; src=' \
        'while [ $# -gt 0 ]; do case "$1" in -o) out=$2; shift;; *) src=$1;; esac; shift; done' \
        'case "${src##*/}" in *bad*) echo "$src:1:1: error: fake" >&2; exit 1;; esac' \
        'printf "#!/bin/sh\necho \"%s\"\n" "$(head -n 1 "$src")" > "$out"; chmod +x "$out"' > "$fake"
    printf '#!/bin/sh\nsleep 5\n' > "$slow"
    chmod +x "$fake" "$slow"
    mkdir -p "$T/fx/examples" "$T/res"
    echo 'hello, world' > "$T/fx/examples/good.goo"
    echo 'hello, there' > "$T/fx/examples/wrong.goo"
    echo 'x' > "$T/fx/examples/bad.goo"
    run() { # MODE args...: the script under test, in a clean environment
        env -i PATH="$PATH" HOME="${HOME:-/}" TMPDIR="$T" COMPILER="${CC_OVERRIDE:-$fake}" \
            SMOKE_FIXTURES="${FIX:-examples/good.goo}" ${SMOKE_BUILD_TIMEOUT:+SMOKE_BUILD_TIMEOUT="$SMOKE_BUILD_TIMEOUT"} \
            bash "$SELF" "$@"; }
    expect() { # name want_rc pattern output rc
        if [ "$5" -ne "$2" ]; then echo "smoke-stdlib --self-test: FAIL ($1: rc=$5, want $2): $4"; bad=1; return; fi
        if [ -n "$3" ] && ! grep -qF -- "$3" <<<"$4"; then echo "smoke-stdlib --self-test: FAIL ($1: output lacks '$3'): $4"; bad=1; return; fi
        echo "smoke-stdlib --self-test: ok ($1)"
    }
    for n in good wrong bad; do
        run --build-one "$T/fx/examples/$n.goo" "$n.goo" "$T/res/$n.goo.res" "$T/res/$n.goo.bin"; rc=$?
        [ "$rc" -eq 0 ] || { echo "smoke-stdlib --self-test: FAIL (--build-one $n exited $rc, want 0 whatever the verdict)"; bad=1; }
    done
    o=$(FIX=examples/good.goo run --aggregate "$T/res" 2>&1); rc=$?; expect "control" 0 "smoke-stdlib: PASS" "$o" $rc
    o=$(FIX=examples/wrong.goo run --aggregate "$T/res" 2>&1); rc=$?; expect "wrong output" 1 "FAIL  examples/wrong.goo (expected: hello, world; got: hello, there)" "$o" $rc
    o=$(FIX=examples/bad.goo run --aggregate "$T/res" 2>&1); rc=$?; expect "compile failed" 1 "FAIL  examples/bad.goo (compile failed: " "$o" $rc
    o=$(FIX="examples/good.goo examples/absent.goo" run --aggregate "$T/res" 2>&1); rc=$?; expect "missing result" 1 "FAIL  examples/absent.goo (result file missing)" "$o" $rc
    : > "$T/res/good.goo.bin"
    o=$(FIX=examples/good.goo run --aggregate "$T/res" 2>&1); rc=$?; expect "missing program" 1 "FAIL  examples/good.goo (compiled program missing)" "$o" $rc
    mkdir -p "$T/none"
    o=$(FIX=examples/good.goo run --aggregate "$T/none" 2>&1); rc=$?; expect "zero results" 2 "no result files" "$o" $rc
    # R16: a timeout is a failed action that names the fixture and the limit.
    o=$(CC_OVERRIDE="$slow" SMOKE_BUILD_TIMEOUT=1 run --build-one "$T/fx/examples/good.goo" slow.goo "$T/res/slow.goo.res" "$T/res/slow.goo.bin" 2>&1); rc=$?
    expect "build-one timeout" 1 "slow.goo timed out (limit 1 s)" "$o" $rc
    [ ! -e "$T/res/slow.goo.res" ] || { echo "smoke-stdlib --self-test: FAIL (a timeout left a result file)"; bad=1; }
    rm -rf "$T"
    if [ "$bad" -ne 0 ]; then echo "smoke-stdlib --self-test: FAIL"; return 1; fi
    echo "smoke-stdlib --self-test: PASS"
}

SELF="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
case "${1:-}" in
    --build-one)
        [ $# -eq 5 ] || { echo "usage: $0 --build-one FIXTURE REL RES BIN" >&2; exit 2; }
        build_one "$2" "$3" "$4" "$5"; exit $? ;;
    --aggregate)
        [ $# -eq 2 ] || { echo "usage: $0 --aggregate DIR" >&2; exit 2; }
        aggregate "$2"; exit $? ;;
    --self-test) self_test; exit $? ;;
    *) echo "usage: $0 --build-one FIXTURE REL RES BIN | --aggregate DIR | --self-test" >&2; exit 2 ;;
esac
