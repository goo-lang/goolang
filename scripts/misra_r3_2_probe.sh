#!/usr/bin/env bash
# misra-r3-2-probe -- the MISRA C:2012 Rule 3.2 gate.
#
# Rule 3.2: "Line-splicing shall not be used in // comments". A // comment on
# a line whose LAST character is a backslash continues onto the next line, so
# the next line of code is silently commented out.
#
# WHY GREP. Task 12 (docs/misra/cobra-calibration.md) calibrated nine rules
# with Cobra. Only Rule 3.2 passed both controls, and it had 0 reports on
# src/. The user decided on 2026-11-08 to close the Cobra track and to gate
# this one rule with grep and no third-party dependency.
#
# THE BAR IS 0, SO THERE IS NO BASELINE FILE. src/ and include/ hold 0 cases
# on 2026-11-08, and the gate fails on ANY case. A baseline of 0 needs no file.
#
# THE RULE THIS COUNTS. gcc and clang splice a backslash, any run of spaces or
# tabs, an optional carriage return, and the newline (the space form is a GNU
# extension that -Wcomment warns on as "multi-line comment"). This project
# builds with both, so all of those forms are a splice here. The probe counts a
# line with '//' followed by anything, then a backslash, then only
# [[:space:]] (spaces, tabs, CR) to the end of the line. A CRLF file is
# therefore read the way the compilers read it.
#
# KNOWN LIMIT, WHICH ERRS TOWARD A FALSE POSITIVE. The pattern does not know
# whether a '//' sits inside a string literal or inside a /* */ comment, so
# such a line that also ends in a backslash is reported. A false positive is
# loud (a human reads the line and rewrites it). A false negative would be
# silent, and the pattern has none that is known: every real splice in a //
# comment has a '//' before a final backslash and trailing whitespace only.
#
# FILE LIST. `git ls-files` for *.c and *.h under src/ and include/. Never
# `find`: it returns the ignored bison output src/parser/parser.tab.c.
#
# Usage:
#   scripts/misra_r3_2_probe.sh              # gate (exit 1 on red)
#   scripts/misra_r3_2_probe.sh --self-test  # prove it can go red
set -u

# Inside a git hook (such as pre-push), git exports GIT_DIR pointing at the
# real repository's .git directory. Any `git -C <scratch> init` or `git -C`
# below would otherwise operate on the real .git and flip `core.bare = true`.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

PROBE="misra-r3-2-probe"
# Under Bazel there is no .git and $0 is a symlink one level too deep: the
# runfiles root is the tree, and the file list comes from find -L over the
# declared data, never from git (R121). Under Make the list is git ls-files.
if [ -n "${TEST_SRCDIR:-}" ]; then
	REPO_ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
	LISTER=find
else
	REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
	LISTER=git
fi
# MISRA_R3_2_ROOT overrides the tree that is read. The self-test points it at
# a scratch git repository.
ROOT="${MISRA_R3_2_ROOT:-$REPO_ROOT}"
PATTERN='//.*\\[[:space:]]*$'

# scan: print "FILES <n>" on the first line and then each hit as
# file:line:text. Return 0 for green, 1 for red, 2 when the instrument is
# broken (no git, or an empty file list).
# list_c_files <root>: the C files that the scan reads, one per line, relative
# to <root>. find -L: a runfiles tree is made of symlinks, and plain -type f
# does not match a symlink.
list_c_files() {
	if [ "$LISTER" = find ]; then
		local out rc
		out="$(cd "$1" && find -L src include -type f \( -name '*.c' -o -name '*.h' \) 2>&1)"
		rc=$?
		if [ "$rc" -ne 0 ]; then
			printf '%s\n' "$out"
			return "$rc"
		fi
		LC_ALL=C sort <<<"$out"
		return 0
	fi
	git -C "$1" ls-files -- 'src/*.c' 'src/*.h' 'include/*.c' 'include/*.h' 2>&1
}

