#!/usr/bin/env bash
# sim_extern_probe.sh: --sim refuses a call of a C function.
#
# Usage: scripts/sim_extern_probe.sh
#        scripts/sim_extern_probe.sh --self-test
#
# The simulator controls the time, the scheduler, the network and the files of a program,
# and it cannot control C code: a C function can read the clock, block the thread or change
# a file of the computer. So one seed would not always give one run. The compiler refuses
# the call and names its place. --sim-allow-extern permits it, and the replay line keeps
# that option.
#
# --self-test runs the rows with a compiler that accepts each program, and each row that
# wants a refusal must fail.
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own tool failure.
set -u
ulimit -c 0 2>/dev/null

PROBE="sim-extern-probe"
die() { echo "$PROBE: FATAL: $*" >&2; exit 2; }
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"

W="$(mktemp -d)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT

fails=0
# $1 label, $2 exit code, $3 regular expression for a line of the output, then the arguments.
row() {
	local label="$1" want="$2" re="$3" code; shift 3
	"$COMPILER" "$@" >"$W/out" 2>&1 </dev/null; code=$?
	if [ "$code" -eq "$want" ] && grep -Eq "$re" "$W/out"; then
		echo "    ok: $label"
	else
		echo "$PROBE: FAIL: $label: exit $code, want $want and a line with '$re': $(head -5 "$W/out" | tr '\n' '|')"
		fails=$((fails + 1))
	fi
}

refused_rows() {
	local refused="error: extern \"C\": --sim cannot control the C function 'labs'"
	row "build refuses the call" 1 "extern_call.goo:13:14: $refused" build --sim -o "$W/p" extern_call.goo
	row "run refuses the call" 1 "extern_call.goo:13:14: $refused" run --sim --trace-dir="$W/t" extern_call.goo
	row "test refuses a call in the package" 1 "pkg_extern.goo:7:9: $refused" test --sim --trace-dir="$W/t" pkg_extern
	row "the option needs --sim" 1 '^goo: error: --sim-allow-extern needs --sim$' run --sim-allow-extern extern_call.goo
}

cd "$ROOT/tests/sim_cli" || die "cannot enter $ROOT/tests/sim_cli"
if [ "${1:-}" = "--self-test" ]; then
	printf '#!/usr/bin/env bash\necho 42\n' >"$W/goo"; chmod +x "$W/goo"
	COMPILER="$W/goo"
	refused_rows >"$W/said"
	want="$(grep -c '^	row ' <(declare -f refused_rows | sed 's/^    /	/'))"
	[ "$fails" -ge 4 ] && [ "$fails" -eq "$want" ] || { cat "$W/said"; echo "$PROBE --self-test: FAIL: $fails of $want rows are red"; exit 1; }
	fails=0
	row "a line that occurs is green" 0 '^42$' >/dev/null
	[ "$fails" -eq 0 ] || { echo "$PROBE --self-test: FAIL: a correct row is red"; exit 1; }
	echo "$PROBE --self-test: PASS"
	exit 0
fi
[ "$#" -eq 0 ] || die "usage: $0 [--self-test]"
[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"

refused_rows
row "a declaration is accepted" 0 '^no call$' run --sim --trace-dir="$W/t" extern_declared.goo
row "run with the option" 0 '^42$' run --sim --sim-allow-extern --trace-dir="$W/t" extern_call.goo
row "the replay line of run" 3 'replay: goo run --sim --seed=1 --sim-workers=8 --sim-allow-extern ' \
	run --sim --sim-allow-extern --trace-dir="$W/t" extern_call.goo -- fail
row "the replay line of test" 1 'replay: goo test --sim --seeds=1 --first-seed=1 --sim-workers=8 --sim-allow-extern pkg_extern$' \
	test --sim --sim-allow-extern --trace-dir="$W/t" pkg_extern

if [ "$fails" -eq 0 ]; then echo "$PROBE: PASS"; else echo "$PROBE: FAIL: $fails row(s)"; exit 1; fi
