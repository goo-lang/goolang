#!/usr/bin/env bash
# no-skip-bazel-probe: a Bazel target whose tool is missing must FAIL.
#
# WHY. scripts/no_skip_probe.sh proves this for the Make gates. Two gates that
# once skipped without valgrind (arc-uaf-selftest, ast-free-leak-selftest) now
# run as Bazel targets, and their Make recipes are deleted, so that probe can no
# longer call them. This probe proves the same rule on the Bazel side: with
# valgrind missing, `bazel test` must exit 3 (a test failed) and the test log
# must carry a FAIL line that names GOO_PROBE_NO_SKIP (goo_script_probe sets it
# on every target). A target that passes, or that fails for another reason, is
# reported.
#
# HOW. The test environment gets PATH=<dir> by --test_env. Bazel's default test
# PATH is fixed, so this is the only way to remove one tool without changing
# the machine. Two directories hold symlinks to every tool of the fixed system
# directories: one without valgrind (the defect), one with it (the control).
# The control must be GREEN, or a red defect could be the scrubbed PATH and not
# the missing tool. The directories are built from fixed paths, never from the
# caller's PATH.
#
# TOOL PER TARGET. A target is "label" (the tool is valgrind) or "label@tool"
# (the tool is the name after the "@"). archive_determinism_probe is
# "...@ar": it came from scripts/no_skip_probe.sh, whose row removed `ar`.
# arena_rss_probe is "...@time". Its script reads /usr/bin/time by an absolute
# path (GOO_TIME_BIN), which no PATH change can hide, so the defect run also
# sets --test_env=GOO_TIME_BIN=/nonexistent/time (defect_flags below). The row
# of scripts/no_skip_probe.sh did the same with the environment of its command.
#
# Usage: tools/no_skip_bazel_probe.sh [--self-test]
# Environment:
#   BAZEL        the bazel command            (default: tools/bazel_local.sh)
#   BAZEL_EXTRA  extra bazel test flags       (CI: --test_env=CC_PROBE=...)
#   NSB_TARGETS  the targets, space separated (the self-test sets it)
# Exit: 0 pass, 1 a target does not fail on a missing tool, 2 the tool failed.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"
PROBE="no-skip-bazel-probe"
TOOL="valgrind"   # the default: a target without an "@tool" suffix
TOOL_DIRS="/usr/local/bin /usr/bin /bin"
DEFAULT_TARGETS="//tests/probes:arc_uaf_selftest //tests/probes:ast_free_leak_selftest
 //tests/probes:arc_concat_operand_probe //tests/probes:arc_loop_carried_probe
 //tests/probes:arc_map_key_local_probe //tests/probes:arc_multi_assign_probe
 //tests/probes:arc_reassign_probe //tests/probes:arc_release_probe
 //tests/probes:arc_uaf_probe //tests/probes:arena_valgrind_probe
 //tests/probes:ast_free_leak_probe //tests/probes:arc_daemon_blocks_probe
 //tests/probes:archive_determinism_probe@ar //tests/probes:arena_rss_probe@time
 //tests/probes:freestanding_run_arm@qemu-arm //tests/probes:freestanding_run_riscv64@qemu-riscv64"

