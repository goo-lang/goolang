#!/usr/bin/env bash
# Run scripts/spin_bootstrap.sh under Bazel: the gate (no argument) or
# --self-test. The script builds SPIN from the vendored tarball with `make`,
# so this probe tests the bootstrap itself and takes no spin from a build rule.
#
# Gate mode: the build directory is under the test's own temp directory, and
# SPIN_BOOTSTRAP_IGNORE_PATH=1 forces the build from the tarball. A spin on PATH
# would otherwise answer first, and the build step would go untested (the
# 2026-09-03 incident in scripts/spin_bootstrap.sh).
#
# Self-test mode: the script scrubs its own sub-runs, and one of its controls
# needs the PATH logic to work, so the variable is NOT set for it.
#
# YACC: spin's makefile defaults to `yacc`. A host that has bison and no yacc
# command (the CI image) takes `bison -y`, which //src/parser/gen:bison needs
# anyway.
set -euo pipefail

ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
cd "$ROOT"
export YACC="bison -y"

if [ "${1:-}" = "--self-test" ]; then
	exec bash scripts/spin_bootstrap.sh --self-test
fi
export SPIN_BUILD_DIR="$TEST_TMPDIR/spin-build"
export SPIN_BOOTSTRAP_IGNORE_PATH=1
out="$(bash scripts/spin_bootstrap.sh)"
echo "$out"
bin="$(printf '%s\n' "$out" | tail -n1)"
case "$bin" in
"$SPIN_BUILD_DIR"/*) ;;
*)
	echo "spin-bootstrap-probe: FAIL (the spin is $bin, not one built under $SPIN_BUILD_DIR)" >&2
	exit 1
	;;
esac
echo "spin-bootstrap-probe: PASS ($bin)"
