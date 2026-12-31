#!/usr/bin/env bash
# check.sh: the flow has the same bits as in Go, the memory stays constant, and options that
# make the method unstable are refused.
#
# Usage: demos/fluid/check.sh        compare with expected.txt, which Go made
#        demos/fluid/check.sh --go   build with Go too, and compare it with the same file
#
# It is also the gate //tests/probes:fluid_demo_probe.
#
# expected.txt is the output of `go run demos/fluid/fluid.go -check -frames 400`. A change of
# the solver or of the picture needs a new file, and Go makes it, not Goo.
#
# Exit: 0 all correct, 1 a check failed, 2 a tool is missing.
set -uo pipefail

# Under Bazel the runfiles root is the tree.
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
fi
GOO="${COMPILER:-$ROOT/bin/goo}"
case "$GOO" in /*) ;; *) GOO="$PWD/$GOO" ;; esac
case "${GOO_RUNTIME:-/}" in /*) ;; *) export GOO_RUNTIME="$PWD/$GOO_RUNTIME" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"
SOURCE="$ROOT/demos/fluid/fluid.go"
EXPECTED="$ROOT/demos/fluid/expected.txt"
FRAMES=400
# The cksum of three frames with a picture, `go run demos/fluid/fluid.go -frames 3 | cksum`.
LIVE="675153401 48672"
case "${1:-}" in "" | --go) ;; *) echo "check: unknown argument $1" >&2; exit 2 ;; esac

[ -x "$GOO" ] || { echo "check: no compiler at $GOO (run make lexer first)" >&2; exit 2; }
command -v valgrind >/dev/null || { echo "check: valgrind not found" >&2; exit 2; }
WORK="$(mktemp -d "${TEST_TMPDIR:-${TMPDIR:-/var/tmp}}/fluid.XXXXXX")" || exit 2
trap 'rm -rf "$WORK"' EXIT

fail() { echo "check: FAIL: $1"; exit 1; }

# $1 names the program in $WORK, and $2 is the text for the user.
same_bits() {
	"$WORK/$1" -check -frames "$FRAMES" >"$WORK/$1.out" 2>&1 || fail "$2 stopped: $(tail -1 "$WORK/$1.out")"
	diff "$EXPECTED" "$WORK/$1.out" || fail "$2 differs from expected.txt"
	"$WORK/$1" -frames 3 >"$WORK/$1.live" || fail "$2 stopped in the mode with a picture"
	live="$(cksum <"$WORK/$1.live")"
	[ "$live" = "$LIVE" ] || fail "$2 draws a different picture: $live in place of $LIVE"
	echo "    ok: $2 gives the bits of expected.txt, and the picture"
}

for level in 0 2; do
	"$GOO" "-O$level" -o "$WORK/goo$level" "$SOURCE" >"$WORK/log" 2>&1 || { cat "$WORK/log"; fail "goo -O$level does not build the demo"; }
	same_bits "goo$level" "goo -O$level"
done

if [ "${1:-}" = "--go" ]; then
	command -v go >/dev/null || { echo "check: go not found" >&2; exit 2; }
	go build -o "$WORK/go" "$SOURCE" || fail "go does not build the demo"
	same_bits go "$(go env GOVERSION)"
	if [ "$(go env GOARCH)" = amd64 ]; then
		GOAMD64=v3 go build -o "$WORK/go3" "$SOURCE" || fail "go does not build the demo with GOAMD64=v3"
		same_bits go3 "Go with GOAMD64=v3"
	fi
fi

# A frame that allocates gives a larger number for the longer run. The arguments are options of
# the demo.
allocations() {
	valgrind --leak-check=no "$WORK/goo2" -rows 12 "$@" 2>&1 >/dev/null |
		sed -n 's/.*total heap usage: \([0-9,]*\) allocs.*/\1/p'
}
for mode in "" -check; do
	few="$(allocations -frames 2 $mode)" || fail "the demo stopped under valgrind (2 frames $mode)"
	many="$(allocations -frames 6 $mode)" || fail "the demo stopped under valgrind (6 frames $mode)"
	[ -n "$few" ] || fail "valgrind gave no number of allocations"
	[ "$few" = "$many" ] || fail "2 frames need $few allocations, and 6 frames need $many ($mode)"
	echo "    ok: $few allocations for 2 frames and for 6 frames ${mode:-with a picture}"
done

"$WORK/goo2" -frames 1 -reynolds 151 >"$WORK/refused" 2>&1
status=$?
[ "$status" -eq 2 ] || fail "an unstable Reynolds number gives exit status $status in place of 2"
grep -q 'can be 150 or less' "$WORK/refused" || fail "the refusal does not name the limit"
echo "    ok: an unstable Reynolds number is refused"

echo "check: PASS"