scan() {
	local list files=() out rc
	if ! list="$(list_c_files "$ROOT")"; then
		echo "$PROBE: FAIL (the file list failed in $ROOT via $LISTER: $list)"
		return 2
	fi
	if [ -n "$list" ]; then
		mapfile -t files <<<"$list"
	fi
	if [ "${#files[@]}" -eq 0 ]; then
		echo "$PROBE: FAIL (the $LISTER file list holds 0 C files in $ROOT -- the file list is broken, not the source)"
		return 2
	fi
	out="$(cd "$ROOT" && grep -n -H -E -- "$PATTERN" "${files[@]}")"
	rc=$?
	if [ "$rc" -gt 1 ]; then
		echo "$PROBE: FAIL (grep exited $rc)"
		return 2
	fi
	if [ "$rc" -eq 0 ]; then
		echo "$PROBE: FAIL ($(printf '%s\n' "$out" | grep -c .) line-splice in // comment, ${#files[@]} files read, list from $LISTER, baseline 0)"
		printf '%s\n' "$out" | sed 's/^/  /'
		return 1
	fi
	echo "$PROBE: PASS (0 line-splices in // comments, ${#files[@]} files read, list from $LISTER, baseline 0)"
	return 0
}

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	W="$(mktemp -d)"
	trap 'rm -rf "$W"' EXIT
	bad=0
	# The target is the first listed file, so the injection lands in a file
	# the gate reads.
	TARGET_REL="$(list_c_files "$REPO_ROOT" | grep -m1 '^src/.*\.c$')"
	if [ -z "$TARGET_REL" ]; then
		echo "$SELF: FAIL (no src/*.c file to inject into)"
		exit 1
	fi

	mk() { # fresh scratch copy of the scanned sources (a git repo under Make)
		rm -rf "$W/t"
		mkdir -p "$W/t"
		if [ "$LISTER" = find ]; then
			# -L: copy the file, not the runfiles symlink, so the injection
			# below cannot write through to the real source.
			( cd "$REPO_ROOT" && find -L src include -type f \( -name '*.c' -o -name '*.h' \) -print0 | xargs -0 cp -L --parents -t "$W/t" ) || return 1
			return 0
		fi
		git -C "$REPO_ROOT" ls-files -z -- src include | (cd "$REPO_ROOT" && xargs -0 cp --parents -t "$W/t") || return 1
		git -C "$W/t" init -q && git -C "$W/t" add -A
	}
	run() { MISRA_R3_2_ROOT="$W/t" "$0" >"$W/out.log" 2>&1; }

	# (c) the unmodified copy -> GREEN
	mk || { echo "$SELF: FAIL (cannot build the scratch copy)"; exit 1; }
	if run; then
		echo "    ok (c): the unmodified scratch copy is GREEN: $(cat "$W/out.log")"
	else
		echo "$SELF: FAIL (c: the unmodified copy is RED)"; sed 's/^/        /' "$W/out.log"; bad=1
	fi

	# (a) one splice line, in the shape of tests/misra/cobra/r3_2_bad.c -> RED
	mk
	printf '%s\n' '// this comment ends in a splice \' >>"$W/t/$TARGET_REL"
	if ! grep -qF 'ends in a splice \' "$W/t/$TARGET_REL"; then
		echo "$SELF: FAIL (a: the injection did not land)"; bad=1
	elif run; then
		echo "$SELF: FAIL (a: stayed GREEN after one // line ending in a backslash)"; bad=1
	else
		echo "    ok (a): one // line ending in a backslash is RED: $(head -n1 "$W/out.log")"
	fi

	# (b) backslash then a space -> RED. gcc and clang splice it (a GNU
	# extension that -Wcomment reports as "multi-line comment").
	mk
	printf '%s\n' '// this comment ends in a backslash and a space \ ' >>"$W/t/$TARGET_REL"
	if ! grep -qF 'and a space \ ' "$W/t/$TARGET_REL"; then
		echo "$SELF: FAIL (b: the injection did not land)"; bad=1
	elif run; then
		echo "$SELF: FAIL (b: backslash and space stayed GREEN)"; bad=1
	else
		echo "    ok (b): a backslash then a space is RED: $(head -n1 "$W/out.log")"
	fi

	# (e) backslash then CR+LF -> RED. The compilers read CR+LF as a line end.
	mk
	printf '// this comment ends in a backslash and CRLF \\\r\n' >>"$W/t/$TARGET_REL"
	if ! LC_ALL=C grep -qP 'CRLF \\\r$' "$W/t/$TARGET_REL"; then
		echo "$SELF: FAIL (e: the injection did not land)"; bad=1
	elif run; then
		echo "$SELF: FAIL (e: backslash then CRLF stayed GREEN)"; bad=1
	else
		echo "    ok (e): a backslash then CR+LF is RED: $(head -n1 "$W/out.log")"
	fi

	# (f) the documented false positive: a '//' inside a string literal on a
	# line that ends in a backslash. RED by a KNOWN LIMIT (the pattern does not
	# parse strings). A false positive is loud; a false negative is silent.
	mk
	printf '%s\n' 'static const char *u = "http://a\' >>"$W/t/$TARGET_REL"
	if ! grep -qF '"http://a\' "$W/t/$TARGET_REL"; then
		echo "$SELF: FAIL (f: the injection did not land)"; bad=1
	elif run; then
		echo "$SELF: FAIL (f: the known false positive went GREEN -- the limit text is out of date)"; bad=1
	else
		echo "    ok (f): \"http://a\\\" at line end is RED by a known limit: $(head -n1 "$W/out.log")"
	fi

	# (d) positive control: an empty file list must FAIL, not pass
	# src/ and include/ exist but are empty, so the find lister reaches its
	# zero-file guard instead of failing on a missing directory.
	rm -rf "$W/t"; mkdir -p "$W/t/src" "$W/t/include"
	[ "$LISTER" = git ] && git -C "$W/t" init -q
	if run; then
		echo "$SELF: FAIL (d: an empty file list passed)"; bad=1
	else
		echo "    ok (d): an empty file list is RED: $(head -n1 "$W/out.log")"
	fi

	if [ "$LISTER" = git ]; then
	# (g) regression guard: running under an inherited GIT_DIR (as git's
	# pre-push hook sets in a worktree: GIT_DIR=.../.git/worktrees/<name>)
	# must NOT flip core.bare=true or clobber the caller's index.
	rm -rf "$W/caller" "$W/t"
	mkdir -p "$W/caller" "$W/t"
	git -C "$W/caller" init -q
	mkdir -p "$W/caller/.git/worktrees/wt"
	cp "$W/caller/.git/HEAD" "$W/caller/.git/worktrees/wt/HEAD"
	printf '../..\n' > "$W/caller/.git/worktrees/wt/commondir"
	GIT_DIR="$W/caller/.git/worktrees/wt" git -C "$W/t" init -q >/dev/null 2>&1 || true
	# Confirm the worktree-GIT_DIR bare-flip hazard itself reproduces:
	if [ "$(git --git-dir="$W/caller/.git" config --bool core.bare)" != "true" ]; then
		echo "$SELF: FAIL (g: control did not reproduce worktree GIT_DIR bare flip)"; bad=1
	fi
	git --git-dir="$W/caller/.git" config core.bare false
	mk
	GIT_DIR="$W/caller/.git/worktrees/wt" MISRA_R3_2_ROOT="$W/t" "$0" >"$W/out.log" 2>&1
	if [ "$(git --git-dir="$W/caller/.git" config --bool core.bare)" != "false" ]; then
		echo "$SELF: FAIL (g: inherited GIT_DIR corrupted caller core.bare)"; bad=1
	else
		echo "    ok (g): inherited GIT_DIR leaves caller core.bare=false"
	fi
	else
		echo "    n/a (g): the find file list calls no git, so no GIT_DIR hazard exists under Bazel"
	fi

	rm -rf "$W"; trap - EXIT
	if [ "$bad" -ne 0 ]; then echo "$SELF: FAIL"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
fi

if [ -n "${1:-}" ]; then
	echo "usage: $0 [--self-test]" >&2
	exit 2
fi

scan
