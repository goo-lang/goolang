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
#        scripts/package_test_probe.sh --self-test
# Exit: 0 pass, 1 a package failed, 2 no compiler or no test file.
set -uo pipefail

SELF="$(cd "$(dirname "$0")" && pwd)/$(basename "$0")"
ROOT="$PWD"

# --self-test: this script in a small tree, against a compiler that fails for the
# package that $FAKE names. Each case differs from the first one in one property.
self_test() {
    local work bad=0
    work="$(mktemp -d)" || return 2
    # shellcheck disable=SC2064  # the path of now
    trap "rm -rf '$work'" EXIT
    mkdir -p "$work/tree/goostd/inside" "$work/tree/tests/stdlib/outside" "$work/empty/goostd" "$work/empty/tests/stdlib"
    touch "$work/tree/goostd/inside/a_test.goo" "$work/tree/tests/stdlib/outside/b_test.goo"
    cat > "$work/goo" <<'FAKE_GOO'
#!/usr/bin/env bash
case "$FAKE:$2" in
    exit:goostd/inside) echo "--- FAIL: TestA"; exit 1 ;;
    external:tests/stdlib/outside) echo "--- FAIL: TestB"; exit 1 ;;
    silent:goostd/inside) exit 0 ;;
esac
echo ok
FAKE_GOO
    chmod +x "$work/goo"
    self_case() { # NAME TREE WANTED-EXIT TEXT
        local rc
        (cd "$work/$2" && FAKE="$1" COMPILER="$work/goo" "$SELF") > "$work/case" 2>&1
        rc=$?
        if [ "$rc" -eq "$3" ] && grep -q -- "$4" "$work/case"; then
            echo "  $1: exit $rc, as wanted"
        else
            echo "  FAIL: $1 gave exit $rc, wanted $3 and the text '$4'"
            sed 's/^/    /' "$work/case"
            bad=1
        fi
    }
    self_case good tree 0 "2 packages, 0 failed"
    self_case exit tree 1 "FAIL goostd/inside (exit 1)"
    self_case external tree 1 "FAIL tests/stdlib/outside (exit 1)"
    self_case silent tree 1 "FAIL goostd/inside (exit 0)"
    self_case nothing empty 2 "no \*_test.goo file"
    if [ "$bad" -ne 0 ]; then echo "package-test-probe --self-test: FAIL"; return 1; fi
    echo "package-test-probe --self-test: PASS"
}
if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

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
