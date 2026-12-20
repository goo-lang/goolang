#!/usr/bin/env bash
# Run the VQE demo under --sim for seeds 1..N, print the spread, then replay
# the worst seed twice and compare the traces and the outputs.
set -euo pipefail

if [ "$#" -ne 1 ]; then
	echo "usage: $0 <seeds>" >&2
	exit 2
fi
seeds=$1
if ! [[ "$seeds" =~ ^[1-9][0-9]*$ ]]; then
	echo "usage: $0 <seeds>   (seeds: a positive integer)" >&2
	exit 2
fi

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
export GOOROOT=${GOOROOT:-$root}
goo=$root/bin/goo
prog=$here/vqe_h2.goo

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

run_seed() { # seed tracedir outfile
	"$goo" run --sim --seed="$1" --trace-dir="$2" "$prog" >"$3"
}

: >"$work/energies"
for ((s = 1; s <= seeds; s++)); do
	mkdir -p "$work/t$s"
	run_seed "$s" "$work/t$s" "$work/out$s"
	line=$(cat "$work/out$s")
	num='-?[0-9]+\.[0-9]+'
	if ! [[ "$line" =~ ^final\ θ=$num\ estimate=($num)\ exact=($num)$ ]]; then
		echo "seed $s: bad output line: $line" >&2
		exit 1
	fi
	echo "$s ${BASH_REMATCH[2]} ${BASH_REMATCH[1]}" >>"$work/energies"
done

# Columns: seed, exact, estimate. Worst = the highest exact energy; the
# lowest seed wins a tie.
stats() { # column label
	awk -v c="$1" -v label="$2" '
		NR == 1 || $c < min { min = $c }
		NR == 1 || $c > max { max = $c }
		{ sum += $c }
		END { printf "%s: seeds=%d min=%.6f max=%.6f mean=%.6f\n", label, NR, min, max, sum / NR }
	' "$work/energies"
}
stats 2 exact
stats 3 estimate
worst=$(awk 'NR == 1 || $2 > max { max = $2; w = $1 } END { print w }' "$work/energies")
echo "worst seed (highest exact): $worst"

mkdir -p "$work/ra" "$work/rb"
run_seed "$worst" "$work/ra" "$work/outa"
run_seed "$worst" "$work/rb" "$work/outb"

status=0
if cmp "$work/ra/$worst.trace" "$work/rb/$worst.trace"; then
	echo "replay traces: identical"
else
	echo "replay traces: DIFFER" >&2
	status=1
fi
if cmp "$work/outa" "$work/outb"; then
	echo "replay outputs: identical"
else
	echo "replay outputs: DIFFER" >&2
	status=1
fi
exit "$status"
