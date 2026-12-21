#!/usr/bin/env bash
# park_mutant.sh — build a MUTANT runtime archive from one scratch-edited
# runtime source, for the self-tests of the park gates (Tasks B2, B4, B7, B8, B9
# of docs/superpowers/plans/2026-11-27-goroutine-parking.md).
#
# Usage: park_mutant.sh <src.c> <sed-expression> <expected-match-count> <out.a>
#
#   1. copies lib/libgoo_runtime.a (RUNTIME_LIB_PROBE) to <out.a>;
#   2. applies the sed expression to a SCRATCH copy of <src.c>. The count of
#      changed lines comes from `diff` of the original and the copy, so every
#      command of the expression counts, not only the last one;
#   3. exits 2 unless that count equals <expected-match-count>. A sed that
#      matches nothing, or too much, changes nothing that the test meant;
#   4. compiles the copy with the flags of scripts/false_deadlock_probe.sh
#      (compiler $CC_PROBE, default gcc, may be two words);
#   5. exits 2 unless the copied archive already has a member named
#      <basename>.o, so that `ar rcs` replaces a member and adds none;
#   6. replaces the archive member of the same basename (`ar rcs`);
#   7. checks that the tracked <src.c> did not change (sha256 before/after).
#
# Exit: 0 built, 1 build or check failure, 2 sed count mismatch, missing
# archive member or bad usage.
set -u

# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
# Same flags as scripts/false_deadlock_probe.sh RT_CFLAGS.
RT_CFLAGS="-D_GNU_SOURCE -I. -Iinclude -Isrc/runtime -include include/xalloc.h -include include/goo_assert.h"

