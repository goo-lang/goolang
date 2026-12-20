#!/usr/bin/env bash
# sim_quantum_probe.sh: the gates of spec section 7 of the hybrid quantum
# replay plan. One script, one mode for each claim:
#
#   replay    seeds 1..64 of tests/sim_quantum/replay_mix.goo and of the demo:
#             two runs give byte-identical traces (header hash included),
#             stdout and exit code.
#   seed      seeds 1..16 of the demo give at least 2 different outputs, and
#             the qsim.sample trace notes of seed 1 and seed 2 differ. The same
#             seeds of tests/sim_quantum/draws.goo (one goroutine, no schedule
#             to confound) give at least 2 counts, and their qsim.sample notes
#             of seed 1 and seed 2 differ too.
#   schedule  over seeds 1..64 of tests/sim_quantum/order.goo the arrival order
#             of 8 goroutines takes at least 2 values: the seed reaches the
#             scheduler's choice of the next runnable thread.
#   machine   one seed of the demo gives byte-identical traces under
#             GOMAXPROCS=1, GOMAXPROCS=16 and `taskset -c 0`.
#   kernel    the demo's exact optimum (its `scan` mode) equals the smallest
#             eigenvalue of the Hamiltonian that the demo's own source states.
#             The helper pins the term count: every term-shaped line must parse.
#   panic     each of the five panic programs of tests/sim_quantum/panic/
#             exits 2 and prints ONE stderr line, `panic: <message>`, equal to
#             the expected line as a whole.
#   hash      two runs of tests/sim_quantum/ring.goo differ in one early record
#             that later leaves the overflowing trace ring: the header hash
#             must still differ (it covers every record, not only the ring).
#   --self-test  the checks of every mode on canned runs. It runs no compiler
#             and reads no clock.
#
# Usage: scripts/sim_quantum_probe.sh replay|seed|schedule|machine|kernel|panic|hash
#        scripts/sim_quantum_probe.sh --self-test
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own
# tool failure (usage, a missing tool, a build that failed).
#
# HOW A --sim BINARY TAKES ITS SEED. `goo build --sim -o BIN prog.goo` links
# the simulator runtime. The binary reads GOO_SIM_SEED and GOO_SIM_TRACE_DIR
# from its environment (src/runtime/sim/sim_main.c) and writes
# <trace dir>/<seed>.trace: line 1 is the header (workers=, hash= and then
# verdict=), then 56-byte records as text. Each program is built ONCE, in a
# scratch directory, and the binary runs for every seed.
#
# THE VERDICT of a run is its exit code (0 pass). The header label can differ
# for a runtime deadlock, so no gate here reads it.
#
# WHY A GATE IS NOT ONLY "TWO RUNS AGREE". A pair of runs that crash alike
# agree. Every comparison first checks that each run exited 0 and left a
# well-formed trace, and fails when a work list is empty.
#
# THE taskset CASE (ruling R5). taskset is a required tool of `machine`. A
# test sandbox that hides it makes the probe fail under GOO_PROBE_NO_SKIP=1,
# never skip. Where Bazel's hermetic sandbox hides it, drop that case and keep
# GOMAXPROCS=1 and 16: see the comment above machine_case_taskset.

set -u

PROBE="sim-quantum-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
FIXTURES="${SQ_FIXTURES:-$ROOT/tests/sim_quantum}"
DEMO="${SQ_DEMO:-$ROOT/demos/hybrid_replay/vqe_h2.goo}"
# The resolver finds the quantum package under GOOROOT/goostd.
export GOOROOT="${GOOROOT:-$ROOT}"

REPLAY_SEEDS=64
SEED_SEEDS=16
SCHEDULE_SEEDS=64
MACHINE_SEEDS="1 2"
EIG_TOL=1e-6
THETA_TOL=1e-5

# The five panic messages of goostd/quantum/quantum.go, exact text, each with
# the program of tests/sim_quantum/panic/ that raises it. Goo has no recover,
# so a panic case is a whole program and its stderr is the evidence. A Goo
# panic prints one stderr line, `panic: <message>`.
PANIC_CASES='qubit_range|quantum: qubit 5 out of range [0,4)
too_many|quantum: NewCircuit(21): at most 20 qubits
cx_same|quantum: CX(1, 1): control and target are the same qubit
zero_shots|quantum: Run: shots 0, want at least 1
term_len|quantum: term "ZZZ" has 3 letters, circuit has 2 qubits'
PANIC_EXIT=2

die() { echo "$PROBE: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$PROBE: FAIL: $*"; }

require_tool() {
	command -v "$1" >/dev/null 2>&1 || die "$1 is not on PATH (a missing tool fails the gate, it never skips)"
}

# ---------------------------------------------------------------------------
# The checks. Each takes run directories (files: out, code, trace) or plain
# files, prints FAIL lines, and returns 1 when red. They read no machine state,
# so --self-test can feed them canned runs.
# ---------------------------------------------------------------------------

# Line 1 of a trace names workers= and hash= before verdict= (ruling R8).
trace_header_ok() { # trace
	[ -s "$1" ] || return 1
	head -n 1 "$1" | grep -Eq '^# goo-sim trace v1 .* workers=[0-9]+ hash=[0-9a-f]{16} verdict=[^ ]+'
}

header_field() { # trace field
	head -n 1 "$1" | sed -n "s/.* $2=\\([^ ]*\\).*/\\1/p"
}

# A run is usable when it exited 0 and left a well-formed trace.
run_usable() { # label dir
	local label="$1" d="$2" code
	[ -f "$d/code" ] || { red "$label: no exit code was recorded"; return 1; }
	code=$(cat "$d/code")
	[ "$code" = "0" ] || { red "$label: exit code $code, want 0 (a pair that crashes alike agrees)"; return 1; }
	trace_header_ok "$d/trace" || { red "$label: the trace has no header with workers=, hash= and verdict= in that order"; return 1; }
	return 0
}

