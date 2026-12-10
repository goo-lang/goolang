#!/usr/bin/env bash
# Run scripts/spin_deadlock_model_probe.sh (the gate, or --self-test) with the
# spin that //third_party:spin built from the vendored tarball. The probe and
# its runner find spin through scripts/spin_bootstrap.sh, whose first choice is
# a spin on PATH, so a private directory that holds only that binary goes first
# on PATH. The host spin of ~/.local/bin is never used: CI has none, and a gate
# that passed on it would pass on the workstation only. The check below fails
# when the first spin on PATH is not the built one.
set -euo pipefail

ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
cd "$ROOT"

if [ ! -x "$SPIN_BUILT" ]; then
	echo "spin-deadlock-model-probe: FAIL (no built spin at $SPIN_BUILT)" >&2
	exit 1
fi
BIN="$(mktemp -d)"
trap 'rm -rf "$BIN"' EXIT
ln -s "$(cd "$(dirname "$SPIN_BUILT")" && pwd)/spin" "$BIN/spin"
export PATH="$BIN:$PATH"
if [ "$(command -v spin)" != "$BIN/spin" ]; then
	echo "spin-deadlock-model-probe: FAIL (the first spin on PATH is $(command -v spin), not the built one)" >&2
	exit 1
fi
# The bootstrap script never builds here, because the PATH spin is usable, but
# a build directory under the test's own temp directory keeps a fallback out of
# the runfiles tree.
export SPIN_BUILD_DIR="$TEST_TMPDIR/spin-build"
bash scripts/spin_deadlock_model_probe.sh "$@"
