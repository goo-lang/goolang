#!/usr/bin/env bash
# subcommand-probe (Makefile recipe, P5.3): goo build / run / help subcommands.
# build = Go parity (executable named <stem> in the cwd); run = compile to a
# temp binary, forward args after `--`, propagate the exit code, clean up;
# legacy flag-form invocations stay byte-compatible. Moved from the Make
# recipe; every assertion kept.
set -u

fail() { echo "FAIL: $1"; exit 1; }

# Under Bazel $0 is the test wrapper, so the root of the runfiles comes from TEST_SRCDIR.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
# The programs import os, which has Goo source.
export GOOROOT="${GOOROOT:-$ROOT}"
# COMPILER is the contract a Bazel sh_test uses to point this probe at the
# compiler it built: bin/goo does not exist inside the sandbox. Unset, this
# behaves as it did under make.
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
# A relative COMPILER (a Bazel rootpath) breaks as soon as a case changes
# directory, so name it absolutely. GOO_RUNTIME gets the same treatment.
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
if [ -n "${GOO_RUNTIME:-}" ]; then
    GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
    export GOO_RUNTIME
fi
# --self-test proves THIS script can go red. A pass-through stub (the control)
# must stay green, and a stub that breaks the behaviour under test (goo run drops the program arguments)
# must turn the script red. Without the control, a broken harness reads as
# success.
if [ "${1:-}" = "--self-test" ]; then
    SELF="subcommand_probe --self-test"
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    REAL="$COMPILER"
    stub() {
        { echo '#!/usr/bin/env bash'; echo "REAL='$REAL'"; printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    run() { COMPILER="$SW/goo" "$0" >"$SW/out.log" 2>&1; }

    stub '"$REAL" "$@"'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi

    stub 'args=()
drop=0
for a in "$@"; do
    if [ "$drop" -eq 1 ]; then continue; fi
    if [ "$a" = "--" ]; then drop=1; continue; fi
    args+=("$a")
done
exec "$REAL" "${args[@]}"'
    if run; then echo "$SELF: FAIL (stayed green after: goo run drops the program arguments)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'goo run drops the program arguments' turns it red"; fi

    # The stricter check: goo run must leave no binary in the current directory.
    # This stub runs the real compiler and then leaves a binary there.
    stub '"$REAL" "$@"; rc=$?
if [ "${1:-}" = run ]; then : > "$(basename "${2%.goo}")"; fi
exit $rc'
    if run; then echo "$SELF: FAIL (stayed green after: goo run leaves a binary in the cwd)"
         sed 's/^/        /' "$SW/out.log"; exit 1
    else echo "    ok: 'goo run leaves a binary in the cwd' turns it red"; fi
    echo "$SELF: PASS"
    exit 0
fi

# Written only under TEST_TMPDIR (or /tmp outside Bazel), never into the tree.
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/probe.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
cd "$W" || fail "cannot enter scratch directory"
mkdir -p subcmd

# help: exits 0 and prints usage
"$COMPILER" help >subcmd/help.log 2>&1
rc=$?
if [ "$rc" -ne 0 ] || ! grep -q "Usage:" subcmd/help.log; then
    cat subcmd/help.log
    fail "goo help: rc=$rc or no Usage text"
fi

# build: Go parity -- executable named <stem> in the cwd
printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("built") }\n' > subcmd/sub_build.goo
[ -s subcmd/sub_build.goo ] || fail "empty fixture"
rm -f subcmd/sub_build subcmd/sub_build.out
( cd subcmd && "$COMPILER" build sub_build.goo >build.log 2>&1 ) \
    || { cat subcmd/build.log; fail "goo build failed"; }
[ -x subcmd/sub_build ] || fail "goo build did not produce ./sub_build"
[ -e subcmd/sub_build.out ] && fail "goo build produced legacy .out name too"
out="$(./subcmd/sub_build)"
[ "$out" = "built" ] || fail "built binary printed '$out'"

# run: forwards args after -- and prints via os.Args
printf 'package main\nimport "fmt"\nimport "os"\nfunc main() {\n\tfmt.Println(len(os.Args) >= 1)\n\tif len(os.Args) > 1 {\n\t\tfmt.Println(len(os.Args))\n\t\tfmt.Println(os.Args[1])\n\t}\n}\n' > subcmd/sub_args.goo
out="$("$COMPILER" run subcmd/sub_args.goo -- alpha beta 2>subcmd/run_args.err)"
rc=$?
if [ "$rc" -ne 0 ] || [ "$out" != "$(printf 'true\n3\nalpha')" ]; then
    cat subcmd/run_args.err
    fail "goo run arg forwarding: rc=$rc, out='$out'"
fi

# run: exit-code propagation
printf 'package main\nimport "os"\nfunc main() { os.Exit(5) }\n' > subcmd/sub_exit.goo
"$COMPILER" run subcmd/sub_exit.goo >subcmd/run_exit.log 2>&1
rc=$?
[ "$rc" -eq 5 ] || { cat subcmd/run_exit.log; fail "goo run exited $rc, want 5"; }

# run: no binary left behind next to the source. STRICTER than the recipe:
# the cwd is checked too, since "goo run" must not drop one there (R141; green
# on the plain tree).
for left in subcmd/sub_exit subcmd/sub_exit.out sub_exit sub_exit.out; do
    [ -e "$left" ] && fail "goo run left a binary behind ($left)"
done

# run: compile error still exits exactly 1
printf 'package main\nfunc main() { not goo at all }\n' > subcmd/sub_bad.goo
"$COMPILER" run subcmd/sub_bad.goo >subcmd/run_bad.log 2>&1
rc=$?
[ "$rc" -eq 1 ] || fail "run compile error exited $rc, want 1"

# legacy flag form stays byte-compatible
printf 'package main\nimport "fmt"\nfunc main() { fmt.Println("legacy") }\n' > subcmd/sub_legacy.goo
"$COMPILER" subcmd/sub_legacy.goo -o subcmd/sub_legacy_probe >subcmd/legacy.log 2>&1 \
    || { cat subcmd/legacy.log; fail "legacy flag form broke"; }
out="$(./subcmd/sub_legacy_probe)"
[ "$out" = "legacy" ] || fail "legacy binary printed '$out'"
echo "subcommand-probe: PASS (help, build Go-parity naming, run args+exit+cleanup, legacy intact)"
