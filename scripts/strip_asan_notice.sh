#!/usr/bin/env bash
# Sourced by the gates that compare the stderr of a Goo program. Run alone, it
# takes only --self-test.
#
# Under --config=asan the runtime inside a compiled Goo program has ASan code
# (docs/SANITIZERS.md). ASan writes a notice to stderr at the first goroutine
# switch of a process, and a second one when a function that does not return,
# such as goo_panic, runs on a goroutine stack. Neither is an error report, and
# ASan has no option that turns them off. A gate that compares stderr removes
# them with this function and compares the rest.
#
# It deletes these exact texts only. An error report starts with
# "==PID==ERROR: AddressSanitizer", so it stays and turns the gate red. With no
# ASan in the program the function changes nothing.

# strip_asan_notice FILE — edits FILE in place. Text of the program before a
# notice on the same line stays: the program can write a line with no newline.
# A line that held only a notice goes, also behind the "rankN stderr: " that
# scripts/far-probe.sh puts before each line.
strip_asan_notice() {
    sed -i -E \
        -e "s/==[0-9]+==WARNING: ASan doesn't fully support makecontext\/swapcontext functions and may produce false positives in some cases!\$//;t cut" \
        -e 's/==[0-9]+==WARNING: ASan is ignoring requested __asan_handle_no_return: .*$//;t cut' \
        -e '/^False positive error reports may follow$/d' \
        -e '/^For details see https:\/\/github\.com\/google\/sanitizers\/issues\/189$/d' \
        -e b -e ':cut' -e '/^( *rank[0-9]+ stderr: )?$/d' \
        "$1"
}

# When a gate sources this file, $1 is the gate's own argument, so compare $0.
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
    SELF="strip_asan_notice --self-test"
    [ "${1:-}" = "--self-test" ] || { echo "usage: $0 --self-test"; exit 2; }
    W="$(mktemp -d)" || exit 2
    trap 'rm -rf "$W"' EXIT
    rc=0
    row() {  # $1 = name; $W/in is the input, $W/want the expected result
        strip_asan_notice "$W/in"
        if cmp -s "$W/want" "$W/in"; then echo "    ok: $1"
        else echo "  FAIL: $1"; diff "$W/want" "$W/in"; rc=1; fi
    }

    cat >"$W/in" <<'EOT'
==46==WARNING: ASan doesn't fully support makecontext/swapcontext functions and may produce false positives in some cases!
          rank0 stderr: ==648==WARNING: ASan doesn't fully support makecontext/swapcontext functions and may produce false positives in some cases!
==46==WARNING: ASan is ignoring requested __asan_handle_no_return: stack type: default top: 0x7b36867fbb00; bottom 0x7b3674dfe000; size: 0x0000119fdb00 (295688960)
False positive error reports may follow
For details see https://github.com/google/sanitizers/issues/189
panic: x
EOT
    echo "panic: x" >"$W/want"
    row "the notices go, and the program's own line stays"

    printf "bad==46==WARNING: ASan doesn't fully support makecontext/swapcontext functions and may produce false positives in some cases!\n" >"$W/in"
    echo "bad" >"$W/want"
    row "text of the program before a notice stays"

    cat >"$W/in" <<'EOT'
==7==ERROR: AddressSanitizer: heap-buffer-overflow on address 0x1 at pc 0x2 bp 0x3 sp 0x4
    #0 0x1 in goo_utf8_decode src/runtime/runtime.c:371:42
    #1 0x2 in swapcontext
==7==WARNING: AddressSanitizer failed to allocate 0x10 bytes
SUMMARY: AddressSanitizer: heap-buffer-overflow src/runtime/runtime.c:371:42 in goo_utf8_decode
EOT
    cp "$W/in" "$W/want"
    row "an error report and any other warning stay"

    printf 'no newline at the end' >"$W/in"; cp "$W/in" "$W/want"
    row "a file with no notice keeps every byte"

    if [ "$rc" -eq 0 ]; then echo "$SELF: PASS"; else echo "$SELF: FAIL (see above)"; fi
    exit "$rc"
fi
