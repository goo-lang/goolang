#!/usr/bin/env bash
# goo0-lexer-probe: the stage-1 lexer of Goo-0 self-hosting (ADR 0008),
# written in Goo-0 in stage1/, compiled by the C compiler. Four checks:
#
#  1. THE SUBSET. tools/goo0_subset.py accepts every stage1/*.goo, so stage 1
#     is written in the language it compiles.
#  2. THE CORPUS IS COMPLETE. Every stage1/*.goo is listed in
#     tests/goo0/token_corpus.txt, and every golden in tests/goo0/tokens/ has a
#     listed source, so no stage-1 file escapes the lexer gate and no golden
#     outlives its source.
#  3. THE TOKENS. `stage1 tokens FILE`, for each listed file, prints exactly
#     its golden. The goldens are go/scanner's output (tools/goo0_tokens.go),
#     and the Make gate goo0-tokens-fresh keeps them equal to it: Go is not an
#     input of a Bazel test (tools/parity-allowlist.txt), so the comparison
#     with go/scanner itself cannot run here.
#  4. THE REFUSALS. Every tests/goo0/lex_reject/*.goo makes stage 1 exit 1
#     with the message its first line names (`// goo0-lex-reject: MESSAGE`).
#
# --self-test proves checks 3 and 4 can go red: with a fake stage 1 over a
# canned corpus, a correct case passes (the control), and a changed token, a
# missing golden, a failing stage 1, an empty corpus, a wrong message, an
# accepted reject and an empty reject list each fail.
#
# Environment: COMPILER and GOO_RUNTIME (goo_script_probe).

set -u

PROBE="goo0-lexer-probe"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

CHECK="tools/goo0_subset.py"
CORPUS="tests/goo0/token_corpus.txt"
TOKENS="tests/goo0/tokens"
REJECTS="tests/goo0/lex_reject"
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo0lex.XXXXXX")"
trap 'rm -rf "$W"' EXIT

# golden_of TOKENS FILE: the golden of a corpus file, its path with / as __.
golden_of() { printf '%s/%s.tokens' "$1" "$(printf '%s' "$2" | sed 's#/#__#g')"; }

# corpus_files CORPUS: the listed paths, without comments or blank lines.
corpus_files() { grep -v -e '^#' -e '^[[:space:]]*$' "$1"; }

# check_streams BIN CORPUS TOKENS MIN: BIN's token dump of each listed file
# equals its golden, and at least MIN files are compared.
check_streams() {
    local bin="$1" corpus="$2" tokens="$3" min="$4" n=0 f g
    while IFS= read -r f; do
        g="$(golden_of "$tokens" "$f")"
        [ -f "$f" ] || { echo "    listed file $f does not exist"; return 1; }
        [ -f "$g" ] || { echo "    $f has no golden $g"; return 1; }
        if ! "$bin" tokens "$f" > "$W/out" 2> "$W/err"; then
            cat "$W/err"; echo "    stage 1 refused $f"; return 1
        fi
        if ! cmp -s "$W/out" "$g"; then
            diff "$g" "$W/out" | head -8
            echo "    $f: stage 1's tokens differ from go/scanner's ($g)"; return 1
        fi
        n=$((n + 1))
    done < <(corpus_files "$corpus")
    # An empty list would make the loop prove nothing.
    [ "$n" -ge "$min" ] || { echo "    only $n files compared; expected at least $min"; return 1; }
    echo "    ok: $n files, each token stream equal to go/scanner's"
}

