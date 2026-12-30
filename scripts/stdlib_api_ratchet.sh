#!/usr/bin/env bash
# Gate T-4 stdlib-api-ratchet (trusted-stdlib design section 7).
#
# The metric: scripts/stdlib-coverage.py --counts prints two lines,
#     linux-amd64 <covered>/<total>
#     application <covered>/<total>
# A symbol is COVERED only when scripts/check_stdlib_coverage.sh finds a
# golden fixture or a goostd test that calls it (anti-goal A4). A symbol that
# is merely vendored does not count.
#
# The gate: tests/stdlib/api-floor.txt holds one line,
#     linux-amd64 <count> application <count>
# The gate fails when either covered count falls below its floor, and when the
# measurement produces nothing. A package task raises the floor in the same
# commit that adds the coverage.
#
# An emitted import path that is neither in the API snapshot nor Goo-only fails
# the gate (FAIL[import-path]): such a path would drop its rows silently.
#
# Usage: stdlib_api_ratchet.sh [--self-test]
# Exit codes are read directly, never through a pipe.
set -u

# Under Bazel the script runs through a launcher in tests/probes/, so the
# directory of the script is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
FLOOR_REL="tests/stdlib/api-floor.txt"

# The gate never skips: it needs python3 and bash only (the API denominator is
# a committed snapshot, so no Go is needed). A missing python3 is a FAIL
# whether or not GOO_PROBE_NO_SKIP is set, because a skip would read as a pass.
if ! command -v python3 >/dev/null 2>&1; then
	echo "stdlib-api-ratchet: FAIL (python3 not found; this gate has no skip, GOO_PROBE_NO_SKIP=${GOO_PROBE_NO_SKIP:-0})"
	exit 1
fi

# gate ROOT: run the ratchet against the tree at ROOT. The FAIL tag is what the
# self-test matches, so each fault must be refused for its own reason.
gate() {
	local root=$1 out rc lin app flin fapp
	out=$(python3 "$root/scripts/stdlib-coverage.py" --counts 2>&1)
	rc=$?
	if [ "$rc" -eq 3 ]; then
		echo "stdlib-api-ratchet: FAIL[import-path] an emitted import path is neither in the snapshot nor Goo-only"
		printf '%s\n' "$out" | sed -n '1,20p'
		return 1
	fi
	if [ "$rc" -ne 0 ]; then
		echo "stdlib-api-ratchet: FAIL[nothing] the measurement exited $rc"
		printf '%s\n' "$out" | sed -n '1,20p'
		return 1
	fi
	lin=$(printf '%s\n' "$out" | sed -nE 's#^linux-amd64 ([0-9]+)/[0-9]+$#\1#p')
	app=$(printf '%s\n' "$out" | sed -nE 's#^application ([0-9]+)/[0-9]+$#\1#p')
	if [ -z "$lin" ] || [ -z "$app" ] || [ "$lin" -eq 0 ]; then
		echo "stdlib-api-ratchet: FAIL[nothing] the measurement produced nothing (linux-amd64='${lin}' application='${app}')"
		return 1
	fi
	if [ ! -f "$root/$FLOOR_REL" ]; then
		echo "stdlib-api-ratchet: FAIL[floor-file] $FLOOR_REL is missing"
		return 1
	fi
	local k1 k2
	read -r k1 flin k2 fapp < "$root/$FLOOR_REL"
	case "$k1 $k2" in
	'linux-amd64 application') ;;
	*)
		echo "stdlib-api-ratchet: FAIL[floor-file] $FLOOR_REL is not 'linux-amd64 <n> application <n>'"
		return 1
		;;
	esac
	case "$flin" in '' | *[!0-9]*) flin='' ;; esac
	case "$fapp" in '' | *[!0-9]*) fapp='' ;; esac
	if [ -z "$flin" ] || [ -z "$fapp" ]; then
		echo "stdlib-api-ratchet: FAIL[floor-file] $FLOOR_REL is not 'linux-amd64 <n> application <n>'"
		return 1
	fi
	local bad=0
	if [ "$lin" -lt "$flin" ]; then
		echo "stdlib-api-ratchet: FAIL[floor] linux-amd64 count $lin is below the floor $flin"
		bad=1
	fi
	if [ "$app" -lt "$fapp" ]; then
		echo "stdlib-api-ratchet: FAIL[floor] application count $app is below the floor $fapp"
		bad=1
	fi
	[ "$bad" -eq 0 ] || return 1
	echo "stdlib-api-ratchet: PASS (linux-amd64 $lin >= $flin, application $app >= $fapp)"
}

