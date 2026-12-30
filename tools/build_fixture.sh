#!/usr/bin/env bash
# The build action of goo_fixture_build (tools/goo_fixture.bzl): compile and
# link ONE fixture, and record what happened as three files.
#
#   build_fixture.sh --compiler GOO --archive LIB --src FIXTURE.goo
#                    --bin OUT --stderr OUT --exit OUT
#                    [--timeout SECONDS] [--gooflags 'FLAGS'] [--asan-clang CLANG]
#
# A compile that fails is a VALID result, not a failed action: a reject fixture
# must fail to compile. So the action exits 0 whatever the compiler said, and
# writes the compiler's exit status to --exit and its stderr to --stderr. The
# run test reads them and decides.
#
# Bazel requires every declared output to exist, so --bin is an EMPTY file when
# the compile fails and no binary was written. A compiler that wrote a binary
# and then failed leaves that binary in place: a reject test must be able to
# see "emitted a binary despite the error". The second line of --exit,
# "binary-written", says that the compiler wrote the file (even an empty one).
#
# A timeout is different. It is not a verdict about the fixture, it is a
# compiler hang or a load spike, and a cached "timeout" result would stay red
# until an input changed. So the ACTION fails (Bazel does not cache a failed
# action), and the message names the fixture and the limit (ruling R16).
#
# --asan-clang (only --config=asan gives it) makes the binary again, with the
# checks of AddressSanitizer in the code that the compiler emits. A sanitized
# runtime archive says nothing about that code, and a wrong release of ARC shows
# there. A failure of this step is a failed action, and not a verdict.
#
# Exit: 0 a result was recorded, 1 timeout or no checked binary, 2 harness misuse.
set -uo pipefail

COMPILER=""; ARCHIVE=""; SRC=""; BIN=""; ERR=""; EXIT_FILE=""
TIMEOUT=120; GOOFLAGS=""; ASAN_CLANG=""

while [ $# -gt 0 ]; do
    case "$1" in
        --compiler) COMPILER="$2"; shift 2 ;;
        --archive)  ARCHIVE="$2"; shift 2 ;;
        --src)      SRC="$2"; shift 2 ;;
        --bin)      BIN="$2"; shift 2 ;;
        --stderr)   ERR="$2"; shift 2 ;;
        --exit)     EXIT_FILE="$2"; shift 2 ;;
        --timeout)  TIMEOUT="$2"; shift 2 ;;
        --gooflags) GOOFLAGS="$2"; shift 2 ;;
        --asan-clang) ASAN_CLANG="$2"; shift 2 ;;
        *) echo "build_fixture: unknown argument '$1'" >&2; exit 2 ;;
    esac
done

for req in COMPILER ARCHIVE SRC BIN ERR EXIT_FILE; do
    if [ -z "${!req}" ]; then echo "build_fixture: --${req,,} is required" >&2; exit 2; fi
done
[ -x "$COMPILER" ] || { echo "build_fixture: compiler '$COMPILER' is not executable" >&2; exit 2; }
[ -r "$ARCHIVE" ]  || { echo "build_fixture: archive '$ARCHIVE' is not readable" >&2; exit 2; }
[ -r "$SRC" ]      || { echo "build_fixture: source '$SRC' is not readable" >&2; exit 2; }
case "$TIMEOUT" in ''|*[!0-9]*) echo "build_fixture: malformed --timeout '$TIMEOUT'" >&2; exit 2 ;; esac

[ -z "$ASAN_CLANG" ] || [ -x "$ASAN_CLANG" ] || { echo "build_fixture: clang '$ASAN_CLANG' is not executable" >&2; exit 2; }

export GOO_RUNTIME="$ARCHIVE"

# The compiler has no option for these checks. So the IR text gets the attribute
# that the pass of clang looks for, and clang makes the binary from that text.
# use-after-return=never: tools/san/goo_san.bzl has the reason (goroutines).
link_checked_binary() {
    # Not mktemp: ASan writes the name of the input file into the binary.
    local emitted="$BIN.emitted.ll" checked="$BIN.checked.ll" log="$BIN.checked.log" flag
    for flag in $GOOFLAGS; do
        case "$flag" in
            -O[0-3]) ;;
            *) echo "the link of clang does not know the flag '$flag'" >&2; return 1 ;;
        esac
    done
    # shellcheck disable=SC2086  # GOOFLAGS is a word list on purpose
    if ! timeout -k 5 "$TIMEOUT" "$COMPILER" "$SRC" --emit-llvm -o "$emitted" $GOOFLAGS >"$log" 2>&1; then
        cat "$log" >&2
        return 1
    fi
    sed 's/^\(define .*\) {$/\1 sanitize_address {/' "$emitted" >"$checked" || return 1
    if [ "$(grep -c '^define ' "$emitted")" -ne "$(grep -c '^define .* sanitize_address {$' "$checked")" ]; then
        echo "a function definition did not get the attribute sanitize_address" >&2
        return 1
    fi
    timeout -k 5 "$TIMEOUT" "$ASAN_CLANG" -fsanitize=address -fsanitize-address-use-after-return=never -Wno-override-module \
        -no-pie -o "$BIN" "$checked" "$ARCHIVE" -lm -lpthread >&2 || return 1
    rm "$emitted" "$checked" "$log"
}

# shellcheck disable=SC2086  # GOOFLAGS is a word list on purpose
timeout -k 5 "$TIMEOUT" "$COMPILER" "$SRC" -o "$BIN" $GOOFLAGS >/dev/null 2>"$ERR"
rc=$?

# 124 is the timeout. 137 is the -k kill after the grace period, but it is also
# what the kernel gives to a process that it kills for memory. The message
# gives the exit status, so a reader can tell which case it was.
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "build_fixture: FAIL $SRC: the compile (exit status $rc) did not finish within ${TIMEOUT}s or was killed" >&2
    exit 1
fi

# A compile that exits 0 and writes no binary stays as it is: the run test reports it.
if [ -n "$ASAN_CLANG" ] && [ "$rc" -eq 0 ] && [ -s "$BIN" ] && ! link_checked_binary; then
    echo "build_fixture: FAIL $SRC: no binary with checks in the emitted code" >&2
    exit 1
fi

# Bazel deletes the outputs before the action, so a file at --bin now was
# written by the compiler. Record that, because the empty file made below
# for a missing binary looks the same as an empty binary the compiler wrote.
# Make's reject recipe tested "-e", and the run test needs the same fact.
if [ -e "$BIN" ]; then
    printf '%s\nbinary-written\n' "$rc" > "$EXIT_FILE"
else
    : > "$BIN"
    printf '%s\n' "$rc" > "$EXIT_FILE"
fi
exit 0