# Two runs of one seed: trace, stdout and exit code are byte-identical.
check_replay_pair() { # label dirA dirB
	local label="$1" a="$2" b="$3" bad=0
	run_usable "$label (run 1)" "$a" || return 1
	run_usable "$label (run 2)" "$b" || return 1
	if ! cmp -s "$a/trace" "$b/trace"; then
		if cmp -s <(tail -n +2 "$a/trace") <(tail -n +2 "$b/trace"); then
			red "$label: only the header differs: hash=$(header_field "$a/trace" hash) vs hash=$(header_field "$b/trace" hash)"
		else
			red "$label: the traces differ: $(cmp "$a/trace" "$b/trace" 2>&1 | head -n 1)"
		fi
		bad=1
	fi
	if ! cmp -s "$a/out" "$b/out"; then
		red "$label: stdout differs: $(head -c 120 "$a/out" | tr '\n' '|') vs $(head -c 120 "$b/out" | tr '\n' '|')"
		bad=1
	fi
	if [ "$(cat "$a/code")" != "$(cat "$b/code")" ]; then
		red "$label: exit code $(cat "$a/code") vs $(cat "$b/code")"
		bad=1
	fi
	return "$bad"
}

# The qsim.sample notes of a trace: the a= and b= columns, in trace order.
qsim_notes() { # trace
	awk '$4 == "qsim.sample" { print $5, $6 }' "$1"
}

# The number of distinct stdout texts over the runs dir/1 .. dir/n.
distinct_outputs() { # dir n
	local s
	for s in $(seq 1 "$2"); do tr '\n' '|' <"$1/$s/out"; echo; done | sort -u | wc -l
}

# One goroutine and one sample: no schedule can change the answer, so the
# outputs and the qsim.sample notes differ only if the seed reaches the draws.
# The demo alone cannot show that, because its goroutine order also depends on
# the seed.
check_draws_spread() { # dir seeds (at least 2)
	local dir="$1" n="$2" s distinct
	for s in $(seq 1 "$n"); do
		run_usable "draws seed $s" "$dir/$s" || return 1
		grep -Eq '^ones [0-9]+$' "$dir/$s/out" || { red "seed: draws seed $s printed no 'ones <n>' line"; return 1; }
	done
	distinct=$(distinct_outputs "$dir" "$n")
	if [ "$distinct" -lt 2 ]; then
		red "seed: $n seeds of one goroutine and one sample gave $distinct distinct count(s), want at least 2: the seed does not reach the draws"
		return 1
	fi
	# One goroutine: the schedule cannot differ, so equal notes mean equal draws.
	qsim_notes "$dir/1/trace" > "$dir/notes1"
	qsim_notes "$dir/2/trace" > "$dir/notes2"
	if [ ! -s "$dir/notes1" ] || [ ! -s "$dir/notes2" ]; then
		red "seed: draws seed 1 or seed 2 holds no qsim.sample note, so the notes cannot show a difference"
		return 1
	fi
	if cmp -s "$dir/notes1" "$dir/notes2"; then
		red "seed: the qsim.sample notes of seed 1 and seed 2 are equal on the one-goroutine program, so the draws do not differ"
		return 1
	fi
	return 0
}

# dir holds one run directory for each seed, named by the seed. Needs at least
# 2 distinct outputs, and different qsim.sample notes for seeds 1 and 2. On the
# demo the schedule also moves with the seed, so check_draws_spread holds the
# claim that the draws themselves differ.
check_seed_spread() { # dir seeds
	local dir="$1" n="$2" distinct s bad=0
	[ "$n" -ge 2 ] || { red "seed: a spread needs at least 2 seeds"; return 1; }
	for s in $(seq 1 "$n"); do
		run_usable "seed $s" "$dir/$s" || return 1
	done
	distinct=$(distinct_outputs "$dir" "$n")
	if [ "$distinct" -lt 2 ]; then
		red "seed: $n seeds gave $distinct distinct output(s), want at least 2: the seed does not reach the draws"
		bad=1
	fi
	qsim_notes "$dir/1/trace" > "$dir/notes1"
	qsim_notes "$dir/2/trace" > "$dir/notes2"
	if [ ! -s "$dir/notes1" ] || [ ! -s "$dir/notes2" ]; then
		red "seed: seed 1 or seed 2 holds no qsim.sample note, so the notes cannot show a difference"
		return 1
	fi
	if cmp -s "$dir/notes1" "$dir/notes2"; then
		red "seed: the qsim.sample notes of seed 1 and seed 2 are equal"
		bad=1
	fi
	return "$bad"
}

# dir holds one run directory for each seed. Each out is one line
# `order <digits>`. Needs at least 2 distinct orders.
check_schedule_spread() { # dir seeds
	local dir="$1" n="$2" s distinct bad=0
	for s in $(seq 1 "$n"); do
		run_usable "schedule seed $s" "$dir/$s" || return 1
		grep -Eq '^order [0-7]{8}$' "$dir/$s/out" || { red "schedule: seed $s printed no 'order <8 digits>' line"; return 1; }
	done
	distinct=$(for s in $(seq 1 "$n"); do cat "$dir/$s/out"; done | sort -u | wc -l)
	if [ "$distinct" -lt 2 ]; then
		red "schedule: $n seeds gave $distinct arrival order(s), want at least 2: the schedule does not reorder the goroutines"
		bad=1
	fi
	return "$bad"
}

# dir holds the run directories named by the labels that follow. Every run
# must equal the first.
check_machine_equal() { # dir label...
	local dir="$1"; shift
	local first="$1" l bad=0
	[ "$#" -ge 2 ] || { red "machine: a comparison needs at least 2 runs"; return 1; }
	for l in "$@"; do
		run_usable "machine $l" "$dir/$l" || return 1
	done
	for l in "$@"; do
		[ "$l" = "$first" ] && continue
		cmp -s "$dir/$first/trace" "$dir/$l/trace" || { red "machine: the trace under $l differs from the trace under $first: $(cmp "$dir/$first/trace" "$dir/$l/trace" 2>&1 | head -n 1)"; bad=1; }
		cmp -s "$dir/$first/out" "$dir/$l/out" || { red "machine: stdout under $l differs from stdout under $first"; bad=1; }
	done
	return "$bad"
}