if [ "${1:-}" != "--self-test" ]; then
	gate "$ROOT"
	exit $?
fi

# --- self-test: each fault in a temporary copy ------------------------------
# The copy holds what the metric reads (src/types whole). Each fault must (1) change the
# copy, which it proves before it runs the gate, and (2) be refused with its
# OWN tag, so a gate that fails for another reason is not accepted as RED.
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
FAILS=0
bad() { echo "self-test FAIL: $*"; FAILS=$((FAILS + 1)); }

fresh_copy() {
	local d=$1
	mkdir -p "$d/scripts" "$d/src/types" "$d/tests"
	cp "$ROOT"/scripts/stdlib-coverage.py "$ROOT"/scripts/check_stdlib_coverage.sh \
		"$ROOT"/scripts/goostd_pkg_dirs.sh "$d/scripts/"
	# All of src/types, not the files check_stdlib_coverage.sh reads today: a
	# second list here went stale when that script began to read
	# expression_helpers.c (0f1e9e61; now const_fold.c), and every fault then failed with
	# "source file moved" instead of its own tag. The directory is 1.4 MB.
	cp "$ROOT"/src/types/*.c "$ROOT"/src/types/*.h "$d/src/types/"
	# -L: under Bazel the data arrives as symlinks into the source tree, and a
	# copy of a symlink would send each fault through it into the real files.
	cp -RL "$ROOT/examples" "$ROOT/goostd" "$d/"
	cp -RL "$ROOT/tests/stdlib" "$d/tests/"
}

# expect_red NAME DIR TAG: the gate must fail and print FAIL[TAG].
expect_red() {
	local name=$1 dir=$2 tag=$3 out rc
	out=$(gate "$dir" 2>&1)
	rc=$?
	if [ "$rc" -eq 0 ]; then
		bad "$name: gate passed, expected FAIL[$tag]"
	elif ! printf '%s\n' "$out" | grep -q "FAIL\[$tag\]"; then
		bad "$name: gate failed for another reason: $(printf '%s\n' "$out" | sed -n 1p)"
	else
		echo "self-test ok: $name -> FAIL[$tag]"
	fi
}

# (d) control: the unchanged tree must pass.
D="$TMP/control"
fresh_copy "$D"
if out=$(gate "$D" 2>&1); then
	echo "self-test ok: (d) unchanged tree -> PASS"
else
	bad "(d) unchanged tree must pass: $out"
fi

# (a) delete the only golden fixture that calls a counted symbol.
D="$TMP/a"
fresh_copy "$D"
sole=$(python3 "$D/scripts/stdlib-coverage.py" --counts --sole-callers 2>/dev/null |
	awk -F'\t' '$1=="SOLE" && $4 ~ /^examples\/[^\/]*\.goo$/ {print $4; exit}')
if [ -z "$sole" ] || [ ! -f "$D/$sole" ]; then
	bad "(a) no golden fixture is the only caller of a counted symbol; cannot build the fault"
else
	rm -f "$D/$sole" "$D/${sole%.goo}.expected.txt"
	if [ -e "$D/$sole" ]; then
		bad "(a) the mutation did not remove $sole"
	else
		expect_red "(a) delete $sole, the only caller of a counted symbol" "$D" floor
	fi
fi

# (b) floor one above the count, once for each of the two counts.
for which in linux application; do
	D="$TMP/b-$which"
	fresh_copy "$D"
	read -r _ flin _ fapp < "$D/$FLOOR_REL"
	if [ "$which" = linux ]; then
		printf 'linux-amd64 %d application %d\n' $((flin + 1)) "$fapp" > "$D/$FLOOR_REL"
	else
		printf 'linux-amd64 %d application %d\n' "$flin" $((fapp + 1)) > "$D/$FLOOR_REL"
	fi
	if cmp -s "$D/$FLOOR_REL" "$ROOT/$FLOOR_REL"; then
		bad "(b) the mutation did not change the floor"
	else
		expect_red "(b) $which floor set one above the count" "$D" floor
	fi
done

# (c) an empty fixture tree.
D="$TMP/c"
fresh_copy "$D"
rm -rf "$D/examples" "$D/goostd"
mkdir "$D/examples" "$D/goostd"
if [ -n "$(ls -A "$D/examples")" ] || [ -n "$(ls -A "$D/goostd")" ]; then
	bad "(c) the mutation did not empty the fixture tree"
else
	expect_red "(c) empty fixture tree" "$D" nothing
fi

# (e) a goostd directory emitted under its directory name, not its Go import
# path. The one table (PKG_TABLE_REL) carries the import path, so the fault
# rewrites the math/bits row to `bits`. The gate must refuse an emitted path
# that is neither in the snapshot nor Goo-only.
PKG_TABLE_REL="tests/stdlib/goostd-packages.txt"
D="$TMP/e"
fresh_copy "$D"
if [ ! -f "$D/$PKG_TABLE_REL" ]; then
	bad "(e) $PKG_TABLE_REL does not exist; cannot build the fault"
else
	sed -i 's#^math/bits\([[:space:]]\)#bits\1#' "$D/$PKG_TABLE_REL"
	if cmp -s "$D/$PKG_TABLE_REL" "$ROOT/$PKG_TABLE_REL"; then
		bad "(e) the mutation did not change $PKG_TABLE_REL"
	else
		expect_red "(e) math/bits emitted as the directory name bits" "$D" import-path
	fi
fi

# (f) the method rule. A fixture that imports "bytes", reads bytes.MinRead and
# calls Len() on a user type must NOT credit bytes.Buffer. The copy drops every
# other file that credits a Buffer method, so the fixture is the only candidate.
# Control: the same fixture with a real `bytes.Buffer` MUST credit it, so the
# check can report the opposite result.
method_copy() {
	local d=$1 fixture=$2
	fresh_copy "$d"
	rm -f "$d"/goostd/bytes/*_test.go "$d"/goostd/bytes/*_test.goo
	local f
	for f in $(grep -lE 'bytes\.Buffer' "$d"/examples/*.goo); do
		rm -f "$f" "${f%.goo}.expected.txt"
	done
	printf '%s' "$fixture" > "$d/examples/zz_cx.goo"
	printf '0\n' > "$d/examples/zz_cx.expected.txt"
}
buffer_sole() {
	python3 "$1/scripts/stdlib-coverage.py" --counts --sole-callers 2>/dev/null |
		awk -F'\t' '$1=="SOLE" && $2=="bytes" && $3=="Buffer" {print $4}'
}
WRONG='package main

import (
	"bytes"
	"fmt"
)

type L struct{ n int }

func (l L) Len() int { return l.n }

func main() {
	var l L
	_ = bytes.MinRead
	fmt.Println(l.Len())
}
'
RIGHT='package main

import (
	"bytes"
	"fmt"
)

func main() {
	var b bytes.Buffer
	fmt.Println(b.Len())
}
'
D="$TMP/f-right"
method_copy "$D" "$RIGHT"
got=$(buffer_sole "$D")
if [ "$got" != "examples/zz_cx.goo" ]; then
	bad "(f) control: a fixture that uses bytes.Buffer must credit it, got '$got'"
else
	echo "self-test ok: (f) control, bytes.Buffer used -> credited"
fi
D="$TMP/f-wrong"
method_copy "$D" "$WRONG"
if [ ! -f "$D/examples/zz_cx.goo" ] || cmp -s "$D/examples/zz_cx.goo" "$TMP/f-right/examples/zz_cx.goo"; then
	bad "(f) the mutation did not change the fixture"
else
	got=$(buffer_sole "$D")
	if [ -n "$got" ]; then
		bad "(f) a same-named method on a user type credited bytes.Buffer ($got)"
	else
		echo "self-test ok: (f) Len() on a user type -> bytes.Buffer not credited"
	fi
fi

# (g) the snapshot check against a fake Go. The fake go reports one version and
# a fake GOROOT holds a one-row API, so the fault reads no machine state.
FAKE="$TMP/fake"
mkdir -p "$FAKE/bin" "$FAKE/goroot/api"
printf 'pkg zz, func Foo()\n' > "$FAKE/goroot/api/go1.txt"
fake_go() {
	printf '#!/bin/sh\necho "go version go%s linux/amd64"\n' "$1" > "$FAKE/bin/go"
	chmod +x "$FAKE/bin/go"
}
check_snapshot() {
	local d=$1
	shift
	PATH="$FAKE/bin:$PATH" GOROOT="$FAKE/goroot" python3 "$d/scripts/stdlib-coverage.py" --check-snapshot "$@" 2>&1
}
D="$TMP/g"
fresh_copy "$D"
fake_go 9.9.9
printf '# go9.9.9 linux-amd64 (go1*.txt, contexts: none, linux-amd64, linux-amd64-cgo)\nzz\tFoo\n' > "$D/tests/stdlib/api-linux-amd64.txt"
if out=$(check_snapshot "$D"); then
	echo "self-test ok: (g) control -> matching snapshot passes"
else
	bad "(g) control: a snapshot that matches the API must pass: $out"
fi
fake_go 8.8.8
if out=$(check_snapshot "$D"); then
	bad "(g) a Go version that differs from the snapshot must fail, got: $out"
else
	echo "self-test ok: (g) version skew -> refused"
fi
if out=$(check_snapshot "$D" --allow-version-skew); then
	echo "self-test ok: (g) version skew with --allow-version-skew -> accepted"
else
	bad "(g) --allow-version-skew must accept a different version: $out"
fi
fake_go 9.9.9
printf '# go9.9.9 linux-amd64 (go1*.txt, contexts: none, linux-amd64, linux-amd64-cgo)\nzz\tFoo\nzz\tBar\n' > "$D/tests/stdlib/api-linux-amd64.txt"
if out=$(check_snapshot "$D"); then
	bad "(g) a snapshot row that the API lacks must fail, got: $out"
else
	echo "self-test ok: (g) snapshot differs from the API -> refused"
fi

# (h) the floor file. A missing, a malformed and a truncated floor are each
# refused for the floor-file reason.
for fault in missing malformed truncated; do
	D="$TMP/h-$fault"
	fresh_copy "$D"
	case "$fault" in
	missing) rm -f "$D/$FLOOR_REL" ;;
	malformed) printf 'linux-amd64 abc application 88\n' > "$D/$FLOOR_REL" ;;
	truncated) printf 'linux-amd64 88\n' > "$D/$FLOOR_REL" ;;
	esac
	if [ -f "$D/$FLOOR_REL" ] && cmp -s "$D/$FLOOR_REL" "$ROOT/$FLOOR_REL"; then
		bad "(h) the $fault mutation did not change the floor"
	else
		expect_red "(h) $fault floor file" "$D" floor-file
	fi
done

# (i) a comment is not a mention. The fault turns every line of the golden
# fixture that is the sole caller of one counted symbol into a // comment, so
# that symbol is named only in comments. The symbol must stop counting, and the
# covered count must fall below the floor.
D="$TMP/i"
fresh_copy "$D"
sole_row=$(python3 "$D/scripts/stdlib-coverage.py" --counts --sole-callers 2>/dev/null |
	awk -F'\t' '$1=="SOLE" && $4 ~ /^examples\/[^\/]*\.goo$/ {print $2 "\t" $3 "\t" $4; exit}')
if [ -z "$sole_row" ]; then
	bad "(i) no golden fixture is the only caller of a counted symbol; cannot build the fault"
else
	sole_src=$(printf '%s\n' "$sole_row" | cut -f3)
	cp "$D/$sole_src" "$TMP/i-before.goo"
	sed -i 's#^#// #' "$D/$sole_src"
	if cmp -s "$D/$sole_src" "$TMP/i-before.goo"; then
		bad "(i) the mutation did not change $sole_src"
	else
		expect_red "(i) the only caller of a counted symbol is a comment" "$D" floor
	fi
fi

# (j) a string is not a mention. The fixture names bytes.Buffer only inside a
# string literal and calls Len() on a user type, so bytes.Buffer must not be
# credited. The control in (f) shows the same check credits a real use.
D="$TMP/j"
JWRONG='package main

import (
	"bytes"
	"fmt"
)

type L struct{ n int }

func (l L) Len() int { return l.n }

func main() {
	var l L
	_ = bytes.MinRead
	_ = "bytes.Buffer"
	fmt.Println(l.Len())
}
'
method_copy "$D" "$JWRONG"
if [ ! -f "$D/examples/zz_cx.goo" ] || cmp -s "$D/examples/zz_cx.goo" "$TMP/f-right/examples/zz_cx.goo"; then
	bad "(j) the mutation did not change the fixture"
else
	got=$(buffer_sole "$D")
	if [ -n "$got" ]; then
		bad "(j) a bytes.Buffer name inside a string credited bytes.Buffer ($got)"
	else
		echo "self-test ok: (j) bytes.Buffer only in a string -> not credited"
	fi
fi

# (k) a goostd package with no table row. The copy gains goostd/newpkg, which
# exports Foo and is not in tests/stdlib/goostd-packages.txt, so the gate must
# refuse it under its own tag.
D="$TMP/k"
fresh_copy "$D"
mkdir -p "$D/goostd/newpkg"
printf 'package newpkg\n\nfunc Foo() {}\n' > "$D/goostd/newpkg/newpkg.go"
if [ ! -f "$D/goostd/newpkg/newpkg.go" ]; then
	bad "(k) the mutation did not add goostd/newpkg/newpkg.go"
else
	expect_red "(k) goostd/newpkg exports Foo with no table row" "$D" goostd-dir
fi

# --- the ship list and the goostd-dir rule (l)-(p) --------------------------
# These faults run a script of the copy directly, with a scrubbed PATH, so no
# tool of this machine decides the verdict. coverage_in DIR runs the coverage
# check; the helper and package_toolchain.sh run the same way.
SAFE_PATH="/usr/bin:/bin"
coverage_in() { env -i PATH="$SAFE_PATH" bash "$1/scripts/check_stdlib_coverage.sh" 2>&1; }

# expect_msg NAME RC OUT PATTERN: a failure (RC not 0) whose output has PATTERN.
expect_msg() {
	local name=$1 rc=$2 out=$3 pat=$4
	if [ "$rc" -eq 0 ]; then
		bad "$name: passed, expected a failure that names '$pat'"
	elif ! printf '%s\n' "$out" | grep -q -- "$pat"; then
		bad "$name: failed for another reason: $(printf '%s\n' "$out" | sed -n 1p)"
	else
		echo "self-test ok: $name -> '$pat'"
	fi
}

# (l) the helper prints the ship list, and refuses a missing table and an empty
# list. Control first: the real table must give the name:dir words.
D="$TMP/l"
fresh_copy "$D"
if out=$(env -i PATH="$SAFE_PATH" bash "$D/scripts/goostd_pkg_dirs.sh" 2>&1) &&
	printf '%s\n' "$out" | tr ' ' '\n' | grep -qx 'strings:goostd/strings' &&
	! printf '%s\n' "$out" | grep -q 'awk'; then
	echo "self-test ok: (l) control -> the helper prints name:dir words"
else
	bad "(l) control: the helper must print the ship list, got: $out"
fi
rm -f "$D/$PKG_TABLE_REL"
out=$(env -i PATH="$SAFE_PATH" bash "$D/scripts/goostd_pkg_dirs.sh" 2>&1)
expect_msg "(l) helper, table missing" $? "$out" 'goostd_pkg_dirs'
printf '# only a comment\nfar - goo-only\n' > "$D/$PKG_TABLE_REL"
out=$(env -i PATH="$SAFE_PATH" bash "$D/scripts/goostd_pkg_dirs.sh" 2>&1)
expect_msg "(l) helper, no shipped row" $? "$out" 'empty'

# (m) a caller that gets an empty ship list must fail, not pass vacuously.
# check_stdlib_coverage.sh: the table keeps no shipped row.
D="$TMP/m"
fresh_copy "$D"
printf '# only a comment\nfar - goo-only\n' > "$D/$PKG_TABLE_REL"
out=$(coverage_in "$D")
expect_msg "(m) coverage check, empty ship list" $? "$out" 'goostd_pkg_dirs'
# package_toolchain.sh: a fake compiler and fake archives let it reach the list.
cp "$ROOT/scripts/package_toolchain.sh" "$D/scripts/"
printf '#!/bin/sh\necho "Goo Compiler v0.0.0"\n' > "$D/fake_goo"
chmod +x "$D/fake_goo"
: > "$D/fake_runtime.a"
: > "$D/fake_runtime_sim.a"
out=$(env -i PATH="$SAFE_PATH" COMPILER="$D/fake_goo" GOO_RUNTIME="$D/fake_runtime.a" \
	GOO_RUNTIME_SIM="$D/fake_runtime_sim.a" \
	bash "$D/scripts/package_toolchain.sh" --stage "$D/prefix" 2>&1)
expect_msg "(m) package_toolchain, empty ship list" $? "$out" 'goostd_pkg_dirs'
if [ -e "$D/prefix/lib/goostd" ]; then
	bad "(m) package_toolchain staged a stdlib from an empty ship list"
fi

# (n) an unshipped VENDOR.tsv row accepts a vendored dir, and the dir is not in
# the ship list. The copy gains goostd/zzvend, which exports Foo.
D="$TMP/n"
fresh_copy "$D"
mkdir -p "$D/goostd/zzvend"
printf 'package zzvend\n\nfunc Foo() {}\n' > "$D/goostd/zzvend/zzvend.go"
printf 'zzvend\t-\tpackage\tgo1.27.4\n' >> "$D/goostd/VENDOR.tsv"
out=$(coverage_in "$D")
expect_msg "(n) control, a vendored dir with no unshipped row" $? "$out" 'FAIL\[goostd-dir\]'
printf 'zzvend\t-\tunshipped\tnot decided yet\n' >> "$D/goostd/VENDOR.tsv"
if out=$(coverage_in "$D"); then
	echo "self-test ok: (n) an unshipped row accepts goostd/zzvend"
else
	bad "(n) an unshipped row must accept goostd/zzvend: $(printf '%s\n' "$out" | sed -n 1p)"
fi
if env -i PATH="$SAFE_PATH" bash "$D/scripts/goostd_pkg_dirs.sh" | grep -q 'zzvend'; then
	bad "(n) an unshipped dir is in the ship list"
else
	echo "self-test ok: (n) the unshipped dir is not in the ship list"
fi

# (o) deleting the unshipped row makes the check fail again. The tree is the
# real one: cmp has its row, so removing it must give FAIL[goostd-dir].
D="$TMP/o"
fresh_copy "$D"
if ! coverage_in "$D" >/dev/null; then
	bad "(o) control: the unchanged tree must pass the coverage check"
else
	sed -i '/^cmp[[:space:]]-[[:space:]]unshipped[[:space:]]/d' "$D/goostd/VENDOR.tsv"
	if awk -F'\t' '$1=="cmp" && $3=="unshipped" {f=1} END{exit !f}' "$D/goostd/VENDOR.tsv"; then
		bad "(o) the mutation did not delete the cmp unshipped row"
	else
		out=$(coverage_in "$D")
		expect_msg "(o) the unshipped row of cmp deleted" $? "$out" 'FAIL\[goostd-dir\] goostd/cmp'
	fi
fi

# (p) a row for a parent path only does not accept a nested dir, and a row
# whose reason is empty or whose kind is not unshipped accepts nothing.
D="$TMP/p"
fresh_copy "$D"
mkdir -p "$D/goostd/container/absent"
printf 'package absent\n\nfunc Foo() {}\n' > "$D/goostd/container/absent/absent.go"
printf 'container\t-\tunshipped\tparent only\n' >> "$D/goostd/VENDOR.tsv"
out=$(coverage_in "$D")
expect_msg "(p) a parent-only row does not accept container/absent" $? "$out" 'FAIL\[goostd-dir\] goostd/container/absent'
sed -i '/^container\t/d' "$D/goostd/VENDOR.tsv"
printf 'container/absent\t-\tunshipped\t\n' >> "$D/goostd/VENDOR.tsv"
out=$(coverage_in "$D")
expect_msg "(p) an unshipped row with no reason accepts nothing" $? "$out" 'FAIL\[goostd-dir\] goostd/container/absent'

# (q) a test in the package itself is a caller too. The fault adds such a test for a
# symbol that one golden fixture covers. That fixture is then not the sole caller, and
# (a) and (i) must not choose it: the count stays the same without it.
D="$TMP/q"
fresh_copy "$D"
# sole_in DIR: the import path and the name of each symbol with one caller, a golden
# fixture, in a package that has a directory of its own below goostd/.
sole_in() {
	python3 "$1/scripts/stdlib-coverage.py" --counts --sole-callers 2>/dev/null |
		awk -F'\t' '$1=="SOLE" && $4 ~ /^examples\// {print $2 "\t" $3}' |
		while IFS=$'\t' read -r ipath name; do
			if [ -d "$1/goostd/$ipath" ]; then printf '%s\t%s\n' "$ipath" "$name"; fi
		done
}
row=$(sole_in "$D" | sed -n 1p)
if [ -z "$row" ]; then
	bad "(q) no golden fixture is the only caller of a goostd symbol; cannot build the fault"
else
	ipath=${row%%$'\t'*}
	name=${row##*$'\t'}
	printf 'package %s\n\nfunc zzOwn() { %s() }\n' "${ipath##*/}" "$name" > "$D/goostd/$ipath/zz_own_test.goo"
	if sole_in "$D" | grep -qxF -- "$row"; then
		bad "(q) $ipath.$name has a test in its own package, but a golden fixture is named as its only caller"
	else
		echo "self-test ok: (q) a test in the package itself counts as a caller of $ipath.$name"
	fi
fi

if [ "$FAILS" -ne 0 ]; then
	echo "stdlib-api-ratchet-selftest: FAIL ($FAILS)"
	exit 1
fi
echo "stdlib-api-ratchet-selftest: PASS"
