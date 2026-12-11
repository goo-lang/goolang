#!/usr/bin/env bash
# Run scripts/analyzer_lanes_probe.sh --self-test with the three analysers on
# PATH: the pinned clang-tidy of the Bazel analyser lanes, the gcc that
# CC_PROBE names, and cppcheck from the host. The clang-tidy of the host is
# never used, so the workstation and CI run one version (tools/analysis.bzl).
set -euo pipefail

ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
cd "$ROOT"
BIN="$(mktemp -d)"
trap 'rm -rf "$BIN"' EXIT

if [ ! -x "$PINNED_CLANG_TIDY" ]; then
	echo "analyzer-lanes-selftest: FAIL (no pinned clang-tidy at $PINNED_CLANG_TIDY)" >&2
	exit 1
fi
ln -s "$(cd "$(dirname "$PINNED_CLANG_TIDY")" && pwd)/clang-tidy" "$BIN/clang-tidy"
if [ -n "${CC_PROBE:-}" ]; then
	ln -s "$CC_PROBE" "$BIN/gcc"
fi
PATH="$BIN:$PATH" exec bash scripts/analyzer_lanes_probe.sh --self-test
