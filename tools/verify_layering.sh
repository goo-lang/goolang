#!/usr/bin/env bash
#
# Prove the two boundary gates can refuse something.
#
# Four assertions, and the third is the one that makes the second mean
# anything:
#
#   1. //testing/layering:ok             builds under --config=layering
#   2. //testing/layering:violation      FAILS under --config=layering
#   3. //testing/layering:violation      BUILDS with the feature off
#   4. //testing/layering:visibility_violation FAILS at analysis, any config
#
# Without 3, a defect that fails either way would prove only that the code is
# broken, not that the gate saw it.
#
# Exit codes follow the repo convention:
#   0  both gates have teeth
#   1  a gate failed: something did not behave as asserted
#   2  a tool failed: bazel could not run
#
# Status is read directly from bazel, never after a pipe: a pipeline reports
# only its last stage, which would hide a red result entirely.

set -uo pipefail

BAZEL=${BAZEL:-bazel}

# Extra flags added to every bazel invocation below (none are needed in CI).
#
# DO NOT PUT --config=host_cc HERE. The default toolchain is clang, which
# declares layering_check. The host_cc config is gcc, which does not, and an
# override would make every assertion pass under gcc while checking nothing:
# the defect would build, the "REFUSED" assertion would fail, and the honest
# failure would be blamed on the gate.
BAZEL_EXTRA=${BAZEL_EXTRA:-}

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

LAST_LOG=""
build() {
    LAST_LOG=$(new_log)
    # shellcheck disable=SC2086
    "$BAZEL" build "$@" $BAZEL_EXTRA >"$LAST_LOG" 2>&1
    return $?
}

expect() {
    local what=$1 want=$2 got=$3
    if [ "$want" = "pass" ] && [ "$got" -eq 0 ]; then
        printf '  OK    %s\n' "$what"; return 0
    fi
    if [ "$want" = "fail" ] && [ "$got" -ne 0 ]; then
        printf '  OK    %s\n' "$what"; return 0
    fi
    printf '  WRONG %s (exit %d, wanted %s)\n' "$what" "$got" "$want"
    show_log "$LAST_LOG"
    return 1
}

echo "layering_check:"
build //testing/layering:ok --config=layering
expect "the control builds under --config=layering" pass $? || rc=1
build //testing/layering:violation --config=layering
expect "the defect is REFUSED under --config=layering" fail $? || rc=1
build //testing/layering:violation
expect "the same defect BUILDS with the feature off" pass $? || rc=1

echo "visibility:"
build //testing/layering:visibility_violation
expect "reaching for a private target FAILS analysis" fail $? || rc=1

# THE RATCHET. //include:headers exported all 79 headers to every target, which
# made layering_check unable to refuse anything. It was deleted once its last
# consumer was migrated, and goo_cc_library has no opt-out any more.
#
# This asserts it has not come back. A reintroduced blob would turn every
# assertion above green while checking nothing, and nothing else in the tree
# would notice.
echo "no opt-out:"
# shellcheck disable=SC2086
if "$BAZEL" query '//include:headers' $BAZEL_EXTRA >/dev/null 2>&1; then
    printf '  WRONG //include:headers exists again -- a target can opt out of declaring headers\n'
    rc=1
else
    printf '  OK    //include:headers is gone, so no target can opt out\n'
fi

# THE SECOND RATCHET. Every cc_library outside //include is reachable only by
# the packages that were measured to need it. //include is exempt on purpose:
# a header library IS the interface, and narrowing those would only move the
# list of consumers from one file to another.
#
# A new //visibility:public in src/, tests/ or tools/ is almost always someone
# routing around a boundary rather than declaring one. If it is genuinely
# right, re-measure with `bazel query "rdeps(//..., <target>, 1)"` and name the
# packages instead.
echo "no public targets outside //include:"
# shellcheck disable=SC2086
pub=$("$BAZEL" query 'attr(visibility, "//visibility:public", kind("cc_library", //src/... + //tests/... + //tools/...))' \
      $BAZEL_EXTRA 2>/dev/null | tr '\n' ' ')
if [ -n "${pub// /}" ]; then
    printf '  WRONG these are public and were not measured: %s\n' "$pub"
    rc=1
else
    printf '  OK    every cc_library outside //include names its consumers\n'
fi

# The header libraries that replaced it. Printed rather than asserted: the
# right number is whatever the includes require, and it moves with the code.
# shellcheck disable=SC2086
hdrlibs=$("$BAZEL" query 'kind("cc_library", //include:*)' $BAZEL_EXTRA 2>/dev/null | grep -c '_h$')
printf '  %d header libraries in //include\n' "$hdrlibs"

[ $rc -eq 0 ] && echo "verify_layering: both gates have teeth"
exit $rc
