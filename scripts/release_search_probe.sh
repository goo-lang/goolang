#!/usr/bin/env bash
# `go_compare.py releases` finds the release that makes a program fail
# (docs/reference/memory-model.md, "Find a wrong release").
#
# THE SUBJECT IS A COMPILER THAT IS REALLY WRONG. WRONG_COMPILER has one rule of
# release_decision.c switched off (//src/compiler:goo_wrong_release), so it frees
# objects that a program still reads. The tool must name the guilty release in one
# program and the guilty pair in another one. With the correct compiler, the same
# programs must give "does not fail", with an exit status of its own: a search
# that always names something is worth nothing.
#
# --self-test proves THIS script can go red, against a stub of the tool.

set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
WRONG_COMPILER="${WRONG_COMPILER:?names the compiler with the wrong rule (//src/compiler:goo_wrong_release)}"
TOOL="${RELEASE_SEARCH_TOOL:-$ROOT/tools/go_compare.py}"
DIR="${RELEASE_SEARCH_DIR:-$ROOT/tests/release_range}"

command -v valgrind >/dev/null || { echo "FAIL: valgrind not found"; exit 1; }
for f in "$COMPILER" "$WRONG_COMPILER" "$TOOL" "$DIR/one_release.goo"; do
    [ -e "$f" ] || { echo "FAIL: $f not found"; exit 1; }
done

W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT

if [ "${1:-}" = "--self-test" ]; then
    SELF="release-search-probe --self-test"
    bad_self=0
    # A stub tool: the real one runs, and then $1 changes its output or its exit status.
    stub() {
        cat > "$W/tool.py" <<STUB
import subprocess, sys
done = subprocess.run([sys.executable, "$TOOL", *sys.argv[1:]], capture_output=True, text=True)
text, status = done.stdout, done.returncode
$1
sys.stdout.write(text)
sys.exit(status)
STUB
    }
    # $1 is the compiler that the gate takes for the wrong one.
    # Two cases are sufficient here: one that finds a release, and one that finds none. All
    # cases for each stub took 67 s on the 4 cores of a GitHub runner.
    run() {
        WRONG_COMPILER="$1" RELEASE_SEARCH_TOOL="$W/tool.py" \
            RELEASE_SEARCH_CASES="one-release correct-one" "$0" >"$W/out.log" 2>&1
    }

    stub 'pass'
    if run "$WRONG_COMPILER"; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$W/out.log"; exit 1; fi

    check() {
        stub "$3"
        if run "$2"; then echo "$SELF: FAIL (stayed green after: $1)"
             sed 's/^/        /' "$W/out.log"; bad_self=1
        else echo "    ok: '$1' turns it red"; fi
    }
    check "no compiler is wrong" "$COMPILER" 'pass'
    check "the tool names another release" "$WRONG_COMPILER" 'text = text.replace("    2  ", "    1  ")'
    check "the tool always finds something" "$WRONG_COMPILER" 'status = 0'
    [ "$bad_self" -eq 0 ] || exit 1
    echo "$SELF: PASS"
    exit 0
fi

ALL_CASES="one-release one-release-O2 one-release-verbose one-release-simulated in-package two-releases
correct-one correct-two large-array goroutines-without-a-seed goroutines-with-a-seed"
CASES="${RELEASE_SEARCH_CASES:-$ALL_CASES}"

# case NAME STATUS COMPILER PROGRAM [OPTION...], with the exact output on stdin.
# The path of the directory is cut from the output.
case_() {
    local name="$1" want="$2" goo="$3" program="$4"; shift 4
    case " ${CASES//$'\n'/ } " in *" $name "*) ;; *) return 0 ;; esac
    cat > "$W/$name.want"
    python3 "$TOOL" releases --goo "$goo" "$@" "$DIR/$program" > "$W/$name.raw" 2>&1
    local rc=$?
    sed "s#$DIR/##g" "$W/$name.raw" > "$W/$name.got"
    if [ "$rc" -eq "$want" ] && cmp -s "$W/$name.want" "$W/$name.got"; then
        echo "    ok: $name"
    else
        echo "    FAIL: $name: exit status $rc, want $want"
        diff "$W/$name.want" "$W/$name.got" | sed 's/^/        /'
        : > "$W/failed"
    fi
}

ONE="One release is sufficient for that:
    2  one_release.goo:11  size  kept  scope exit"
FREED="exit status, invalid memory in a system call, invalid read, reference count 0"

case_ one-release 0 "$WRONG_COMPILER" one_release.goo <<END &
Releases in one_release.goo: 4
The program fails with: $FREED
$ONE
END
case_ one-release-O2 0 "$WRONG_COMPILER" one_release.goo --goo-flag=-O2 <<END &
Releases in one_release.goo: 4
The program fails with: $FREED
$ONE
END
case_ one-release-verbose 0 "$WRONG_COMPILER" one_release.goo --goo-flag=-v <<END &
Releases in one_release.goo: 4
The program fails with: $FREED
$ONE
END
case_ one-release-simulated 0 "$WRONG_COMPILER" one_release.goo --sim-seed 1 <<END &
Releases in one_release.goo: 4
The program fails with: $FREED
$ONE
END
case_ in-package 0 "$WRONG_COMPILER" in_package.goo <<END &
Releases in in_package.goo: 4
The program fails with: exit status, invalid memory in a system call, invalid read, reference count 0
One release is sufficient for that:
    2  sizes/size.go:7  goo_pkg__sizes__Size  kept  scope exit
END
case_ two-releases 0 "$WRONG_COMPILER" two_releases.goo <<END &
Releases in two_releases.goo: 3
The program fails with: exit status, invalid read, reference count 0
Two releases together do that. One of them can be correct:
    2  two_releases.goo:12  join  b  scope exit
    3  two_releases.goo:12  join  a  scope exit
END
case_ correct-one 3 "$COMPILER" one_release.goo <<END &
Releases in one_release.goo: 2
The program does not fail with all its releases
END
case_ correct-two 3 "$COMPILER" two_releases.goo <<END &
Releases in two_releases.goo: 1
The program does not fail with all its releases
END
case_ large-array 3 "$COMPILER" large_array.goo <<END &
Releases in large_array.goo: 1
The program does not fail with all its releases
END
case_ goroutines-without-a-seed 1 "$COMPILER" all_kinds.goo <<END &
No answer: the program starts goroutines, so each run can be different. Give a seed for the simulator: --sim-seed 1
END
case_ goroutines-with-a-seed 3 "$COMPILER" all_kinds.goo --sim-seed 1 <<END &
Releases in all_kinds.goo: 20
The program does not fail with all its releases
END
wait

[ ! -e "$W/failed" ] || { echo "release-search-probe: FAIL"; exit 1; }
[ "$(ls "$W" | grep -c '\.got$')" -eq "$(wc -w <<<"$CASES")" ] || { echo "release-search-probe: FAIL (a case did not run)"; exit 1; }
echo "release-search-probe: PASS"
