#!/usr/bin/env bash
# env_probes: four Make gates whose run needs more than the fixture runner
# (tools/run_probe.sh) can state. The gate name is the first argument.
# The Make recipes are deleted. Each recipe assertion and the line that holds
# it (R128):
#
# deadlock-goroutine-probe (Makefile:591 at base 4df3f213)
#   - the compile exits 0                       -> compile_prog
#   - the run does not hang: `timeout 10`, and exit 124 is a FAIL "hang"
#                                               -> run_deadlock_goroutine
#   - the run exits 0 (any other exit is a FAIL)  -> run_deadlock_goroutine
#   - stdout is empty (`[ -s out ]` is a FAIL: one newline byte counts)
#                                               -> run_deadlock_goroutine
#   The runner cannot hold the last one: --expected compares through $(...),
#   which drops trailing newlines, and --stdout-equals demands a newline.
#
# cwd-link-probe (Makefile:825)
#   - the compile runs from a directory that is not the repo root, with
#     GOO_RUNTIME set to the empty string       -> run_cwd_link
#   - the compile exits 0                       -> run_cwd_link
#   - the program prints exactly 7 ($(...) drops trailing newlines, as the
#     recipe's own comparison did)              -> run_cwd_link
#   Under Bazel the test cwd is the runfiles root, which holds the files the
#   compiler must find on its own. The compile therefore runs from an empty
#   directory under TEST_TMPDIR. The compiler binary is COPIED to
#   <scratch>/bin/goo and the archive linked to <scratch>/lib/, which is the
#   dev-tree layout (bin/goo beside lib/) that the make recipe ran in place.
#   A copy and not a symlink: the compiler reads /proc/self/exe, which
#   resolves a symlink to the real file.
#   Stricter (R141): GOOROOT is unset (the third tier of the archive lookup,
#   $GOOROOT/lib, would hide a broken exe-relative tier), and the program
#   must exit 0 (the recipe read only the output).
#
# readline-probe (Makefile:1002)
#   - the compile exits 0                       -> compile_prog
#   - stdin is 'alpha\nbeta\ngamma\n', read from a FILE redirection, not a
#     pipe, so $? is the program's own status   -> run_readline
#   - the run exits 0                           -> run_readline
#   - stdout equals examples/os_readline_probe.probe_expected.txt, byte for
#     byte (diff -u), final newline included    -> run_readline
#
# stencil-race-runbook-probe (Makefile:646)
#   - docs/lanes-race-runbook.md exists (a regular file, `-f`) -> run_runbook
#   - the file holds each of the four section headings, as a fixed string
#     anywhere in the file (grep -qF, no anchor). Every missing heading is
#     reported, then the probe fails            -> run_runbook
#
# --self-test proves THIS script can go red, for all four gates. A stub
# compiler (or a copy of the doc) that is right must stay green (the control).
# Each other stub breaks one thing a gate checks and must turn the script red.
# Without the control, a broken harness reads as success.
#
# usage: env_probes.sh GATE [PATH]      PATH is the doc, for the runbook gate
#        env_probes.sh --self-test
#        (COMPILER and GOO_RUNTIME in the env, runfiles for the fixtures)
set -u

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then SELF_TEST=1; GATE=self-test
else
    GATE="${1:-}"
    case "$GATE" in
        deadlock-goroutine-probe|cwd-link-probe|readline-probe|stencil-race-runbook-probe) ;;
        *) echo "env-probes: FAIL (unknown gate '$GATE')"; exit 1 ;;
    esac
    shift
fi
fail() { echo "$GATE: FAIL ($1)"; exit 1; }

# Under Bazel $0 is the test wrapper, so the root of the runfiles comes from
# TEST_SRCDIR. Under a hand run it is above scripts/.
if [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
DOC="${1:-$ROOT/docs/lanes-race-runbook.md}"
# The limit of the deadlock-goroutine run, in seconds. The recipe used 10.
# Only the self-test lowers it, because it cannot wait 10 s for a hang stub.
LIMIT="${ENV_PROBES_TIMEOUT:-10}"
case "$LIMIT" in ''|*[!0-9]*|0) fail "ENV_PROBES_TIMEOUT '$LIMIT' is not a positive integer" ;; esac