# |a - b| <= tol, in awk, so that 1e-6 is a number and not a string.
near() { # a b tol
	awk -v a="$1" -v b="$2" -v t="$3" 'BEGIN { d = a - b; if (d < 0) d = -d; exit !(d <= t) }'
}

# The scan line is `scan θ=<n> exact=<n>`; the helper line is
# `eigen=<n> theta=<n>`.
check_kernel_numbers() { # scan-line helper-line
	local scan="$1" helper="$2" st se he ht bad=0
	st=$(printf '%s\n' "$scan" | sed -n 's/^scan θ=\(-\{0,1\}[0-9.e+-]*\) exact=.*/\1/p')
	se=$(printf '%s\n' "$scan" | sed -n 's/^scan θ=.* exact=\(-\{0,1\}[0-9.e+-]*\)$/\1/p')
	he=$(printf '%s\n' "$helper" | sed -n 's/^eigen=\(-\{0,1\}[0-9.e+-]*\) theta=.*/\1/p')
	ht=$(printf '%s\n' "$helper" | sed -n 's/^eigen=.* theta=\(-\{0,1\}[0-9.e+-]*\)$/\1/p')
	if [ -z "$st" ] || [ -z "$se" ]; then red "kernel: the demo's scan printed '$scan', want 'scan θ=<n> exact=<n>'"; return 1; fi
	if [ -z "$he" ] || [ -z "$ht" ]; then red "kernel: the helper printed '$helper', want 'eigen=<n> theta=<n>'"; return 1; fi
	if ! near "$se" "$he" "$EIG_TOL"; then
		red "kernel: the scan's exact optimum $se is not the smallest eigenvalue $he (tolerance $EIG_TOL)"
		bad=1
	fi
	# The energy alone cannot see a mirrored RY: RY(-t) has the same minimum at
	# -t. The angle of the optimum fixes the sign.
	if ! near "$st" "$ht" "$THETA_TOL"; then
		red "kernel: the scan's optimum at theta=$st is not the ground state's angle $ht (tolerance $THETA_TOL)"
		bad=1
	fi
	return "$bad"
}

# The helper. It reads the five terms from the demo's SOURCE TEXT (the lines
# `{coeff, "PAULIS"}`), builds the matrix with letter j on qubit n-1-j (qubit 0
# is the least significant bit), and finds the smallest eigenvalue with Jacobi
# rotations. It uses no module outside the standard library, and only real
# matrices: a Y term is refused, never guessed. It also prints the angle of the
# demo's ansatz (X(0), RY(1, t), CX(1, 0)) that makes the ground state: the
# ansatz state is cos(t/2)|01> + sin(t/2)|10>, so t = 2 atan2(v[2], v[1]).
write_helper() { # path
	cat > "$1" <<'PY'
import math
import re
import sys

TERM = re.compile(r'\{\s*([-+]?[0-9]*\.?[0-9]+(?:[eE][-+]?[0-9]+)?)\s*,\s*"([IXYZ]+)"\s*\}')


# Any line that LOOKS like a term, parsable or not. A line that LOOKS like a
# term and does not parse would otherwise be dropped without a word, and the
# eigenvalue of the shorter Hamiltonian would be compared.
LOOKS_LIKE_TERM = re.compile(r'\{[^{}]*"[^"]*"\s*\}')


def terms_of(text):
    looks = 0
    found = []
    for line in text.splitlines():
        if LOOKS_LIKE_TERM.search(line):
            looks += 1
        found.extend(TERM.findall(line))
    if looks == 0:
        sys.exit("helper: no line of the source looks like a term {coeff, \"PAULIS\"}")
    if len(found) != looks:
        sys.exit("helper: %d line(s) look like a term and %d parse as {coeff, \"IXYZ letters\"}" % (looks, len(found)))
    if len(found) < 2:
        sys.exit("helper: fewer than 2 terms of the form {coeff, \"PAULIS\"} in the source")
    n = len(found[0][1])
    for _, p in found:
        if len(p) != n:
            sys.exit("helper: the terms differ in length")
        if "Y" in p:
            sys.exit("helper: a Y term makes the matrix complex; this helper handles real matrices only")
    return n, [(float(c), p) for c, p in found]


def single(letter, bit):
    if letter == "I":
        return 1.0
    if letter == "Z":
        return 1.0 if bit == 0 else -1.0
    raise ValueError(letter)


def matrix(n, terms):
    dim = 1 << n
    m = [[0.0] * dim for _ in range(dim)]
    for coeff, paulis in terms:
        for col in range(dim):
            row = col
            val = coeff
            for j, letter in enumerate(paulis):
                q = n - 1 - j  # letter j acts on qubit n-1-j
                bit = (col >> q) & 1
                if letter == "X":
                    row ^= 1 << q
                else:
                    val *= single(letter, bit)
            m[row][col] += val
    return m


def jacobi(a):
    n = len(a)
    a = [r[:] for r in a]
    v = [[1.0 if i == j else 0.0 for j in range(n)] for i in range(n)]
    for _ in range(100):
        off = sum(a[i][j] ** 2 for i in range(n) for j in range(n) if i != j)
        if off < 1e-30:
            break
        for p in range(n - 1):
            for q in range(p + 1, n):
                if abs(a[p][q]) < 1e-300:
                    continue
                theta = (a[q][q] - a[p][p]) / (2.0 * a[p][q])
                t = (1.0 if theta >= 0 else -1.0) / (abs(theta) + math.sqrt(theta * theta + 1.0))
                c = 1.0 / math.sqrt(t * t + 1.0)
                s = t * c
                for k in range(n):
                    akp, akq = a[k][p], a[k][q]
                    a[k][p] = c * akp - s * akq
                    a[k][q] = s * akp + c * akq
                for k in range(n):
                    apk, aqk = a[p][k], a[q][k]
                    a[p][k] = c * apk - s * aqk
                    a[q][k] = s * apk + c * aqk
                for k in range(n):
                    vkp, vkq = v[k][p], v[k][q]
                    v[k][p] = c * vkp - s * vkq
                    v[k][q] = s * vkp + c * vkq
    else:
        sys.exit("helper: Jacobi did not converge")
    return [a[i][i] for i in range(n)], v


def main():
    text = open(sys.argv[1], encoding="utf-8").read()
    n, terms = terms_of(text)
    if n != 2:
        sys.exit("helper: the ansatz angle is derived for 2 qubits only")
    vals, vecs = jacobi(matrix(n, terms))
    k = min(range(len(vals)), key=lambda i: vals[i])
    v = [vecs[r][k] for r in range(len(vals))]
    if v[1] < 0 or (v[1] == 0 and v[2] < 0):
        v = [-x for x in v]
    if abs(v[0]) > 1e-6 or abs(v[3]) > 1e-6:
        sys.exit("helper: the ground state leaves the span of |01> and |10>, so the ansatz cannot reach it")
    theta = 2.0 * math.atan2(v[2], v[1])
    print("eigen=%.12f theta=%.12f" % (vals[k], theta))


main()
PY
}

