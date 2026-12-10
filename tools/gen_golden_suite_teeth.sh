#!/usr/bin/env bash
# gen_golden_suite_teeth.sh: write the red controls of the four golden suites
# (tools/teeth/whole-corpus-run/test-golden*.patch).
#
# The three run suites share their fixtures: test-golden and test-golden-poison
# share one -O0 build, and all three read the same expected files. A control
# that edits an existing fixture would turn all three red. Each control
# therefore ADDS one fixture whose verdict differs by suite:
#
#   test-golden         ctl_golden_o0   recurses 50M frames when GOO_ARC_POISON
#                                       is unset. -O0 overflows the stack
#                                       (SIGSEGV), -O2 turns the tail call into
#                                       a loop, a poison run skips the call.
#                                       Red only in the plain -O0 run.
#   test-golden-o2      ctl_golden_o2   recurses with no condition and expects
#                                       the crash (.exit 139, empty stdout).
#                                       -O0 and poison crash as expected. -O2
#                                       runs to the end, so only it is red.
#   test-golden-poison  ctl_golden_env  prints os.Getenv("GOO_ARC_POISON") and
#                                       expects an empty line. It is red only
#                                       when the variable reaches the binary,
#                                       that is, only in the poison run.
#   test-golden-reject  flips the first byte of one .err.txt, so the
#                                       substring is not in the diagnostic.
#
# The same patch turns the Make gate red as well (run_golden.sh reads the same
# files), so tools/family_parity.sh can compare both producers. Run from the
# repository root on a clean tree. The patches are committed. This script is
# committed so a patch can be made again.
set -euo pipefail
unset GIT_DIR GIT_WORK_TREE
cd "$(dirname "$0")/.."
OUT="${TEETH_OUT:-tools/teeth/whole-corpus-run}"
mkdir -p "$OUT"

git diff --quiet HEAD -- examples tests/golden || {
    echo "gen_golden_suite_teeth: examples/ or tests/golden is not clean" >&2; exit 2; }

NEW=()
emit() {  # $1 gate: write the diff of the new and touched files, restore
    git diff HEAD -- "${NEW[@]}" >"$OUT/$1.patch"
    for f in "${NEW[@]}"; do
        git rm -q -f --cached -- "$f" 2>/dev/null || true
        git checkout -q -- "$f" 2>/dev/null || rm -f -- "$f"
    done
    NEW=()
    [ -s "$OUT/$1.patch" ] || { echo "gen_golden_suite_teeth: empty patch for $1" >&2; exit 2; }
}
add() {  # $1 file: mark it intent-to-add so git diff shows it
    NEW+=("$1"); git add -N -- "$1"
}

# test-golden
cat >examples/ctl_golden_o0.goo <<'EOF'
package main

import (
	"fmt"
	"os"
)

// RED CONTROL of test-golden (tools/gen_golden_suite_teeth.sh). The call
// overflows the stack at -O0 and not at -O2, and a poison run skips it.
func down(n int) int {
	if n == 0 {
		return 0
	}
	return down(n - 1)
}

func main() {
	r := 0
	if os.Getenv("GOO_ARC_POISON") == "" {
		r = down(50000000)
	}
	_ = r
	fmt.Println("done")
}
EOF
printf 'done\n' >examples/ctl_golden_o0.expected.txt
add examples/ctl_golden_o0.goo; add examples/ctl_golden_o0.expected.txt
emit test-golden

# test-golden-o2
cat >examples/ctl_golden_o2.goo <<'EOF'
package main

import "fmt"

// RED CONTROL of test-golden-o2 (tools/gen_golden_suite_teeth.sh). The
// fixture expects the -O0 stack overflow (.exit 139, no output). A build at
// -O2 turns the tail call into a loop and prints "done".
func down(n int) int {
	if n == 0 {
		return 0
	}
	return down(n - 1)
}

func main() {
	fmt.Println(down(50000000))
	fmt.Println("done")
}
EOF
: >examples/ctl_golden_o2.expected.txt
printf '139\n' >examples/ctl_golden_o2.exit
add examples/ctl_golden_o2.goo; add examples/ctl_golden_o2.expected.txt; add examples/ctl_golden_o2.exit
emit test-golden-o2

# test-golden-poison
cat >examples/ctl_golden_env.goo <<'EOF'
package main

import (
	"fmt"
	"os"
)

// RED CONTROL of test-golden-poison (tools/gen_golden_suite_teeth.sh). The
// expected output is the line of a run WITHOUT the variable. The poison run
// sets it, so this fixture is red there if and only if the variable reaches
// the binary.
func main() {
	fmt.Println(os.Getenv("GOO_ARC_POISON"))
}
EOF
printf '\n' >examples/ctl_golden_env.expected.txt
add examples/ctl_golden_env.goo; add examples/ctl_golden_env.expected.txt
emit test-golden-poison

# test-golden-reject
f=tests/golden/reject/addrlit-reject-probe.err.txt
[ -s "$f" ] || { echo "gen_golden_suite_teeth: $f is missing" >&2; exit 2; }
printf 'X' | dd of="$f" bs=1 count=1 conv=notrunc status=none
NEW=("$f")
git diff -- "$f" >"$OUT/test-golden-reject.patch"
git checkout -q -- "$f"; NEW=()
[ -s "$OUT/test-golden-reject.patch" ] || { echo "gen_golden_suite_teeth: empty patch" >&2; exit 2; }
echo "gen_golden_suite_teeth: wrote 4 patches in $OUT"
