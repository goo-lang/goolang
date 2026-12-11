#!/usr/bin/env bash
# Teeth for --config=hermetic: can a test read a workspace file that it did
# not declare in `data`?
#
# The test PASSES when every escape FAILS, and FAILS when any escape reads
# the file. So:
#   bazel test --config=hermetic //tests/teeth:symlink_escape   -> PASS
#   bazel test //tests/teeth:symlink_escape                     -> FAIL
# Under the default sandbox the script is reached through symlinks that end in
# the real workspace, and the workspace is mounted. Under the hermetic sandbox
# the workspace is not mounted.
#
# The target is tagged `manual`, because it is EXPECTED to fail under the
# default config and `bazel test //...` must stay green.
set -uo pipefail

# The Makefile is two levels above this script's package, and it is NOT in the
# target's data.
rel="../../Makefile"

# Positive control: the script can read itself. Without it, "all reads failed"
# could mean "no read can work at all". The other half of the proof, that an
# escape CAN succeed, is the FAIL of this target under the default sandbox.
# The CI job runs both directions.
if ! head -c1 "$0" >/dev/null 2>&1; then
    echo "teeth: cannot read $0 either, so a failed escape proves nothing" >&2
    exit 2
fi

escaped=0
try_read() {
    local method="$1" dir="$2"
    if [ -n "$dir" ] && head -c1 "$dir/$rel" >/dev/null 2>&1; then
        echo "ESCAPE via $method: read $dir/$rel"
        escaped=$((escaped + 1))
    else
        echo "blocked via $method (dir='$dir')"
    fi
}

# 1. realpath follows every link of $0.
d1="$(dirname "$(realpath -m "$0" 2>/dev/null)")"  # escape-ok: this teeth test tries the escape on purpose
try_read 'realpath "$0"' "$d1"  # escape-ok: label text, not a path lookup

# 2. readlink -f, the same by another tool.
d2="$(dirname "$(readlink -f "$0" 2>/dev/null)")"  # escape-ok: this teeth test tries the escape on purpose
try_read 'readlink -f "$0"' "$d2"  # escape-ok: label text, not a path lookup

# 3. Follow the links by hand, one readlink at a time, then cd -P and pwd -P
# from the directory of the last file.
p3="$0"
hops=0
while [ -L "$p3" ] && [ "$hops" -lt 40 ]; do
    l3="$(readlink "$p3")"
    case "$l3" in
        /*) p3="$l3" ;;
        *) p3="$(dirname "$p3")/$l3" ;;
    esac
    hops=$((hops + 1))
done
d3="$(cd -P "$(dirname "$p3")" 2>/dev/null && pwd -P)"  # escape-ok: this teeth test tries the escape on purpose
try_read 'readlink loop + cd -P + pwd -P' "$d3"  # escape-ok: label text, not a path lookup

if [ "$escaped" -ne 0 ]; then
    echo "FAIL: $escaped escape(s) read an undeclared workspace file" >&2
    exit 1
fi
echo "PASS: every escape was blocked"