# check_rejects BIN DIR MIN: every DIR/*.goo makes BIN exit 1 with the message
# its first line names, and at least MIN of them run.
check_rejects() {
    local bin="$1" dir="$2" min="$3" n=0 f want rc
    for f in "$dir"/*.goo; do
        [ -f "$f" ] || continue
        want="$(sed -n '1s#^// goo0-lex-reject: ##p' "$f")"
        [ -n "$want" ] || { echo "    $f has no '// goo0-lex-reject: MESSAGE' first line"; return 1; }
        "$bin" tokens "$f" > /dev/null 2> "$W/err"
        rc=$?
        [ "$rc" -eq 1 ] || { cat "$W/err"; echo "    $f: stage 1 exited $rc, not 1"; return 1; }
        grep -qF ": error: $want" "$W/err" \
            || { cat "$W/err"; echo "    $f was refused, but not with '$want'"; return 1; }
        n=$((n + 1))
    done
    [ "$n" -ge "$min" ] || { echo "    only $n reject fixtures ran; expected at least $min"; return 1; }
    echo "    ok: $n reject fixtures, each refused with its named message"
}

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    T="$W/self"
    mkdir -p "$T/tok" "$T/rej"
    # A fake stage 1: prints $T/out.txt and $T/err.txt, exits with $T/rc.
    printf '#!/usr/bin/env bash\ncat "%s/out.txt"\ncat "%s/err.txt" >&2\nexit "$(cat "%s/rc")"\n' "$T" "$T" "$T" > "$T/fake"
    chmod +x "$T/fake"
    fake() { printf '%s' "$1" > "$T/out.txt"; printf '%s' "$2" > "$T/err.txt"; printf '%s' "$3" > "$T/rc"; }
    printf 'package main\n' > "$T/a.goo"
    printf '%s\n' "$T/a.goo" > "$T/corpus.txt"
    good=$'1:1\tpackage\tpackage\n1:9\tIDENT\tmain\n1:13\t;\t\\n\n2:1\tEOF\t\n'
    printf '%s' "$good" > "$(golden_of "$T/tok" "$T/a.goo")"

    # The controls: without them a broken harness could pass every red case
    # below by failing everything.
    fake "$good" "" 0
    check_streams "$T/fake" "$T/corpus.txt" "$T/tok" 1 > /dev/null \
        || { echo "$SELF: FAIL (stream control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a token stream equal to its golden passes"

    fake "${good/IDENT/INT}" "" 0
    if check_streams "$T/fake" "$T/corpus.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a changed token kind passed)"; exit 1; fi
    echo "    ok: one changed token kind fails"
    fake "${good/1:13/1:14}" "" 0
    if check_streams "$T/fake" "$T/corpus.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a moved inserted semicolon passed)"; exit 1; fi
    echo "    ok: an inserted semicolon one column off fails"
    fake "$good" "boom" 1
    if check_streams "$T/fake" "$T/corpus.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a stage 1 that exits 1 passed)"; exit 1; fi
    echo "    ok: a stage 1 that refuses a corpus file fails"
    fake "$good" "" 0
    printf '%s\n' "$T/b.goo" > "$T/corpus_nogolden.txt"
    printf 'package main\n' > "$T/b.goo"
    if check_streams "$T/fake" "$T/corpus_nogolden.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (a file with no golden passed)"; exit 1; fi
    echo "    ok: a listed file with no golden fails"
    printf '# nothing\n' > "$T/corpus_empty.txt"
    if check_streams "$T/fake" "$T/corpus_empty.txt" "$T/tok" 1 > /dev/null; then
        echo "$SELF: FAIL (an empty corpus passed)"; exit 1; fi
    echo "    ok: an empty corpus fails"

    printf '// goo0-lex-reject: raw strings are not in Goo-0\npackage main\n' > "$T/rej/raw.goo"
    fake "" "x.goo:1:1: error: raw strings are not in Goo-0" 1
    check_rejects "$T/fake" "$T/rej" 1 > /dev/null \
        || { echo "$SELF: FAIL (reject control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a fixture refused with its named message passes"
    fake "" "x.goo:1:1: error: unexpected character" 1
    if check_rejects "$T/fake" "$T/rej" 1 > /dev/null; then
        echo "$SELF: FAIL (a fixture refused with another message passed)"; exit 1; fi
    echo "    ok: a fixture refused with another message fails"
    fake "" "" 0
    if check_rejects "$T/fake" "$T/rej" 1 > /dev/null; then
        echo "$SELF: FAIL (a fixture stage 1 accepts passed)"; exit 1; fi
    echo "    ok: a fixture stage 1 accepts fails"
    mkdir -p "$T/rej_empty"
    if check_rejects "$T/fake" "$T/rej_empty" 1 > /dev/null; then
        echo "$SELF: FAIL (an empty reject list passed)"; exit 1; fi
    echo "    ok: an empty reject list fails"
    echo "$SELF: PASS"
    exit 0
fi

: "${COMPILER:?COMPILER is not set}"
: "${GOO_RUNTIME:?GOO_RUNTIME is not set}"
for f in "$CHECK" "$CORPUS"; do
    [ -f "$f" ] || fail "missing $f"
done

echo "  1. the subset"
out="$(python3 -I "$CHECK" --compiler "$COMPILER" stage1/*.goo 2>&1)" \
    || { printf '%s\n' "$out"; fail "stage 1 is not written in Goo-0"; }
echo "    ok: $out"

echo "  2. the corpus is complete"
for f in stage1/*.goo; do
    corpus_files "$CORPUS" | grep -qxF "$f" || fail "$f is not listed in $CORPUS"
done
for g in "$TOKENS"/*.tokens; do
    [ -f "$g" ] || fail "no goldens in $TOKENS"
    found=0
    while IFS= read -r f; do
        [ "$(golden_of "$TOKENS" "$f")" = "$g" ] && found=1
    done < <(corpus_files "$CORPUS")
    [ "$found" -eq 1 ] || fail "$g has no source listed in $CORPUS"
done
echo "    ok: every stage1/*.goo is listed, and every golden has a listed source"

echo "  3. the tokens"
"$COMPILER" -o "$W/stage1" stage1 > "$W/build.log" 2>&1 \
    || { cat "$W/build.log"; fail "the C compiler did not build stage1/"; }
check_streams "$W/stage1" "$CORPUS" "$TOKENS" 13 || fail "a token stream"

echo "  4. the refusals"
check_rejects "$W/stage1" "$REJECTS" 15 || fail "a lexer reject fixture"

echo "$PROBE: PASS"
