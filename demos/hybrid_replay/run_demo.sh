#!/usr/bin/env bash
# Run the VQE demo under --sim for seeds 1..N, print the spread, then replay
# the worst seed twice and compare the traces and the outputs.
set -euo pipefail

if [ "$#" -ne 1 ]; then
	echo "usage: $0 <seeds>" >&2
	exit 2
fi
seeds=$1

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
	energy=${line##*energy=}
	echo "$s $energy" >>"$work/energies"
done

# Worst = the highest energy; the lowest seed wins a tie.
awk '
	NR == 1 || $2 > max { max = $2; worst = $1 }
	NR == 1 || $2 < min { min = $2 }
	{ sum += $2 }
	END { printf "seeds=%d min=%.6f max=%.6f mean=%.6f worst_seed=%d\n", NR, min, max, sum / NR, worst }
' "$work/energies" >"$work/summary"
cat "$work/summary"
worst=$(sed -E 's/.*worst_seed=//' "$work/summary")
spread=$(awk 'NR==1{lo=$2;hi=$2} $2<lo{lo=$2} $2>hi{hi=$2} END{print (hi>lo) ? "yes" : "no"}' "$work/energies")
echo "spread: $spread"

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