# The compiler and the archive, for the three compiler gates and the self-test.
need_compiler() {
    COMPILER="${COMPILER:-$ROOT/bin/goo}"
    [ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
    COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
    GOO_RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
    [ -r "$GOO_RUNTIME" ] || fail "runtime archive not found at $GOO_RUNTIME"
    GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
    export GOO_RUNTIME
}

# compile_prog FIXTURE OUT: the compile of the recipe. A failing compile stopped make.
compile_prog() {
    local src="$ROOT/examples/$1"
    [ -r "$src" ] || fail "fixture $src is not readable"
    "$COMPILER" -o "$2" "$src" >"$2.cerr" 2>&1
    local rc=$?
    if [ "$rc" -ne 0 ]; then cat "$2.cerr"; fail "compile rc=$rc"; fi
}

run_deadlock_goroutine() {
    echo "=== deadlock-goroutine-probe: blocked goroutine abandoned at main exit (exit 0, Go parity) ==="
    compile_prog deadlock_goroutine_probe.goo "$W/prog"
    local t0=$SECONDS
    # -k: a program that ignores TERM must not run until the Bazel limit.
    timeout -k "${ENV_PROBES_KILL_AFTER:-5}" "$LIMIT" "$W/prog" >"$W/prog.out" 2>"$W/prog.err"
    local rc=$?
    # 137 after the limit is the KILL that `timeout -k` sent to a program that ignored TERM.
    if [ "$rc" -eq 124 ] || { [ "$rc" -eq 137 ] && [ $((SECONDS - t0)) -ge "$LIMIT" ]; }; then
        cat "$W/prog.err"; fail "hang -- main-exit abandonment broken"
    fi
    if [ "$rc" -ne 0 ]; then cat "$W/prog.err"; fail "exit $rc, expected 0"; fi
    if [ -s "$W/prog.out" ]; then cat "$W/prog.out"; fail "abandoned goroutine produced output"; fi
    echo "deadlock-goroutine-probe: PASS"
}

run_cwd_link() {
    echo "=== cwd-link-probe: compile+run from a non-repo-root cwd ==="
    local src="$ROOT/examples/cwd_link_probe.goo"
    [ -r "$src" ] || fail "fixture $src is not readable"
    mkdir -p "$W/bin" "$W/lib" "$W/cwd" || fail "cannot make the scratch layout"
    cp "$COMPILER" "$W/bin/goo" || fail "cannot copy the compiler"
    cp "$GOO_RUNTIME" "$W/lib/libgoo_runtime.a" || fail "cannot copy the archive"
    # The cwd must hold nothing the compiler could find by looking in it.
    [ -z "$(ls -A "$W/cwd")" ] || fail "the scratch cwd is not empty"
    # GOO_RUNTIME="" and GOOROOT unset: only the lookup beside the binary is left.
    ( cd "$W/cwd" && env -u GOOROOT GOO_RUNTIME="" "$W/bin/goo" "$src" -o "$W/out" 2>"$W/err" )
    local rc=$?
    if [ "$rc" -ne 0 ]; then cat "$W/err"; fail "compile/link rc=$rc"; fi
    "$W/out" >"$W/out.stdout"; rc=$?
    [ "$rc" -eq 0 ] || fail "program exited $rc"
    local out; out="$(cat "$W/out.stdout")"
    [ "$out" = "7" ] || fail "got '$out' want 7"
    echo "cwd-link-probe: PASS"
}

run_readline() {
    echo "=== readline-probe: os.ReadLine reads stdin lines until EOF ==="
    local want="$ROOT/examples/os_readline_probe.probe_expected.txt"
    [ -r "$want" ] || fail "expected file $want is not readable"
    compile_prog os_readline_probe.goo "$W/prog"
    printf 'alpha\nbeta\ngamma\n' > "$W/stdin" || fail "cannot write the stdin file"
    # A file redirection and not a pipe: $? is the program's own status.
    "$W/prog" < "$W/stdin" > "$W/actual" 2>"$W/prog.err"; local rc=$?
    if [ "$rc" -ne 0 ]; then cat "$W/prog.err"; fail "exit $rc"; fi
    if ! diff -u "$want" "$W/actual"; then fail "see diff above"; fi
    echo "readline-probe: PASS"
}

run_runbook() {
    echo "=== stencil-race-runbook-probe: $DOC exists + load-bearing sections present ==="
    [ -f "$DOC" ] || fail "docs/lanes-race-runbook.md missing"
    local bad=0 heading
    for heading in "## Why there is no automated race gate" \
                   "## What the compile-time proofs guarantee (and do not)" \
                   "## Manual runbook: re-checking with future tooling" \
                   "## When to revisit"; do
        if ! grep -qF -- "$heading" "$DOC"; then
            echo "$GATE: FAIL (missing section heading: $heading)"; bad=1
        fi
    done
    [ "$bad" -eq 0 ] || exit 1
    echo "stencil-race-runbook-probe: PASS"
}

if [ "$SELF_TEST" -eq 1 ]; then
    need_compiler
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    # stub BODY: a compiler that runs BODY. $out holds the -o path, $src the
    # source path. The stub writes a program at $out.
    stub() {
        { echo '#!/usr/bin/env bash'
          echo 'out=; src=; while [ $# -gt 0 ]; do case "$1" in -o) out="$2"; shift 2 ;; *) src="$1"; shift ;; esac; done'
          printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    prog() { printf '#!/bin/sh\n%s\n' "$1"; }   # the text of a stub program
    # run GATE [PATH]: the script under test, with the stub as its compiler.
    run() { ENV_PROBES_TIMEOUT=1 ENV_PROBES_KILL_AFTER=1 COMPILER="$SW/goo" "$0" "$@" >"$SW/out.log" 2>&1; }
    green() {  # green WHAT GATE [PATH]
        what="$1"; shift
        if run "$@"; then echo "    ok: $what is GREEN"
        else echo "$GATE: FAIL ($what already red -- the harness is broken, not the tree)"
             sed 's/^/        /' "$SW/out.log"; exit 1; fi
    }
    red() {  # red WHAT WANT GATE [PATH]: WANT must be in the output
        what="$1"; want="$2"; shift 2
        if run "$@"; then echo "$GATE: FAIL (stayed green after: $what)"
            sed 's/^/        /' "$SW/out.log"; exit 1
        elif ! grep -qF -- "$want" "$SW/out.log"; then
            echo "$GATE: FAIL (turned red after '$what' but not with '$want')"
            sed 's/^/        /' "$SW/out.log"; exit 1
        else echo "    ok: '$what' turns it red ('$want')"; fi
    }
    put() {  # put BODY: a stub that writes the program BODY at $out
        stub "printf '%s\n' '$(prog "$1" | sed "s/'/'\\\\''/g")' > \"\$out\"; chmod +x \"\$out\""
    }

    G=deadlock-goroutine-probe; GATE=$G
    put 'exit 0';                                  green "$G control (exit 0, no output)" $G
    stub 'exit 1';                                 red 'a compiler that always fails' 'compile rc=1' $G
    put 'exit 2';                                  red 'a program that exits 2' 'exit 2, expected 0' $G
    put 'echo x';                                  red 'a program that prints x' 'abandoned goroutine produced output' $G
    # One newline byte: `[ -s ]` sees it, and a $(...) compare would not.
    put 'echo';                                    red 'a program that prints one newline' 'abandoned goroutine produced output' $G
    put 'exec sleep 30';                           red 'a program that hangs' 'hang' $G
    # A program that ignores TERM is stopped by the KILL of -k, then judged a hang.
    put 'trap "" TERM; while :; do sleep 1; done'; red 'a program that ignores TERM' 'hang' $G

    G=cwd-link-probe; GATE=$G
    # The control checks the conditions the gate states, so a green run proves
    # that the script made them: an empty cwd outside the repo, GOO_RUNTIME set
    # to the empty string, GOOROOT unset, and lib/ beside bin/.
    CHECKS='[ "${GOO_RUNTIME+set}" = set ] && [ -z "$GOO_RUNTIME" ] || exit 11
[ -z "${GOOROOT+set}" ] || exit 12
[ -z "$(ls -A .)" ] || exit 13
case "$PWD" in "'"$ROOT"'"|"'"$ROOT"'"/*) exit 14 ;; esac
[ -r "$(dirname "$0")/../lib/libgoo_runtime.a" ] || exit 15'
    STUB_OK="$CHECKS"'
printf "#!/bin/sh\necho 7\n" > "$out"; chmod +x "$out"'
    stub "$STUB_OK";                               green 'control (every condition holds, program prints 7)' $G
    stub "$CHECKS"'
exit 1';                                           red 'a compiler that always fails' 'compile/link rc=1' $G
    stub "$CHECKS"'
printf "#!/bin/sh\necho 8\n" > "$out"; chmod +x "$out"'; red 'a program that prints 8' "got '8' want 7" $G
    stub "$CHECKS"'
printf "#!/bin/sh\necho 7\nexit 3\n" > "$out"; chmod +x "$out"'; red 'a program that prints 7 and exits 3' 'program exited 3' $G
    stub "$CHECKS"'
printf "#!/bin/sh\necho 77\n" > "$out"; chmod +x "$out"'; red 'a program that prints 77' "got '77' want 7" $G
    # With GOOROOT set in the env of the test, the script must still unset it.
    stub "$STUB_OK"
    GOOROOT=/nonexistent green 'control with GOOROOT set in the test env' $G

    G=readline-probe; GATE=$G
    GOODP='n=0; while IFS= read -r l; do echo "line: $l"; n=$((n+1)); done; echo $n'
    put "$GOODP";                                 green 'control (a cat-like program)' $G
    stub 'exit 1';                                 red 'a compiler that always fails' 'compile rc=1' $G
    put "$GOODP"'
exit 3';                                           red 'a program that exits 3 after the right output' 'exit 3' $G
    put 'cat >/dev/null; echo "line: alpha"; echo 1'; red 'a program with the wrong output' 'see diff above' $G
    put 'echo 3';                                  red 'a program that ignores stdin' 'see diff above' $G
    # The last newline is part of the expected file: dropping it must be seen.
    put "{ $GOODP"'; } | head -c -1';              red 'a program that drops the final newline' 'see diff above' $G
    put 'true';                                    red 'a program that prints nothing' 'see diff above' $G

    G=stencil-race-runbook-probe; GATE=$G
    REAL_DOC="$ROOT/docs/lanes-race-runbook.md"
    [ -f "$REAL_DOC" ] || fail "no $REAL_DOC for the self-test"
    cp "$REAL_DOC" "$SW/doc.md"
    green 'control (a copy of the real doc)' $G "$SW/doc.md"
    red 'a missing file' 'missing' $G "$SW/nonexistent.md"
    mkdir "$SW/adir"
    red 'a directory in place of the file' 'missing' $G "$SW/adir"
    : > "$SW/empty.md"
    red 'an empty doc' 'missing section heading' $G "$SW/empty.md"
    for h in "## Why there is no automated race gate" \
             "## What the compile-time proofs guarantee (and do not)" \
             "## Manual runbook: re-checking with future tooling" \
             "## When to revisit"; do
        grep -vF -- "$h" "$REAL_DOC" > "$SW/doc.md"
        red "a doc without '$h'" "missing section heading: $h" $G "$SW/doc.md"
    done
    # Two headings missing: both are reported, as the recipe's loop did.
    grep -vF -e "## When to revisit" -e "## Why there is no automated race gate" "$REAL_DOC" > "$SW/doc.md"
    red 'a doc without two headings' 'missing section heading: ## When to revisit' $G "$SW/doc.md"
    grep -qF 'missing section heading: ## Why there is no automated race gate' "$SW/out.log" \
        || { echo "$G --self-test: FAIL (the first missing heading was not reported)"; exit 1; }
    sed 's/^## When to revisit/## when to revisit/' "$REAL_DOC" > "$SW/doc.md"
    red 'a heading in the wrong case' 'missing section heading: ## When to revisit' $G "$SW/doc.md"
    echo "env-probes --self-test: PASS"
    exit 0
fi

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/envp.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
case "$GATE" in
    deadlock-goroutine-probe) need_compiler; run_deadlock_goroutine ;;
    cwd-link-probe)           need_compiler; run_cwd_link ;;
    readline-probe)           need_compiler; run_readline ;;
    stencil-race-runbook-probe) run_runbook ;;
esac