# The header hash covers every record ever written, not only the ring. Two
# traces of a run whose ring overflowed, with one early record changed: the
# retained rings are equal, and the hashes differ.
check_hash_whole_run() { # traceA traceB
	local a="$1" b="$2" rec ret
	trace_header_ok "$a" || { red "hash: trace A has no well-formed header"; return 1; }
	trace_header_ok "$b" || { red "hash: trace B has no well-formed header"; return 1; }
	rec=$(header_field "$a" records); ret=$(header_field "$a" retained)
	if ! [ "$rec" -gt "$ret" ] 2>/dev/null; then
		red "hash: records=$rec retained=$ret: the ring did not overflow, so the run cannot test the hash"
		return 1
	fi
	if ! cmp -s <(tail -n +2 "$a") <(tail -n +2 "$b"); then
		red "hash: the retained rings differ, so the changed record was not dropped from the ring"
		return 1
	fi
	if [ "$(header_field "$a" hash)" = "$(header_field "$b" hash)" ]; then
		red "hash: a change to a dropped record left hash=$(header_field "$a" hash) unchanged: the hash covers only the ring"
		return 1
	fi
	return 0
}

# One panic program: it exits with the panic code and its stderr is exactly the
# one line `panic: <message>`. A substring match would pass a message that
# gained a prefix, a suffix or a second line.
check_panic_case() { # name message exit-code stderr-file
	local name="$1" msg="$2" code="$3" err="$4"
	if [ "$code" != "$PANIC_EXIT" ]; then
		red "panic: panic/$name.goo exited $code, want the panic code $PANIC_EXIT"
		return 1
	fi
	if ! printf 'panic: %s\n' "$msg" | cmp -s - "$err"; then
		red "panic: panic/$name.goo printed '$(tr '\n' '|' <"$err")', want exactly 'panic: $msg'"
		return 1
	fi
	return 0
}

# ---------------------------------------------------------------------------
# The runs. These read the compiler and the machine.
# ---------------------------------------------------------------------------

W=""
make_work() {
	W="$(mktemp -d)" || die "mktemp -d failed"
	trap 'rm -rf "$W"' EXIT
	mkdir -p "$W/bin"
}