# build_path DIR OMIT: symlink every tool of TOOL_DIRS into DIR, except OMIT
# (and its companions, valgrind-listener and so on). The match is OMIT or
# OMIT-*, so omitting `ar` keeps `arch` and `arping`.
build_path() {
    local dir="$1" omit="$2" d f n
    for d in $TOOL_DIRS; do
        [ -d "$d" ] || continue
        for f in "$d"/*; do
            n="$(basename "$f")"
            [ -x "$f" ] && [ ! -d "$f" ] || continue
            case "$n" in "$omit"|"$omit"-*) continue ;; esac
            [ -e "$dir/$n" ] || ln -s "$f" "$dir/$n"
        done
    done
}

# defect_flags TOOL: extra bazel flags for the defect run of a target whose
# script names its tool by an absolute path, so that the PATH cannot remove it.
defect_flags() {
    case "$1" in
        time) echo "--test_env=GOO_TIME_BIN=/nonexistent/time" ;;
    esac
}

# check_targets BAZEL WORKDIR TARGETS...: run control and defect for each.
# Each target is "label" or "label@tool". The PATH directories are rebuilt for
# each target, because the tool to remove differs between targets.
check_targets() {
    local bazel="$1" work="$2" bad=0 n=0 entry t TOOL rc out
    shift 2
    for entry in "$@"; do
        n=$((n + 1))
        t="${entry%%@*}"
        TOOL=valgrind
        [ "$t" = "$entry" ] || TOOL="${entry#*@}"
        rm -rf "${work:?}/with" "${work:?}/without"
        mkdir -p "$work/with" "$work/without"
        build_path "$work/with" "NONE-OMITTED-ZZZ"
        build_path "$work/without" "$TOOL"
        if [ ! -e "$work/with/$TOOL" ]; then
            echo "$PROBE: TOOL FAILURE $TOOL is not installed here, so the control cannot run" >&2
            return 2
        fi
        if [ -e "$work/without/$TOOL" ]; then
            echo "$PROBE: TOOL FAILURE the scrubbed PATH still holds $TOOL" >&2
            return 2
        fi
        # shellcheck disable=SC2086  # BAZEL_EXTRA is a word list
        out="$("$bazel" test --nocache_test_results --test_output=all \
            --test_env=PATH="$work/with" ${BAZEL_EXTRA:-} "$t" 2>&1 </dev/null)"
        rc=$?
        if [ "$rc" -ne 0 ]; then
            echo "  $t: FAIL (control with $TOOL on the PATH exited $rc, not 0)"
            printf '%s\n' "$out" | tail -5 | sed 's/^/      /'
            bad=$((bad + 1))
            continue
        fi
        # shellcheck disable=SC2086
        out="$("$bazel" test --nocache_test_results --test_output=all \
            --test_env=PATH="$work/without" $(defect_flags "$TOOL") ${BAZEL_EXTRA:-} "$t" 2>&1 </dev/null)"
        rc=$?
        if [ "$rc" -eq 0 ]; then
            echo "  $t: FAIL (exit 0 without $TOOL: the target skips instead of failing)"
            bad=$((bad + 1))
        elif [ "$rc" -ne 3 ]; then
            echo "  $t: FAIL (bazel exited $rc, not 3: a crash is not a verdict)"
            printf '%s\n' "$out" | tail -5 | sed 's/^/      /'
            bad=$((bad + 1))
        elif ! grep 'FAIL' <<<"$out" | grep -q 'GOO_PROBE_NO_SKIP'; then
            echo "  $t: FAIL (test failed without $TOOL, but no FAIL line names GOO_PROBE_NO_SKIP)"
            printf '%s\n' "$out" | tail -5 | sed 's/^/      /'
            bad=$((bad + 1))
        else
            echo "  $t: ok (control green, exit 3 without $TOOL)"
        fi
    done
    if [ "$n" -eq 0 ]; then
        echo "$PROBE: TOOL FAILURE the target list is empty: nothing was tested" >&2
        return 2
    fi
    [ "$bad" -eq 0 ]
}

self_test() {
    local rc=0 status out t
    S="$(mktemp -d)"  # global: the EXIT trap runs after this function returns
    trap 'rm -rf "$S"' EXIT
    export PATH=/usr/bin:/bin
    echo "=== $PROBE --self-test ==="

    # A stub bazel. MODE picks how the target behaves when its PATH has no
    # valgrind. The stub reads the PATH directory from the --test_env flag.
    cat >"$S/bazel" <<'STUB'
#!/bin/bash
p=""; tb=""; for a in "$@"; do case "$a" in --test_env=PATH=*) p="${a#--test_env=PATH=}" ;; --test_env=GOO_TIME_BIN=*) tb=1 ;; esac; done
if [ -e "$p/valgrind" ] && [ -e "$p/ar" ] && [ -z "$tb" ]; then
    [ "$MODE" = control-red ] && { echo "FAIL (the control broke)"; exit 3; }
    exit 0
fi
case "$MODE" in
    good|control-red) echo "x: FAIL (a tool is not found, and GOO_PROBE_NO_SKIP forbids a skip)"; exit 3 ;;
    skips) echo "x: SKIPPED (valgrind not found)"; exit 0 ;;
    crash) exit 1 ;;
    other) echo "x: FAIL (something else broke)"; exit 3 ;;
esac
STUB
    chmod +x "$S/bazel"

    run_case() {  # name want_exit mode pattern [targets]
        local name="$1" want="$2" mode="$3" pat="$4" targets="${5:-//t:a //t:b}"
        rm -rf "${S:?}/w"; mkdir "$S/w"
        # shellcheck disable=SC2086
        out="$(MODE="$mode" check_targets "$S/bazel" "$S/w" $targets 2>&1)"
        status=$?
        if [ "$status" -ne "$want" ] || ! grep -qE -- "$pat" <<<"$out"; then
            echo "  CASE FAILED: $name (exit $status, wanted $want, pattern /$pat/)"
            printf '%s\n' "$out" | sed 's/^/      /'
            rc=1
            return
        fi
        echo "  ok: $name"
    }

    # Fake tool directory: the self-test must not read machine state.
    mkdir -p "$S/fakebin"
    for t in env bash valgrind valgrind-listener ar arch time; do
        printf '#!/bin/sh\n' >"$S/fakebin/$t"; chmod +x "$S/fakebin/$t"
    done
    TOOL_DIRS="$S/fakebin"
    run_case "a target that fails on the missing tool -> PASS" 0 good '//t:a: ok'
    run_case "a target that skips (exit 0) -> FAIL" 1 skips 'exit 0 without valgrind'
    run_case "a crash with no verdict -> FAIL" 1 crash 'bazel exited 1, not 3'
    run_case "a failure that does not name the skip rule -> FAIL" 1 other 'no FAIL line names GOO_PROBE_NO_SKIP'
    run_case "a control that is red -> FAIL" 1 control-red 'control with valgrind on the PATH exited 3'
    run_case "a target with an @ar suffix is tested without ar -> PASS" 0 good '//t:a: ok \(control green, exit 3 without ar\)' '//t:a@ar'
    run_case "an @ar target that skips -> FAIL" 1 skips 'exit 0 without ar' '//t:a@ar'
    run_case "a target with an @time suffix gets GOO_TIME_BIN in the defect run -> PASS" 0 good '//t:a: ok \(control green, exit 3 without time\)' '//t:a@time'
    run_case "an @time target that skips -> FAIL" 1 skips 'exit 0 without time' '//t:a@time'
    run_case "an empty target list -> exit 2" 2 good 'target list is empty' ' '

    # The scrub must remove the tool and its companions, and keep the others.
    mkdir "$S/p"
    build_path "$S/p" "$TOOL"
    if [ -e "$S/p/valgrind" ] || [ -e "$S/p/valgrind-listener" ] || [ ! -e "$S/p/env" ]; then
        echo "  CASE FAILED: build_path kept valgrind or dropped env"
        rc=1
    else
        echo "  ok: build_path omits valgrind and keeps env"
    fi
    mkdir "$S/q"
    build_path "$S/q" ar
    if [ -e "$S/q/ar" ] || [ ! -e "$S/q/arch" ]; then
        echo "  CASE FAILED: build_path kept ar, or dropped arch"
        rc=1
    else
        echo "  ok: build_path omits ar and keeps arch"
    fi

    echo
    if [ "$rc" -eq 0 ]; then
        echo "$PROBE --self-test: TEETH CONFIRMED"
    else
        echo "$PROBE --self-test: TEETH MISSING"
    fi
    return "$rc"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT" || exit 2
BAZEL="${BAZEL:-$ROOT/tools/bazel_local.sh}"
# shellcheck disable=SC2206
targets=(${NSB_TARGETS:-$DEFAULT_TARGETS})

# The directories live under build/ in the workspace: a sandbox may hide /tmp,
# the test must be able to follow the PATH it is given, and git and Bazel both
# ignore build/ (a killed run leaves the directory behind).
mkdir -p "$ROOT/build" || { echo "$PROBE: TOOL FAILURE mkdir build" >&2; exit 2; }
W="$(mktemp -d "$ROOT/build/no-skip-bazel.XXXXXX")" || { echo "$PROBE: TOOL FAILURE mktemp" >&2; exit 2; }
trap 'rm -rf "$W"' EXIT

echo "=== $PROBE: each Bazel target must FAIL when its tool is missing ==="
check_targets "$BAZEL" "$W" "${targets[@]}"
rc=$?
[ "$rc" -eq 0 ] || { echo "$PROBE: FAIL"; exit "$rc"; }
echo "$PROBE: PASS (${#targets[@]} targets fail when their tool is missing)"
