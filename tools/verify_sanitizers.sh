#!/usr/bin/env bash
#
# Prove that each sanitizer config can report a failure.
#
# For each deliberate defect in //testing/teeth, assert TWO things:
#   1. It FAILS when built under its own sanitizer config, and the output of the
#      test holds the report that the defect must cause. A red result alone is
#      not evidence: a link that fails is red too.
#   2. It PASSES when built without that config.
#
# Assertion 2 matters as much as assertion 1. A defect that fails in both cases
# proves only that the code is broken; it says nothing about the sanitizer. The
# defects are chosen so that an uninstrumented build genuinely exits 0 -- an
# overflow into malloc padding, a signed wrap, a race that only loses updates.
#
# Exit codes follow the repo convention:
#   0  every config has teeth
#   1  a gate failed: a config did not behave as asserted
#   2  a tool failed: bazel could not build or run something
#
# `bazel test` exit codes: 0 = all tests passed, 3 = built but a test failed.
# Every other non-zero status is a TOOL failure, never a test verdict. Status is
# read directly from bazel and never after a pipe, because a pipeline reports
# only its last stage and would hide a red result.

set -uo pipefail

BAZEL=${BAZEL:-bazel}
# Extra flags for every invocation (none are needed in CI).
# DO NOT put --config=host_cc here: that is the gcc toolchain, and gcc on this
# machine cannot link -fsanitize=address at all.
BAZEL_EXTRA=${BAZEL_EXTRA:-}

# THE CONTROL IS THE SAME CLANG WITH NO SANITIZER. Since 2026-11-28 the default
# toolchain is the downloaded clang 23.1.5, and the sanitizer configs use it,
# so the control is the default config and BASELINE_CONFIG is empty. Until
# then both sides pinned the host clang with --config=clang.
#
# The rule behind it is a correction from 2026-08-30. The first version built
# the control with the default gcc while the sanitizer configs used clang, so
# two variables separated the control from the test -- the sanitizer AND the
# compiler -- and a difference could not be attributed to either. It also
# broke on CI: the ubuntu-24.04 runner's gcc-13 rejects -std=c23, so the
# control failed to BUILD there, and the script correctly called it a TOOL
# FAILURE, exit 2.
BASELINE_CONFIG=${BASELINE_CONFIG:-}
BASELINE_NAME=${BASELINE_CONFIG:-the default config}

cd "$(dirname "${BASH_SOURCE[0]}")/.."
rc=0

# Bazel's output goes to a log, not to /dev/null. On 2026-11-30 three CI runs
# printed only "bazel exit 1": the cause, a snapshot.ubuntu.com read timeout,
# was in the output that this script threw away. show_log prints it when a
# result is not the expected one.
LOGDIR=$(mktemp -d) || exit 2
trap 'rm -rf "$LOGDIR"' EXIT
new_log() { mktemp "$LOGDIR/bazel.XXXXXX"; }
show_log() {  # $1 = log file
    local lines
    lines=$(grep -m 10 '^ERROR' "$1")
    [ -n "$lines" ] || lines=$(tail -n 15 "$1")
    printf '%s\n' "$lines" | cut -c1-300 | sed 's/^/      | /'
}

bazel_status() {  # $1 = log file, then the bazel arguments
    local log=$1; shift
    # shellcheck disable=SC2086
    "$BAZEL" test "$@" $BAZEL_EXTRA --test_output=errors >"$log" 2>&1 </dev/null
    return $?
}

check_config() {  # $1 = config, $2 = target, $3 = regex of the report
    local name=$1 target=$2 report=$3 with without with_log without_log
    with_log=$(new_log); without_log=$(new_log)

    bazel_status "$with_log" "$target" "--config=$name"; with=$?
    # shellcheck disable=SC2086
    bazel_status "$without_log" "$target" $BASELINE_CONFIG; without=$?

    if [ "$with" -ne 0 ] && [ "$with" -ne 3 ]; then
        printf '  TOOL FAILURE  %-6s bazel exit %d under --config=%s\n' "$name" "$with" "$name"
        show_log "$with_log"
        return 2
    fi
    if [ "$without" -ne 0 ] && [ "$without" -ne 3 ]; then
        printf '  TOOL FAILURE  %-6s bazel exit %d under the baseline (%s)\n' "$name" "$without" "$BASELINE_NAME"
        show_log "$without_log"
        return 2
    fi
    if [ "$with" -eq 3 ] && ! grep -Eq "$report" "$with_log"; then
        printf '  NO TEETH      %-6s %s is red, but no report matches: %s\n' "$name" "$target" "$report"
        # The start of the report shows if only the function names are absent.
        grep -m 6 -E 'Sanitizer: |runtime error: |^ +#[0-9]+ 0x' "$with_log" | cut -c1-300 | sed 's/^/      | /'
        show_log "$with_log"
        return 1
    fi
    if [ "$with" -eq 3 ] && [ "$without" -eq 0 ]; then
        printf '  HAS TEETH     %-6s %s: red under --config=%s, green under %s\n' "$name" "$target" "$name" "$BASELINE_NAME"
        return 0
    fi
    if [ "$with" -eq 0 ]; then
        printf '  NO TEETH      %-6s the defect PASSED under --config=%s\n' "$name" "$name"
        show_log "$with_log"
    else
        printf '  INVALID       %-6s the defect fails under %s too\n' "$name" "$BASELINE_NAME"
        show_log "$without_log"
    fi
    return 1
}

echo "sanitizer teeth:"
# The two runtime_defect rows cover src/runtime inside a compiled Goo program
# (tools/san). Each report must name a line or a function of src/runtime.
while IFS='|' read -r config target report; do
    check_config "$config" "$target" "$report"
    r=$?
    if [ "$r" -eq 2 ]; then rc=2; elif [ "$r" -eq 1 ] && [ "$rc" -ne 2 ]; then rc=1; fi
done <<'EOT'
asan|//testing/teeth:asan_defect|AddressSanitizer: heap-buffer-overflow
ubsan|//testing/teeth:ubsan_defect|runtime error: signed integer overflow
tsan|//testing/teeth:tsan_defect|WARNING: ThreadSanitizer: data race
asan|//testing/teeth:runtime_defect|#0 0x[0-9a-f]+ in goo_utf8_decode
asan|//testing/teeth:emitted_code_defect|#0 0x[0-9a-f]+ in main
ubsan|//testing/teeth:runtime_defect|src/runtime/runtime\.c:[0-9]+:[0-9]+: runtime error: .*misaligned
EOT

# No row covers src/runtime under tsan, because RUNTIME_SANITIZE_COPTS
# (tools/san/goo_san.bzl) opts it out. Printing it keeps that visible.
echo "coverage:"
echo "  src/runtime is NOT instrumented under tsan: a green tsan run says nothing about the goroutine scheduler"

[ $rc -eq 0 ] && echo "verify_sanitizers: every config has teeth"
exit $rc