need_compiler() {
	[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"
}

# build_bin <name> <source> [--sim]: one build for each program.
build_bin() {
	local name="$1" src="$2" sim="${3:-}"
	[ -f "$src" ] || die "source $src not found"
	if [ "$sim" = "--sim" ]; then
		"$COMPILER" build --sim -o "$W/bin/$name" "$src" >"$W/bin/$name.log" 2>&1 </dev/null \
			|| { sed 's/^/    /' "$W/bin/$name.log"; die "goo build --sim of $src failed"; }
	else
		"$COMPILER" build -o "$W/bin/$name" "$src" >"$W/bin/$name.log" 2>&1 </dev/null \
			|| { sed 's/^/    /' "$W/bin/$name.log"; die "goo build of $src failed"; }
	fi
}

# run_seed <binary> <seed> <rundir> [command prefix and env words...]: leaves
# out, err, code and trace in the run directory. A trace that is missing is
# left missing, and run_usable reports it.
run_seed() {
	local bin="$1" seed="$2" d="$3"; shift 3
	mkdir -p "$d"
	env GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$d" "$@" "$bin" >"$d/out" 2>"$d/err" </dev/null
	echo $? >"$d/code"
	[ -f "$d/$seed.trace" ] && mv "$d/$seed.trace" "$d/trace"
	return 0
}

# run_seed_arg <binary> <seed> <rundir> <arg>: run_seed for a program that
# takes one argument.
run_seed_arg() {
	local bin="$1" seed="$2" d="$3" arg="$4"
	mkdir -p "$d"
	GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$d" "$bin" "$arg" >"$d/out" 2>"$d/err" </dev/null
	echo $? >"$d/code"
	[ -f "$d/$seed.trace" ] && mv "$d/$seed.trace" "$d/trace"
	return 0
}

mode_replay() {
	local prog name seed bad=0 n=0
	need_compiler; make_work
	for prog in "$FIXTURES/replay_mix.goo" "$DEMO"; do
		name=$(basename "$prog" .goo)
		build_bin "$name" "$prog" --sim
		for seed in $(seq 1 "$REPLAY_SEEDS"); do
			run_seed "$W/bin/$name" "$seed" "$W/r/$name/$seed/a"
			run_seed "$W/bin/$name" "$seed" "$W/r/$name/$seed/b"
			check_replay_pair "$name seed $seed" "$W/r/$name/$seed/a" "$W/r/$name/$seed/b" || bad=1
			# A passing seed keeps no trace: a full ring is 2.5 MB of text.
			[ "$bad" -eq 0 ] && rm -f "$W/r/$name/$seed/a/trace" "$W/r/$name/$seed/b/trace"
			[ "$bad" -eq 0 ] || break
			n=$((n + 1))
		done
		[ "$bad" -eq 0 ] || break
	done
	[ "$bad" -eq 0 ] || exit 1
	[ "$n" -eq $((2 * REPLAY_SEEDS)) ] || die "replay compared $n seed pairs, want $((2 * REPLAY_SEEDS))"
	echo "$PROBE replay: PASS ($n seed pairs of replay_mix and the demo: trace, header hash, stdout and exit code identical)"
}

mode_seed() {
	local seed
	need_compiler; make_work
	build_bin demo "$DEMO" --sim
	build_bin draws "$FIXTURES/draws.goo" --sim
	for seed in $(seq 1 "$SEED_SEEDS"); do
		run_seed "$W/bin/demo" "$seed" "$W/s/$seed"
		run_seed "$W/bin/draws" "$seed" "$W/d/$seed"
	done
	check_seed_spread "$W/s" "$SEED_SEEDS" || exit 1
	check_draws_spread "$W/d" "$SEED_SEEDS" || exit 1
	echo "$PROBE seed: PASS (seeds 1..$SEED_SEEDS of the demo give different outputs, the qsim.sample notes of seeds 1 and 2 differ, and one goroutine's counts and notes differ with the seed)"
}

mode_schedule() {
	local seed
	need_compiler; make_work
	build_bin order "$FIXTURES/order.goo" --sim
	for seed in $(seq 1 "$SCHEDULE_SEEDS"); do
		run_seed "$W/bin/order" "$seed" "$W/o/$seed"
	done
	check_schedule_spread "$W/o" "$SCHEDULE_SEEDS" || exit 1
	echo "$PROBE schedule: PASS ($(cat "$W"/o/*/out | sort -u | wc -l) arrival orders over seeds 1..$SCHEDULE_SEEDS)"
}

# taskset pins the process to one CPU. Where a sandbox hides the tool, this
# case is dropped and the comment at the top says so; here it is required.
machine_case_taskset() { # bin seed rundir
	require_tool taskset
	run_seed "$1" "$2" "$3" taskset -c 0
}

mode_machine() {
	local seed labels="gomaxprocs1 gomaxprocs16 taskset" bad=0
	need_compiler; make_work
	require_tool taskset
	build_bin demo "$DEMO" --sim
	for seed in $MACHINE_SEEDS; do
		run_seed "$W/bin/demo" "$seed" "$W/m/$seed/gomaxprocs1" GOMAXPROCS=1
		run_seed "$W/bin/demo" "$seed" "$W/m/$seed/gomaxprocs16" GOMAXPROCS=16
		machine_case_taskset "$W/bin/demo" "$seed" "$W/m/$seed/taskset"
		# shellcheck disable=SC2086
		check_machine_equal "$W/m/$seed" $labels || bad=1
	done
	[ "$bad" -eq 0 ] || exit 1
	echo "$PROBE machine: PASS (seeds $MACHINE_SEEDS: GOMAXPROCS=1, GOMAXPROCS=16 and taskset -c 0 give identical traces)"
}

mode_kernel() {
	local scan helper bad=0
	need_compiler; make_work
	require_tool python3
	build_bin demo_plain "$DEMO"
	scan=$("$W/bin/demo_plain" scan 2>"$W/scan.err") || { cat "$W/scan.err"; die "the demo's scan mode failed"; }
	write_helper "$W/helper.py"
	helper=$(python3 -I "$W/helper.py" "$DEMO" 2>"$W/helper.err") || { red "kernel: the helper refused the demo: $(cat "$W/helper.err")"; exit 1; }
	echo "    scan:   $scan"
	echo "    helper: $helper"
	check_kernel_numbers "$scan" "$helper" || bad=1
	[ "$bad" -eq 0 ] || exit 1
	echo "$PROBE kernel: PASS (the scan optimum equals the smallest eigenvalue of the demo's own terms, at the same angle)"
}

mode_panic() {
	local f name msg code count=0 bad=0
	need_compiler; make_work
	# Every panic program has an expectation, and every expectation a program.
	for f in "$FIXTURES"/panic/*.goo; do
		name=$(basename "$f" .goo)
		printf '%s\n' "$PANIC_CASES" | grep -q "^$name|" || { red "panic: panic/$name.goo has no expected message"; bad=1; }
	done
	while IFS='|' read -r name msg; do
		[ -n "$name" ] || continue
		count=$((count + 1))
		[ -f "$FIXTURES/panic/$name.goo" ] || { red "panic: no program panic/$name.goo"; bad=1; continue; }
		build_bin "panic_$name" "$FIXTURES/panic/$name.goo"
		"$W/bin/panic_$name" >"$W/p_$name.out" 2>"$W/p_$name.err" </dev/null
		code=$?
		check_panic_case "$name" "$msg" "$code" "$W/p_$name.err" || bad=1
	done <<EOF
$PANIC_CASES
EOF
	[ "$count" -eq 5 ] || die "the panic table holds $count cases, want 5"
	[ "$bad" -eq 0 ] || exit 1
	echo "$PROBE panic: PASS ($count panic programs: exit $PANIC_EXIT and the whole stderr line equal to 'panic: <message>')"
}

# ring.goo takes "x" or "i": two circuits with the same draws and the same
# record count, one record near the start different. The later 40000 lock
# pairs push that record out of the 65536-record ring.
mode_hash() {
	local d
	need_compiler; make_work
	build_bin ring "$FIXTURES/ring.goo" --sim
	d="$W/h"
	run_seed_arg "$W/bin/ring" 1 "$d/x" x
	run_seed_arg "$W/bin/ring" 1 "$d/i" i
	run_usable "hash x" "$d/x" || exit 1
	run_usable "hash i" "$d/i" || exit 1
	check_hash_whole_run "$d/x/trace" "$d/i/trace" || exit 1
	echo "$PROBE hash: PASS (a change to a record that left the ring changes the header hash)"
}

# ---------------------------------------------------------------------------
# --self-test: each mode's check on canned runs. It runs with a fixed PATH and
# reads no clock, no compiler and no machine state. The live half of the
# whole-run hash check is the `hash` mode, a gate of its own.
# ---------------------------------------------------------------------------

# A canned run: dir, trace body line, output, code, hash.
mk_run() { # dir out code hash [records retained] [body]
	local d="$1" out="$2" code="$3" hash="$4" rec="${5:-3}" ret="${6:-3}" body="${7:-1 1000 1 lock 0}"
	mkdir -p "$d"
	printf '%s\n' "$out" >"$d/out"
	printf '%s\n' "$code" >"$d/code"
	{
		printf '# goo-sim trace v1 seed=1 steps=3 now_ns=3000 records=%s retained=%s workers=8 hash=%s verdict=pass detail=main returned\n' "$rec" "$ret" "$hash"
		printf '# step now_ns thread what choice\n'
		printf '%s\n' "$body"
		printf '2 2000 1 qsim.sample a=1 b=%s\n' "$hash"
	} >"$d/trace"
}

ST_FAILS=0
# expect <name> <want-exit> <message-fragment> <command...>: the command runs
# in a subshell; its exit code and output are the evidence.
expect() {
	local name="$1" want="$2" frag="$3"; shift 3
	local out rc
	out=$("$@" 2>&1); rc=$?
	if [ "$rc" -ne "$want" ]; then
		echo "$PROBE --self-test: FAIL ($name: exit $rc, want $want)"; printf '%s\n' "$out" | sed 's/^/        /'
		ST_FAILS=$((ST_FAILS + 1)); return
	fi
	if [ -n "$frag" ] && ! printf '%s' "$out" | grep -qF -- "$frag"; then
		echo "$PROBE --self-test: FAIL ($name: output lacks '$frag')"; printf '%s\n' "$out" | sed 's/^/        /'
		ST_FAILS=$((ST_FAILS + 1)); return
	fi
	echo "    ok: $name"
}

self_test_canned() {
	local t="$W/st"
	# replay: a matching pair passes; one byte, the header hash alone, stdout
	# alone and the exit code alone each fail.
	mk_run "$t/r_ok/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_ok/b" "out" 0 aaaaaaaaaaaaaaaa
	expect "replay: a matching pair is green" 0 "" check_replay_pair "canned" "$t/r_ok/a" "$t/r_ok/b"
	mk_run "$t/r_byte/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_byte/b" "out" 0 aaaaaaaaaaaaaaaa "" "" "1 1001 1 lock 0"
	expect "replay: one trace byte differs" 1 "FAIL: canned: the traces differ" check_replay_pair canned "$t/r_byte/a" "$t/r_byte/b"
	mk_run "$t/r_hash/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_hash/b" "out" 0 bbbbbbbbbbbbbbbb
	# The b= note also holds the hash, so build a pair whose ONLY difference is
	# the header hash.
	cp "$t/r_hash/a/trace" "$t/r_hash/b/trace"
	sed -i '1s/hash=aaaaaaaaaaaaaaaa/hash=bbbbbbbbbbbbbbbb/' "$t/r_hash/b/trace"
	expect "replay: the header hash alone differs" 1 "only the header differs: hash=aaaaaaaaaaaaaaaa vs hash=bbbbbbbbbbbbbbbb" check_replay_pair canned "$t/r_hash/a" "$t/r_hash/b"
	mk_run "$t/r_out/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_out/b" "ouu" 0 aaaaaaaaaaaaaaaa
	expect "replay: stdout differs" 1 "FAIL: canned: stdout differs" check_replay_pair canned "$t/r_out/a" "$t/r_out/b"
	mk_run "$t/r_code/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_code/b" "out" 11 aaaaaaaaaaaaaaaa
	expect "replay: a run that fails is red even when it fails alike" 1 "exit code 11, want 0" check_replay_pair canned "$t/r_code/a" "$t/r_code/b"
	mk_run "$t/r_empty/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_empty/b" "out" 0 aaaaaaaaaaaaaaaa
	: >"$t/r_empty/a/trace"; : >"$t/r_empty/b/trace"
	expect "replay: two empty traces are not equal, they are missing" 1 "no header with workers=, hash= and verdict=" check_replay_pair canned "$t/r_empty/a" "$t/r_empty/b"
	mk_run "$t/r_order/a" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/r_order/b" "out" 0 aaaaaaaaaaaaaaaa
	sed -i '1s/workers=8 hash=aaaaaaaaaaaaaaaa verdict=pass/verdict=pass workers=8 hash=aaaaaaaaaaaaaaaa/' "$t/r_order/a/trace" "$t/r_order/b/trace"
	expect "replay: a header with verdict= before hash= is refused" 1 "in that order" check_replay_pair canned "$t/r_order/a" "$t/r_order/b"

	# seed
	local s
	for s in 1 2 3; do mk_run "$t/sd_ok/$s" "est $s" 0 "000000000000000$s"; done
	expect "seed: different outputs and notes are green" 0 "" check_seed_spread "$t/sd_ok" 3
	for s in 1 2 3; do mk_run "$t/sd_same/$s" "est 1" 0 "000000000000000$s"; done
	expect "seed: equal outputs are red" 1 "gave 1 distinct output(s)" check_seed_spread "$t/sd_same" 3
	for s in 1 2 3; do mk_run "$t/sd_notes/$s" "est $s" 0 "0000000000000001"; done
	expect "seed: equal notes are red" 1 "qsim.sample notes of seed 1 and seed 2 are equal" check_seed_spread "$t/sd_notes" 3
	for s in 1 2 3; do mk_run "$t/sd_none/$s" "est $s" 0 "000000000000000$s"; sed -i '/qsim.sample/d' "$t/sd_none/$s/trace"; done
	expect "seed: a trace with no notes is red, not equal" 1 "holds no qsim.sample note" check_seed_spread "$t/sd_none" 3

	for s in 1 2 3; do mk_run "$t/dr_ok/$s" "ones 49$s" 0 "000000000000000$s"; done
	expect "seed: one goroutine, different counts are green" 0 "" check_draws_spread "$t/dr_ok" 3
	for s in 1 2 3; do mk_run "$t/dr_same/$s" "ones 500" 0 "000000000000000$s"; done
	expect "seed: one goroutine, equal counts are red" 1 "gave 1 distinct count(s)" check_draws_spread "$t/dr_same" 3
	for s in 1 2 3; do mk_run "$t/dr_bad/$s" "count 500" 0 "000000000000000$s"; done
	expect "seed: one goroutine, a malformed line is red" 1 "printed no 'ones <n>' line" check_draws_spread "$t/dr_bad" 3
	# Different counts but one hash in every note: the counts alone would pass.
	for s in 1 2 3; do mk_run "$t/dr_notes/$s" "ones 49$s" 0 "0000000000000001"; done
	expect "seed: one goroutine, equal notes are red" 1 "notes of seed 1 and seed 2 are equal on the one-goroutine program" check_draws_spread "$t/dr_notes" 3
	for s in 1 2 3; do mk_run "$t/dr_none/$s" "ones 49$s" 0 "000000000000000$s"; sed -i '/qsim.sample/d' "$t/dr_none/$s/trace"; done
	expect "seed: one goroutine, a trace with no notes is red" 1 "holds no qsim.sample note" check_draws_spread "$t/dr_none" 3

	# schedule
	for s in 1 2 3; do mk_run "$t/sc_ok/$s" "order 0123456$((s + 3))" 0 "000000000000000$s"; done
	expect "schedule: two orders are green" 0 "" check_schedule_spread "$t/sc_ok" 3
	for s in 1 2 3; do mk_run "$t/sc_same/$s" "order 01234567" 0 "000000000000000$s"; done
	expect "schedule: one order is red" 1 "gave 1 arrival order(s)" check_schedule_spread "$t/sc_same" 3
	for s in 1 2 3; do mk_run "$t/sc_bad/$s" "order 0123" 0 "000000000000000$s"; done
	expect "schedule: a malformed line is red" 1 "printed no 'order <8 digits>' line" check_schedule_spread "$t/sc_bad" 3

	# machine
	mk_run "$t/m_ok/x" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/m_ok/y" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/m_ok/z" "out" 0 aaaaaaaaaaaaaaaa
	expect "machine: three equal runs are green" 0 "" check_machine_equal "$t/m_ok" x y z
	mk_run "$t/m_bad/x" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/m_bad/y" "out" 0 aaaaaaaaaaaaaaaa; mk_run "$t/m_bad/z" "out" 0 aaaaaaaaaaaaaaaa "" "" "1 1001 1 lock 0"
	expect "machine: one run that differs is red and named" 1 "the trace under z differs from the trace under x" check_machine_equal "$t/m_bad" x y z

	# kernel numbers
	expect "kernel: equal numbers are green" 0 "" check_kernel_numbers "scan θ=-0.2235369788 exact=-1.8572750302" "eigen=-1.857275030000 theta=-0.223536978000"
	expect "kernel: 2e-6 apart in energy is red" 1 "is not the smallest eigenvalue" check_kernel_numbers "scan θ=-0.2235 exact=-1.857273" "eigen=-1.857275030000 theta=-0.223500000000"
	expect "kernel: a mirrored angle is red" 1 "is not the ground state's angle" check_kernel_numbers "scan θ=0.2235 exact=-1.857275030" "eigen=-1.857275030000 theta=-0.223500000000"
	expect "kernel: a garbled scan line is red" 1 "want 'scan θ=<n> exact=<n>'" check_kernel_numbers "final θ=-0.2 estimate=-1.8 exact=-1.8" "eigen=-1.857275030000 theta=-0.2235"

	# kernel helper: the demo's five terms give numpy's eigenvalue, and a
	# changed term changes it.
	cat >"$t/h2.goo" <<'GOO'
	return []quantum.Term{
		{-1.052373245772859, "II"},
		{0.39793742484318045, "IZ"},
		{-0.39793742484318045, "ZI"},
		{-0.01128010425623538, "ZZ"},
		{0.18093119978423156, "XX"},
	}
GOO
	sed 's/0.18093119978423156/0.28093119978423156/' "$t/h2.goo" >"$t/h2_changed.goo"
	sed 's/"XX"/"YY"/' "$t/h2.goo" >"$t/h2_y.goo"
	sed 's/"ZZ"/"ZZZ"/' "$t/h2.goo" >"$t/h2_len.goo"
	write_helper "$t/helper.py"
	expect "helper: the demo's terms give -1.857275030 at theta -0.2235" 0 "eigen=-1.857275030" python3 -I "$t/helper.py" "$t/h2.goo"
	expect "helper: the angle of the ground state" 0 "theta=-0.2235369" python3 -I "$t/helper.py" "$t/h2.goo"
	expect "helper: a changed coefficient changes the eigenvalue" 0 "eigen=-1.8" python3 -I "$t/helper.py" "$t/h2_changed.goo"
	if python3 -I "$t/helper.py" "$t/h2_changed.goo" | grep -qF "eigen=-1.857275030"; then
		echo "$PROBE --self-test: FAIL (helper: a changed term left the eigenvalue unchanged)"; ST_FAILS=$((ST_FAILS + 1))
	else echo "    ok: helper: the changed eigenvalue differs"; fi
	expect "helper: a Y term is refused" 1 "a Y term makes the matrix complex" python3 -I "$t/helper.py" "$t/h2_y.goo"
	expect "helper: terms of unequal length are refused" 1 "the terms differ in length" python3 -I "$t/helper.py" "$t/h2_len.goo"
	# A term-shaped line that does not parse is an error, never a dropped term.
	sed 's/"XX"/"XQ"/' "$t/h2.goo" >"$t/h2_badletter.goo"
	sed 's/0.18093119978423156/0.18.09/' "$t/h2.goo" >"$t/h2_badnum.goo"
	sed 's/{0.18093119978423156, "XX"}/{0.18093119978423156 "XX"}/' "$t/h2.goo" >"$t/h2_nocomma.goo"
	expect "helper: a term with a bad letter is refused" 1 "5 line(s) look like a term and 4 parse" python3 -I "$t/helper.py" "$t/h2_badletter.goo"
	expect "helper: a term with a bad number is refused" 1 "5 line(s) look like a term and 4 parse" python3 -I "$t/helper.py" "$t/h2_badnum.goo"
	expect "helper: a term with no comma is refused" 1 "5 line(s) look like a term and 4 parse" python3 -I "$t/helper.py" "$t/h2_nocomma.goo"
	printf 'func hamiltonian() []quantum.Term {\n\treturn nil\n}\n' >"$t/h2_none.goo"
	expect "helper: a file with no terms is refused" 1 "no line of the source looks like a term" python3 -I "$t/helper.py" "$t/h2_none.goo"

	# panic: the whole stderr line and the exit code.
	local pm='quantum: qubit 5 out of range [0,4)'
	mkdir -p "$t/pn"
	printf 'panic: %s\n' "$pm" >"$t/pn/ok.err"
	printf 'panic: %s extra\n' "$pm" >"$t/pn/suffix.err"
	printf 'note: panic: %s\n' "$pm" >"$t/pn/prefix.err"
	printf 'panic: %s\ngoroutine 1 [running]:\n' "$pm" >"$t/pn/second.err"
	printf '%s\n' "$pm" >"$t/pn/noword.err"
	: >"$t/pn/empty.err"
	expect "panic: the exact line and exit 2 are green" 0 "" check_panic_case qubit_range "$pm" 2 "$t/pn/ok.err"
	expect "panic: a message with a suffix is red" 1 "want exactly 'panic: $pm'" check_panic_case qubit_range "$pm" 2 "$t/pn/suffix.err"
	expect "panic: a message with a prefix is red" 1 "want exactly 'panic: $pm'" check_panic_case qubit_range "$pm" 2 "$t/pn/prefix.err"
	expect "panic: a second line is red" 1 "want exactly 'panic: $pm'" check_panic_case qubit_range "$pm" 2 "$t/pn/second.err"
	expect "panic: a line with no 'panic: ' is red" 1 "want exactly 'panic: $pm'" check_panic_case qubit_range "$pm" 2 "$t/pn/noword.err"
	expect "panic: an empty stderr is red" 1 "want exactly 'panic: $pm'" check_panic_case qubit_range "$pm" 2 "$t/pn/empty.err"
	expect "panic: the right line with exit 0 is red" 1 "exited 0, want the panic code 2" check_panic_case qubit_range "$pm" 0 "$t/pn/ok.err"
	expect "panic: the right line with exit 1 is red" 1 "exited 1, want the panic code 2" check_panic_case qubit_range "$pm" 1 "$t/pn/ok.err"

	# hash (canned): the check itself.
	mk_run "$t/h_ok/a" "o" 0 aaaaaaaaaaaaaaaa 70000 65536; mk_run "$t/h_ok/b" "o" 0 bbbbbbbbbbbbbbbb 70000 65536
	cp "$t/h_ok/a/trace" "$t/h_ok/b/trace"; sed -i '1s/hash=aaaaaaaaaaaaaaaa/hash=bbbbbbbbbbbbbbbb/' "$t/h_ok/b/trace"
	expect "hash: equal rings and different hashes are green" 0 "" check_hash_whole_run "$t/h_ok/a/trace" "$t/h_ok/b/trace"
	expect "hash: a hash that covers only the ring is red" 1 "the hash covers only the ring" check_hash_whole_run "$t/h_ok/a/trace" "$t/h_ok/a/trace"
	mk_run "$t/h_small/a" "o" 0 aaaaaaaaaaaaaaaa; cp "$t/h_small/a/trace" "$t/h_small/b"; sed -i '1s/hash=aaaaaaaaaaaaaaaa/hash=bbbbbbbbbbbbbbbb/' "$t/h_small/b"
	expect "hash: a run that did not overflow the ring proves nothing" 1 "the ring did not overflow" check_hash_whole_run "$t/h_small/a/trace" "$t/h_small/b"
	mk_run "$t/h_diff/a" "o" 0 aaaaaaaaaaaaaaaa 70000 65536; mk_run "$t/h_diff/b" "o" 0 bbbbbbbbbbbbbbbb 70000 65536 "1 1001 1 lock 0"
	expect "hash: rings that differ prove nothing" 1 "the retained rings differ" check_hash_whole_run "$t/h_diff/a/trace" "$t/h_diff/b/trace"
}

self_test() {
	local orig_path="$PATH"
	make_work
	mkdir -p "$W/st"
	echo "$PROBE --self-test: canned runs (fixed PATH, no compiler, no clock)"
	PATH=/usr/bin:/bin
	require_tool python3
	require_tool awk
	require_tool cmp
	self_test_canned
	PATH="$orig_path"
	if [ "$ST_FAILS" -ne 0 ]; then
		echo "$PROBE --self-test: FAIL ($ST_FAILS canned check(s))"
		exit 1
	fi
	echo "$PROBE --self-test: PASS"
	exit 0
}

case "${1:-}" in
	replay) mode_replay ;;
	seed) mode_seed ;;
	schedule) mode_schedule ;;
	machine) mode_machine ;;
	kernel) mode_kernel ;;
	panic) mode_panic ;;
	hash) mode_hash ;;
	--self-test) self_test ;;
	*) echo "usage: $0 replay|seed|schedule|machine|kernel|panic|hash | --self-test" >&2; exit 2 ;;
esac
