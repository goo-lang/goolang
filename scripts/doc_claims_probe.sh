#!/usr/bin/env bash
# doc-claims-probe — the factual claims our DOCUMENTS make about this codebase,
# as executable assertions.
#
# WHY THIS EXISTS. On 2026-08-20 four claims went into ADR 0006 and its specs
# from inference rather than execution, and three were merged before being
# caught. One said "no file in src/ reads spec->alias"; six do. A prose rule
# telling a future author to check first is only as good as that author's
# discipline on the day. An assertion is not.
#
# THE RULE THIS ENFORCES: a document may state a checkable fact about the tree
# only if something re-checks it. Every claim below is one a reader would act
# on, and every one of them can rot silently.
#
# Assertions are structural on purpose. Behaviour is covered by the golden and
# reject suites; this covers the facts those suites cannot see.
set -u

PROBE="doc-claims-probe"
# A Bazel sh_test starts in the runfiles root, and $0 there is a symlink
# under tests/probes/ -- one level too deep for the old dirname-based ROOT.
# Under Bazel the runfiles root is the tree, and git must not be asked: an
# output base inside a git checkout would name the REAL tree, not the
# declared data. git rev-parse names the toplevel by hand.
if [ -n "${DOC_CLAIMS_ROOT:-}" ]; then
    ROOT="$DOC_CLAIMS_ROOT"
