#!/usr/bin/env bash
# package_test_probe.sh: run the tests of the library packages.
#
# `goo test` runs on each directory below that holds a *_test.goo file:
#   goostd/<path>        a test that is in the package itself
#   tests/stdlib/<path>  an external test, copied from Go (package <name>_test).
#                        A package that is part source and part shim (math) needs
#                        this form, because its shim half is absent when it is the
#                        entry package.
# check_stdlib_coverage.sh counts a symbol in these files as covered, so a gate
# must run them.
#
# Usage: scripts/package_test_probe.sh, from the root of the tree
# Exit: 0 pass, 1 a package failed, 2 no compiler or no test file.
set -uo pipefail

ROOT="$PWD"
COMPILER="${COMPILER:-bin/goo}"
case "$COMPILER" in /*) ;; *) COMPILER="$ROOT/$COMPILER" ;; esac
[ -x "$COMPILER" ] || { echo "package-test-probe: no compiler at $COMPILER" >&2; exit 2; }

# -L: Bazel gives the tree as symlinks.
mapfile -t dirs < <(find -L goostd tests/stdlib -name '*_test.goo' -exec dirname {} + | LC_ALL=C sort -u)
[ "${#dirs[@]}" -gt 0 ] || { echo "package-test-probe: no *_test.goo file below $ROOT" >&2; exit 2; }

failed=0
for dir in "${dirs[@]}"; do
    out="$("$COMPILER" test "$dir" 2>&1 </dev/null)"
    code=$?
    if [ "$code" -eq 0 ] && [ "$out" = "ok" ]; then
        echo "ok   $dir"
    else
        echo "FAIL $dir (exit $code)"
        printf '%s\n' "$out" | head -20 | sed 's/^/     /'
        failed=$((failed + 1))
    fi
done
echo "package-test-probe: ${#dirs[@]} packages, $failed failed"
[ "$failed" -eq 0 ]