mutate() {  # $1 src, $2 sed, $3 expected count, $4 out archive
    local src="$1" expr="$2" want="$3" out="$4" work base got before after member
    if [ ! -r "$src" ] || [ ! -r "$RUNTIME_LIB" ]; then
        echo "park_mutant: cannot read $src or $RUNTIME_LIB" >&2
        return 2
    fi
    case "$want" in ''|*[!0-9]*) echo "park_mutant: count \"$want\" is not a number" >&2; return 2 ;; esac
    work="$(mktemp -d)"
    base="$(basename "$src")"
    before="$(sha256sum "$src" | cut -d' ' -f1)"

    sed -e "$expr" "$src" >"$work/$base" 2>"$work/sed.err" || {
        echo "park_mutant: sed expression failed" >&2; cat "$work/sed.err" >&2
        rm -rf "$work"; return 2; }
    # Count with diff, not the sed w flag: the w flag covers only the last command.
    diff "$src" "$work/$base" >"$work/diff" 2>/dev/null
    got="$(grep -c '^<' "$work/diff")"
    if [ "$got" -ne "$want" ]; then
        echo "park_mutant: sed changed $got line(s), expected $want" >&2
        rm -rf "$work"; return 2
    fi

    # shellcheck disable=SC2086
    if ! $CC_ $CSTD $RT_CFLAGS -c "$work/$base" -o "$work/${base%.c}.o" 2>"$work/cc.err"; then
        echo "park_mutant: the mutant did not compile" >&2; cat "$work/cc.err" >&2
        rm -rf "$work"; return 1
    fi
    # Absolute, because ar runs in $work below.
    case "$out" in /*) ;; *) out="$PWD/$out" ;; esac
    # The Bazel archive is read-only, and ar rewrites the copy in place.
    { cp "$RUNTIME_LIB" "$out" && chmod u+w "$out"; } || { rm -rf "$work"; return 1; }
    if ! ar t "$out" >"$work/members" 2>"$work/ar.err"; then
        echo "park_mutant: ar t failed on $out" >&2; cat "$work/ar.err" >&2
        rm -rf "$work"; return 1
    fi
    # Bazel names the member <base>.pic.o, the Make legacy rules <base>.o. Any
    # other count than one would add a second copy, and the linker would then
    # choose which of the two runs.
    grep -xE "${base%.c}(\.pic)?\.o" "$work/members" >"$work/member"
    if [ "$(wc -l <"$work/member")" -ne 1 ]; then
        echo "park_mutant: archive $RUNTIME_LIB has no single member ${base%.c}.o or ${base%.c}.pic.o" >&2
        rm -rf "$work"; return 2
    fi
    member="$(cat "$work/member")"
    if [ "$member" != "${base%.c}.o" ]; then
        mv "$work/${base%.c}.o" "$work/$member" || { rm -rf "$work"; return 1; }
    fi
    if ! (cd "$work" && ar rcs "$out" "$member") 2>"$work/ar.err"; then
        echo "park_mutant: ar failed" >&2; cat "$work/ar.err" >&2
        rm -rf "$work"; return 1
    fi
    after="$(sha256sum "$src" | cut -d' ' -f1)"
    if [ "$before" != "$after" ]; then
        echo "park_mutant: tracked $src changed" >&2
        rm -rf "$work"; return 1
    fi
    rm -rf "$work"
    return 0
}

if [ "${1:-}" = "--self-test" ]; then
    SELF="park_mutant --self-test"
    SRC="src/runtime/concurrency.c"
    WORK="$(mktemp -d)"
    trap 'rm -rf "$WORK"' EXIT
    rc=0
    before="$(sha256sum "$SRC" | cut -d' ' -f1)"
    SIG='s|^void goo_sched_wake_waiters(goo_waitq_t\* q) {|void goo_sched_wake_waiters(goo_waitq_t* q) { (void)q; return;|'

    echo "--- (a) a sed that matches 0 lines MUST exit 2 ---"
    "$0" "$SRC" 's|^THIS LINE DOES NOT EXIST$|x|' 1 "$WORK/a.a" >/dev/null 2>&1; st=$?
    if [ "$st" -eq 2 ]; then echo "    ok: exit 2"; else echo "  FAIL: exit $st"; rc=1; fi

    echo "--- (b) the signature sed gives a different concurrency.o member ---"
    if "$0" "$SRC" "$SIG" 1 "$WORK/b.a" >"$WORK/b.log" 2>&1; then
        MEMBER="$(ar t "$RUNTIME_LIB" | grep -xE 'concurrency(\.pic)?\.o')"
        ar p "$RUNTIME_LIB" "$MEMBER" >"$WORK/orig.o"
        ar p "$WORK/b.a" "$MEMBER" >"$WORK/mut.o"
        if [ "$(ar t "$WORK/b.a" | wc -l)" -ne "$(ar t "$RUNTIME_LIB" | wc -l)" ]; then
            echo "  FAIL: the mutant archive has a different member count"; rc=1
        elif [ -s "$WORK/mut.o" ] && ! cmp -s "$WORK/orig.o" "$WORK/mut.o"; then
            echo "    ok: the member differs, and no member was added"
        else
            echo "  FAIL: the member is empty or equal to the original"; rc=1
        fi
    else
        echo "  FAIL: the mutant did not build"; sed 's/^/    /' "$WORK/b.log"; rc=1
    fi

    echo "--- (c) the tracked source is unchanged ---"
    if [ "$before" = "$(sha256sum "$SRC" | cut -d' ' -f1)" ]; then echo "    ok"; else echo "  FAIL: $SRC changed"; rc=1; fi

    echo "--- (d) control: a comment-only sed links fanin_stress.c and runs GREEN ---"
    blank="$(grep -c '^$' "$SRC")"
    if "$0" "$SRC" 's|^$|/* park-mutant control */|' "$blank" "$WORK/d.a" >"$WORK/d.log" 2>&1; then
        # shellcheck disable=SC2086
        if $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. tests/concurrency/fanin_stress.c "$WORK/d.a" \
                -lpthread -lm -o "$WORK/fanin" 2>"$WORK/d.err" \
           && timeout 120 "$WORK/fanin" >"$WORK/d.out" 2>&1; then
            echo "    ok: $(cat "$WORK/d.out")"
        else
            echo "  CONTROL FAILED — the harness is broken, not the tree"
            sed 's/^/    /' "$WORK/d.err" "$WORK/d.out" 2>/dev/null; rc=1
        fi
    else
        echo "  CONTROL FAILED — the comment-only mutant did not build"; sed 's/^/    /' "$WORK/d.log"; rc=1
    fi

    echo "--- (e) the two-command sed with count 1 MUST exit 2 ---"
    "$0" "$SRC" 's/goo_/GOO_/;s|^void GOO_sched_wake_waiters(.*) {$|&|' 1 "$WORK/e.a" >"$WORK/e.log" 2>&1; st=$?
    if [ "$st" -eq 2 ]; then echo "    ok: exit 2"; else echo "  FAIL: exit $st"; rc=1; fi

    echo "--- (f) a source whose basename is not an archive member MUST exit 2 ---"
    cp "$SRC" "$WORK/no_such_member.c"
    "$0" "$WORK/no_such_member.c" "$SIG" 1 "$WORK/f.a" >"$WORK/f.log" 2>&1; st=$?
    if [ "$st" -eq 2 ] && grep -q 'no_such_member.o' "$WORK/f.log"; then
        echo "    ok: exit 2, names the member"
    else
        echo "  FAIL: exit $st"; sed 's/^/    /' "$WORK/f.log"; rc=1
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$SELF: PASS (zero-match and two-command seds refused; missing member refused; mutant member differs; source untouched; comment-only control green)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

if [ "$#" -ne 4 ]; then
    echo "usage: park_mutant.sh <src.c> <sed-expression> <expected-match-count> <out.a>" >&2
    exit 2
fi
mutate "$1" "$2" "$3" "$4"
exit $?
