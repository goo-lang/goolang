#!/usr/bin/env bash
# Links runtime_defect.c into a Goo program and runs it.
#
# Exit 0: the program ran as if nothing was wrong (what an uninstrumented
#         runtime does).
# Exit 1: anything else. The output then says which: a sanitizer report, or
#         "TOOL FAILURE". tools/verify_sanitizers.sh accepts a red result only
#         with the report that names the runtime function, so a link that fails
#         cannot look like a sanitizer that works.
set -u

HERE="$(cd "$(dirname "$0")" && pwd)"
W="$(mktemp -d)" || exit 1
trap 'rm -rf "$W"' EXIT
tool_failure() { echo "TOOL FAILURE: $1"; cat "$W/log"; exit 1; }

printf 'package main\n\nimport "fmt"\n\nfunc main() {\n\tfmt.Println("clean")\n}\n' > "$W/p.goo"
# No CSTD_PROBE: in the sanitizer job of CI, CC_PROBE is gcc 13 for the run with
# no sanitizer, and gcc 13 refuses -std=c23.
"$CC_PROBE" -c "$HERE/runtime_defect.c" -o "$W/defect.o" >"$W/log" 2>&1 \
    || tool_failure "the defect does not compile"
"$COMPILER" --link-flag="$W/defect.o" -o "$W/p" "$W/p.goo" >"$W/log" 2>&1 \
    || tool_failure "the program does not compile"

"$W/p" >"$W/out" 2>"$W/log"
rc=$?
cat "$W/log"
[ "$rc" -eq 0 ] || { echo "the program exited $rc"; exit 1; }
[ "$(cat "$W/out")" = "clean" ] || tool_failure "the program printed: $(cat "$W/out")"
