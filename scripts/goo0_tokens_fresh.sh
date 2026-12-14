#!/usr/bin/env bash
# goo0-tokens-fresh: the Goo-0 lexer's goldens are go/scanner's output.
#
# //tests/probes:goo0_lexer_probe requires stage 1's token dump of each file in
# tests/goo0/token_corpus.txt to equal its golden in tests/goo0/tokens/. That
# proves stage 1 agrees with go/scanner only while each golden IS go/scanner's
# output, and a golden regenerated from stage 1 itself would make the probe
# pass while proving nothing. This gate regenerates every golden with
# tools/goo0_tokens.go and requires the committed one to be byte-equal.
#
# It is a Make gate because it needs Go, and Go is not an input of a Bazel test
# (tools/parity-allowlist.txt). A missing `go` FAILS it, with or without
# GOO_PROBE_NO_SKIP: a skip here would leave the goldens unchecked.
#
# To regenerate after a corpus file changes:
#   bash scripts/goo0_tokens_fresh.sh --regenerate
#
# --self-test proves it can go red: a fresh golden passes (the control), and a
# stale golden, a missing golden and an empty corpus each fail.

set -u

PROBE="goo0-tokens-fresh"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || fail "cannot enter $ROOT"
CORPUS="tests/goo0/token_corpus.txt"
TOKENS="tests/goo0/tokens"

command -v go > /dev/null 2>&1 || fail "no go on PATH; the goldens cannot be checked without go/scanner"
W="$(mktemp -d "${TMPDIR:-/tmp}/goo0fresh.XXXXXX")"
trap 'rm -rf "$W"' EXIT
go build -o "$W/ref" tools/goo0_tokens.go > "$W/build.log" 2>&1 \
    || { cat "$W/build.log"; fail "tools/goo0_tokens.go did not build"; }

golden_of() { printf '%s/%s.tokens' "$1" "$(printf '%s' "$2" | sed 's#/#__#g')"; }
corpus_files() { grep -v -e '^#' -e '^[[:space:]]*$' "$1"; }

# check_fresh CORPUS TOKENS MIN: each listed file's golden equals go/scanner's
# dump of it, and at least MIN files are compared.
check_fresh() {
    local corpus="$1" tokens="$2" min="$3" n=0 f g
    while IFS= read -r f; do
        g="$(golden_of "$tokens" "$f")"
        [ -f "$g" ] || { echo "    $f has no golden $g"; return 1; }
        "$W/ref" "$f" > "$W/want" 2> "$W/err" || { cat "$W/err"; echo "    go/scanner refused $f"; return 1; }
        if ! cmp -s "$W/want" "$g"; then
            diff "$W/want" "$g" | head -8
            echo "    $g is not go/scanner's output for $f; regenerate it with --regenerate"; return 1
        fi
        n=$((n + 1))
    done < <(corpus_files "$corpus")
    [ "$n" -ge "$min" ] || { echo "    only $n goldens compared; expected at least $min"; return 1; }
    echo "    ok: $n goldens, each equal to go/scanner's output"
}

if [ "${1:-}" = "--regenerate" ]; then
    corpus_files "$CORPUS" | while IFS= read -r f; do
        "$W/ref" "$f" > "$(golden_of "$TOKENS" "$f")" || fail "go/scanner refused $f"
    done
    echo "$PROBE: regenerated the goldens of $CORPUS"
    exit 0
fi

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    T="$W/self"
    mkdir -p "$T/tok"
    printf 'package main\n\nfunc f() int {\n\treturn 1\n}\n' > "$T/a.goo"
    printf '%s\n' "$T/a.goo" > "$T/corpus.txt"
    "$W/ref" "$T/a.goo" > "$(golden_of "$T/tok" "$T/a.goo")" || fail "go/scanner refused the canned file"
    # The control: without it a broken harness passes every red case below.
    check_fresh "$T/corpus.txt" "$T/tok" 1 > /dev/null \
        || { echo "$SELF: FAIL (control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a golden equal to go/scanner's output passes"
    sed 's/IDENT/INT/' "$(golden_of "$T/tok" "$T/a.goo")" > "$T/stale"
    cp "$T/stale" "$(golden_of "$T/tok" "$T/a.goo")"
    if check_fresh "$T/corpus.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a stale golden passed)"; exit 1; fi
    echo "    ok: a stale golden fails"
    rm -f "$(golden_of "$T/tok" "$T/a.goo")"
    if check_fresh "$T/corpus.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a missing golden passed)"; exit 1; fi
    echo "    ok: a missing golden fails"
    printf '# nothing\n' > "$T/empty.txt"
    if check_fresh "$T/empty.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (an empty corpus passed)"; exit 1; fi
    echo "    ok: an empty corpus fails"
    echo "$SELF: PASS"
    exit 0
fi

[ -f "$CORPUS" ] || fail "missing $CORPUS"
check_fresh "$CORPUS" "$TOKENS" 13 || fail "a stale golden"
echo "$PROBE: PASS"