elif [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(git rev-parse --show-toplevel 2>/dev/null || pwd)"
fi
fails=0
note() { echo "    $*"; }

# --- --self-test: every assertion above must be shown capable of going RED.
# A claim-checker that cannot fail is worth exactly as much as the prose it
# replaced. Four injections, plus a CONTROL run on the unmutated copy -- without
# the control, a broken temp tree would turn everything red and look like
# success.
if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	mk_tree() {
		local t="$1"
		mkdir -p "$t/scripts" "$t/src/compiler" "$t/src/codegen" "$t/src/package" "$t/src/types"
		# -L: under Bazel $ROOT/goostd holds symlinks to the source tree, and a copy of a
		# symlink would send the injections below through it into the real files.
		cp -rL "$ROOT/goostd" "$t/goostd"
		cp "$ROOT/scripts/check_stdlib_coverage.sh" "$ROOT/scripts/goostd_pkg_dirs.sh" "$t/scripts/"
		mkdir -p "$t/tests/stdlib"
		cp "$ROOT/tests/stdlib/goostd-packages.txt" "$t/tests/stdlib/"
		cp "$ROOT/src/compiler/goo.c" "$t/src/compiler/"
		cp "$ROOT/src/codegen/backend_link.c" "$t/src/codegen/"
		cp "$ROOT/src/types/package_checker.c" "$t/src/types/"
		cp "$ROOT/src/package/import_resolver.c" "$t/src/package/"
		cp "$ROOT/Makefile" "$t/"
		cp -rL "$ROOT/mk" "$t/"
	}
	run_on() { DOC_CLAIMS_ROOT="$1" "$0" >"$2" 2>&1; }

	W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
	bad_self=0

	# CONTROL: an unmutated copy must be GREEN, or every red below is meaningless.
	mk_tree "$W/ctl"
	if run_on "$W/ctl" "$W/ctl.log"; then
		echo "    ok: control (unmutated copy) is GREEN"
	else
		echo "$SELF: FAIL (the control copy is already red -- the harness is broken, not the tree)"
		sed 's/^/        /' "$W/ctl.log"
		exit 1
	fi

	inject() {  # name, mutation-command
		local name="$1"; shift
		rm -rf "$W/m"; mk_tree "$W/m"
		( cd "$W/m" && eval "$@" ) >/dev/null 2>&1
		if run_on "$W/m" "$W/m.log"; then
			echo "$SELF: FAIL (stayed green after: $name)"
			bad_self=1
		else
			echo "    ok: '$name' turns the probe red"
		fi
	}

	inject "an unclassified goostd package" \
		'mkdir -p goostd/newpkg && printf "package newpkg\nfunc F() int { return 1 }\n" > goostd/newpkg/newpkg.go'
	inject "an unlisted package nested under a listed tree" \
		'mkdir -p goostd/container/absent && printf "package absent\nfunc F() int { return 1 }\n" > goostd/container/absent/absent.go'
	inject "a vendored package with a pristine copy and no unshipped row" \
		'mkdir -p goostd/newvend third_party/go1.27.4-src/newvend && printf "package newvend\nfunc F() int { return 1 }\n" > goostd/newvend/n.go && cp goostd/newvend/n.go third_party/go1.27.4-src/newvend/n.go'
	inject "an unshipped row for the parent path only" \
		'mkdir -p goostd/container/absent && printf "package absent\nfunc F() int { return 1 }\n" > goostd/container/absent/absent.go && printf "container\t-\tunshipped\tparent only\n" >> goostd/VENDOR.tsv'
	inject "a vendored package deleted from the ship list" \
		'sed -i "/^cmp /d" tests/stdlib/goostd-packages.txt'
	# An empty ship list must be red for its OWN reason. Every package turns
	# unclassified when the list is empty, so a bare red proves nothing here.
	rm -rf "$W/m"; mk_tree "$W/m"
	printf '# only a comment\nfar - goo-only\n' > "$W/m/tests/stdlib/goostd-packages.txt"
	if run_on "$W/m" "$W/m.log"; then
		echo "$SELF: FAIL (stayed green with an empty ship list)"
		bad_self=1
	elif ! grep -q 'no stdlib ship list' "$W/m.log"; then
		echo "$SELF: FAIL (an empty ship list was red for another reason)"
		bad_self=1
	else
		echo "    ok: 'an empty ship list' turns the probe red, for its own reason"
	fi
	inject "the shim list changes" \
		'sed -i "s/\"qsim\"};/\"qsim\", \"json\"};/" src/types/package_checker.c'
	inject "a third /proc/self/exe site" \
		'printf "// /proc/self/exe\n" >> src/package/import_resolver.c && cp src/package/import_resolver.c src/compiler/third.c'
	inject "make install regresses to a bare cp" \
		'python3 - <<PY
import io,re
s=io.open("mk/release.mk").read()
s=re.sub(r"^install:.*?\n\n", "install: $(COMPILER)\n\tcp $(COMPILER) /usr/local/bin/\n\n", s, count=1, flags=re.S|re.M)
io.open("mk/release.mk","w").write(s)
PY'

	[ "$bad_self" -ne 0 ] && exit 1
	echo "$SELF: PASS (control green; every claim and rule independently turns it red)"
	exit 0
fi
bad()  { echo "  FAIL: $*"; fails=$((fails+1)); }

# --- 1. Every goostd package is classified: stdlib, or a declared fixture.
# goostd/ holds 15 directories and only 9 ship. package_toolchain.sh reads
# the ship list (scripts/goostd_pkg_dirs.sh), so a NEW package that nobody adds there is silently absent
# from every release -- no error, no warning, just missing. The other six say
# "Fixture" in their own header. A package that is neither is unclassified,
# and unclassified means nobody has decided whether users get it.
if ! PKGS="$("$ROOT/scripts/goostd_pkg_dirs.sh" 2>&1)"; then
	bad "no stdlib ship list: $PKGS"
else
	shipped=0; fixture=0; unshipped=0; unclassified=0
	# A PACKAGE directory is one that directly holds a .go or .goo file.
	# Walking only the top-level directories let one entry classify a whole
	# tree, so a new goostd/container/absent passed. -L follows the symlinks of
	# a Bazel runfiles tree, where a plain -type f would skip every file.
	PKG_DIRS="$(find -L "$ROOT/goostd" -type f \( -name '*.go' -o -name '*.goo' \) -exec dirname {} + | sort -u)"
	if [ -z "$PKG_DIRS" ]; then
		bad "found no goostd package directory under goostd/"
	fi
	while IFS= read -r pkgdir; do
		[ -n "$pkgdir" ] || continue
		# The path relative to goostd/, such as container/list or strings.
		rel="${pkgdir#"$ROOT"/goostd/}"
		# Exact match on the whole path: an entry for container/list does not
		# classify container/absent, and no entry classifies the container tree.
		if printf '%s' "$PKGS" | tr ' ' '\n' | grep -Eq "^[^:]+:goostd/${rel}\$"; then
			shipped=$((shipped+1)); continue
		fi
		# Only the package's own files are read, not a nested package's. A glob,
		# not -R: under Bazel the files are SYMLINKS, and a plain -r does not
		# follow a symlink found while recursing.
		if grep -qi 'fixture' "$pkgdir"/*.go "$pkgdir"/*.goo 2>/dev/null; then
			fixture=$((fixture+1)); continue
		fi
		# A vendored package that has no ship decision yet carries an explicit
		# ledger row `<pkg> - unshipped <reason>`. The path must match exactly.
		# A class is NEVER inferred from a directory that exists (a pristine
		# copy, a sibling package): only a row, a list entry or a fixture
		# header classifies a package.
		if [ -f "$ROOT/goostd/VENDOR.tsv" ] && \
		   awk -F'\t' -v p="$rel" '$1==p && $2=="-" && $3=="unshipped" && $4!="" {f=1} END{exit !f}' "$ROOT/goostd/VENDOR.tsv"; then
			unshipped=$((unshipped+1)); continue
		fi
		bad "goostd/$rel is neither in the ship list nor self-declared a fixture"
		note "it would be silently absent from every released toolchain"
		unclassified=$((unclassified+1))
	done <<< "$PKG_DIRS"
	[ "$unclassified" -eq 0 ] && note "goostd: $shipped shipped, $fixture fixtures, $unshipped unshipped, 0 unclassified"
fi

# --- 2. The shim package set, which ADR 0006 states in its notes: `qsim` came on
# 2026-12-12, `math` left on 2026-12-28 and `os` on 2026-12-30. These
# short-circuit before the resolver, so a fetched package can never shadow
# them -- a fact sub-project B's design depends on.
EXPECTED_SHIMS='"fmt", "errors", "sync", "time", "far", "testing", "qir", "qsim"'
# EXACT comparison, not `grep -qF`. The first version of this check used a
# substring match, and its own self-test caught the hole: adding an extra shim
# leaves the prefix string present as a substring, so an ADDITION -- the
# likeliest change of all -- passed silently.
ACTUAL_SHIMS="$(sed -n 's/.*static const char\* const shim\[\] = {\(.*\)};.*/\1/p' "$ROOT/src/types/package_checker.c" | head -1)"
if [ "$ACTUAL_SHIMS" != "$EXPECTED_SHIMS" ]; then
	bad "the shim list in package_checker.c no longer matches the eight names ADR 0006 states"
	note "expected: $EXPECTED_SHIMS"
	note "found   : ${ACTUAL_SHIMS:-<no shim[] initialiser found>}"
else
	note "shim set: the documented eight, exactly"
fi

# --- 3. /proc/self/exe lives in exactly two files. ADR 0006 names extracting
# one goo_exe_dir() helper as the PREREQUISITE for any non-Linux platform,
# because the platform ladder would otherwise be written twice. A third copy
# makes that prerequisite quietly bigger than the ADR says.
# -R, same reason as the fixture scan above: $ROOT/src is a directory of
# symlinks under Bazel, and -r does not follow one found while recursing.
sites=$(grep -Rl '/proc/self/exe' "$ROOT/src" --include='*.c' 2>/dev/null | wc -l)
if [ "$sites" -ne 2 ]; then
	bad "/proc/self/exe appears in $sites files; ADR 0006 documents 2"
	note "$(grep -Rl '/proc/self/exe' "$ROOT/src" --include='*.c' 2>/dev/null | tr '\n' ' ')"
else
	note "/proc/self/exe: 2 sites, as documented"
fi

# --- 4. `make install` goes through the shared packaging path. It was once
# `cp $(COMPILER) /usr/local/bin/` and nothing else, which produced an
# installation that only worked from the repository root (ADR 0006 defect 1).
# A regression to a bare cp would pass every other gate in the tree.
if ! sed -n '/^install:/,/^$/p' "$ROOT/mk/release.mk" | grep -q 'package_toolchain.sh'; then
	bad "make install no longer goes through package_toolchain.sh"
	note "an install that copies only bin/goo cannot resolve goostd (ADR 0006 defect 1)"
else
	note "make install: uses the shared packaging path"
fi

if [ "$fails" -ne 0 ]; then
	echo "$PROBE: FAIL ($fails claim(s) no longer hold)"
	exit 1
fi
echo "$PROBE: PASS (4 documented claims re-checked against the tree)"
exit 0
