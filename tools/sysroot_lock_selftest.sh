#!/bin/bash
# Runs `tools/sysroot_lock.py --self-test` on the committed fixtures. Needs
# python3 and gpgv on the host (the GitHub runner has both).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
exec python3 -I "$here/sysroot_lock.py" --self-test "$here/testdata/sysroot_lock"
