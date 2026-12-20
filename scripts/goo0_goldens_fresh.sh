#!/usr/bin/env bash
# goo0-goldens-fresh: the Goo-0 stage-1 goldens are Go's own output.
#
# //tests/probes:goo0_lexer_probe, goo0_parser_probe and goo0_checker_probe
# require stage 1's dumps to equal committed goldens: tests/goo0/tokens/
# (go/scanner, through tools/goo0_tokens.go), tests/goo0/ast/ (go/parser,
# through tools/goo0_ast.go) and tests/goo0/types/ (go/types, through
# tools/goo0_types.go). That proves stage 1 agrees with Go only while each golden
# IS Go's output, and a golden regenerated from stage 1 itself would make the
# probe pass while proving nothing. This gate regenerates every golden with
# Go and requires the committed one to be byte-equal.
#
# It also holds each reject fixture to the verdict Go gives it. go/parser must
# accept every tests/goo0/parse_reject/ fixture: each one is Go that Goo-0
# leaves out, so stage 1 must refuse it for that reason and never because it
# is not Go at all. A tests/goo0/type_reject/ fixture's second line says what
# go/types does with it (`// go/types: refuses`, a type error both refuse, or
# `// go/types: accepts`, Go that Goo-0 leaves out), and go/types must agree.
#
# It is a Make gate because it needs Go, and Go is not an input of a Bazel test
# (tools/parity-allowlist.txt). A missing `go` FAILS it, with or without
# GOO_PROBE_NO_SKIP: a skip here would leave the goldens unchecked.
#
# To regenerate after a corpus file changes:
#   bash scripts/goo0_goldens_fresh.sh --regenerate
#
# --self-test proves it can go red: a fresh golden passes (the control), and a
# stale golden, a missing golden, an empty corpus, a parse-reject fixture
# that is not Go and a type-reject fixture whose declared verdict is wrong
# each fail.

set -u

PROBE="goo0-goldens-fresh"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT" || fail "cannot enter $ROOT"
PARSE_REJECTS="tests/goo0/parse_reject"

command -v go > /dev/null 2>&1 || fail "no go on PATH; the goldens cannot be checked without Go"
W="$(mktemp -d "${TMPDIR:-/tmp}/goo0fresh.XXXXXX")"
trap 'rm -rf "$W"' EXIT
for ref in tokens ast types; do
    go build -o "$W/$ref" "tools/goo0_$ref.go" > "$W/build.log" 2>&1 \
        || { cat "$W/build.log"; fail "tools/goo0_$ref.go did not build"; }
done

# Each stage: its reference, corpus, golden directory and floor.
STAGES="tokens ast types"
corpus_of() { printf 'tests/goo0/%s_corpus.txt' "$(printf '%s' "$1" | sed 's/^tokens$/token/')"; }
goldens_of() { printf 'tests/goo0/%s' "$1"; }
min_of() { case "$1" in tokens) echo 15 ;; ast) echo 19 ;; types) echo 8 ;; esac; }

golden_of() { printf '%s/%s.%s' "$1" "$(printf '%s' "$3" | sed 's#/#__#g')" "$2"; }
corpus_files() { grep -v -e '^#' -e '^[[:space:]]*$' "$1"; }

# files_of ENTRY: a file, or a directory's *.goo files sorted the C way, as
# scripts/goo0_stage1_probe.sh passes them to stage 1.
files_of() {
    if [ -d "$1" ]; then
        (export LC_ALL=C; printf '%s\n' "$1"/*.goo | sort)
    else
        printf '%s\n' "$1"
    fi
}

# run_ref REF ENTRY: REF over the entry's files.
run_ref() {
    local args=()
    while IFS= read -r a; do args+=("$a"); done < <(files_of "$2")
    "$1" "${args[@]}"
}

# check_fresh REF EXT CORPUS GOLDENS MIN: each listed file's golden equals
# REF's dump of it, and at least MIN files are compared.
check_fresh() {
    local ref="$1" ext="$2" corpus="$3" goldens="$4" min="$5" n=0 f g
    while IFS= read -r f; do
        g="$(golden_of "$goldens" "$ext" "$f")"
        [ -f "$g" ] || { echo "    $f has no golden $g"; return 1; }
        run_ref "$ref" "$f" > "$W/want" 2> "$W/err" || { cat "$W/err"; echo "    Go refused $f"; return 1; }
        if ! cmp -s "$W/want" "$g"; then
            diff "$W/want" "$g" | head -8
            echo "    $g is not Go's output for $f; regenerate it with --regenerate"; return 1
        fi
        n=$((n + 1))
    done < <(corpus_files "$corpus")
    [ "$n" -ge "$min" ] || { echo "    only $n goldens compared; expected at least $min"; return 1; }
    echo "    ok: $n $ext goldens, each equal to Go's output"
}

# check_rejects_are_go DIR MIN: go/parser accepts every DIR/*.goo.
check_rejects_are_go() {
    local dir="$1" min="$2" n=0 f
    for f in "$dir"/*.goo; do
        [ -f "$f" ] || continue
        "$W/ast" -syntax "$f" 2> "$W/err" \
            || { cat "$W/err"; echo "    $f is not Go, so refusing it proves nothing about Goo-0"; return 1; }
        n=$((n + 1))
    done
    [ "$n" -ge "$min" ] || { echo "    only $n parse-reject fixtures checked; expected at least $min"; return 1; }
    echo "    ok: $n parse-reject fixtures, each one Go that go/parser accepts"
}

# check_type_rejects_verdict DIR MIN: go/types gives every DIR/*.goo the
# verdict its second line declares.
check_type_rejects_verdict() {
    local dir="$1" min="$2" n=0 f want rc
    for f in "$dir"/*.goo; do
        [ -f "$f" ] || continue
        want="$(sed -n '2s#^// go/types: ##p' "$f")"
        "$W/types" "$f" > /dev/null 2> "$W/err"
        rc=$?
        case "$want" in
            refuses) [ "$rc" -eq 1 ] || { echo "    $f: go/types accepts it, but its second line says refuses"; return 1; } ;;
            accepts) [ "$rc" -eq 0 ] || { cat "$W/err"; echo "    $f: go/types refuses it, but its second line says accepts"; return 1; } ;;
            *) echo "    $f has no '// go/types: refuses|accepts' second line"; return 1 ;;
        esac
        n=$((n + 1))
    done
    [ "$n" -ge "$min" ] || { echo "    only $n type-reject fixtures checked; expected at least $min"; return 1; }
    echo "    ok: $n type-reject fixtures, each given its declared verdict by go/types"
}

if [ "${1:-}" = "--regenerate" ]; then
    for s in $STAGES; do
        corpus_files "$(corpus_of "$s")" | while IFS= read -r f; do
            run_ref "$W/$s" "$f" > "$(golden_of "$(goldens_of "$s")" "$s" "$f")" || fail "Go refused $f"
        done
    done
    echo "$PROBE: regenerated the goldens"
    exit 0
fi

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    T="$W/self"
    mkdir -p "$T/gold" "$T/rej"
    printf 'package main\n\nfunc f() int {\n\treturn 1\n}\n' > "$T/a.goo"
    printf '%s\n' "$T/a.goo" > "$T/corpus.txt"
    fresh() { check_fresh "$W/$1" "$1" "$T/${2:-corpus.txt}" "$T/gold" 1 > /dev/null; }
    for s in $STAGES; do
        "$W/$s" "$T/a.goo" > "$(golden_of "$T/gold" "$s" "$T/a.goo")" || fail "Go refused the canned file"
        # The control: without it a broken harness passes every red case below.
        fresh "$s" || { echo "$SELF: FAIL ($s control already red -- the harness is broken)"; exit 1; }
        echo "    ok: control: a $s golden equal to Go's output passes"
    done
    sed 's/IDENT/INT/' "$(golden_of "$T/gold" tokens "$T/a.goo")" > "$T/stale"
    cp "$T/stale" "$(golden_of "$T/gold" tokens "$T/a.goo")"
    if fresh tokens; then echo "$SELF: FAIL (a stale token golden passed)"; exit 1; fi
    echo "    ok: a stale token golden fails"
    sed 's/ReturnStmt 4:2/ReturnStmt 4:3/' "$(golden_of "$T/gold" ast "$T/a.goo")" > "$T/stale"
    cmp -s "$T/stale" "$(golden_of "$T/gold" ast "$T/a.goo")" && fail "the stale tree is unchanged; the self-test is broken"
    cp "$T/stale" "$(golden_of "$T/gold" ast "$T/a.goo")"
    if fresh ast; then echo "$SELF: FAIL (a stale tree golden passed)"; exit 1; fi
    echo "    ok: a stale tree golden fails"
    rm -f "$(golden_of "$T/gold" ast "$T/a.goo")"
    if fresh ast; then echo "$SELF: FAIL (a missing golden passed)"; exit 1; fi
    echo "    ok: a missing golden fails"
    printf '# nothing\n' > "$T/empty.txt"
    if fresh tokens empty.txt; then echo "$SELF: FAIL (an empty corpus passed)"; exit 1; fi
    echo "    ok: an empty corpus fails"

    printf '// goo0-parse-reject: methods are not in Goo-0\npackage main\n\ntype T struct {\n}\n\nfunc (t *T) f() {\n}\n' > "$T/rej/method.goo"
    check_rejects_are_go "$T/rej" 1 > /dev/null \
        || { echo "$SELF: FAIL (reject control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a parse-reject fixture that is Go passes"
    printf '// goo0-parse-reject: methods are not in Goo-0\npackage main\n\nfunc (t *T f() {\n}\n' > "$T/rej/broken.goo"
    if check_rejects_are_go "$T/rej" 1 > /dev/null; then
        echo "$SELF: FAIL (a parse-reject fixture that is not Go passed)"; exit 1; fi
    echo "    ok: a parse-reject fixture that is not Go fails"

    mkdir -p "$T/trej"
    printf '// goo0-type-reject: undefined: y\n// go/types: refuses\npackage main\n\nfunc f() int {\n\treturn y\n}\n' > "$T/trej/undefined.goo"
    check_type_rejects_verdict "$T/trej" 1 > /dev/null \
        || { echo "$SELF: FAIL (type-reject control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a type-reject fixture go/types refuses as declared passes"
    sed 's#^// go/types: refuses#// go/types: accepts#' "$T/trej/undefined.goo" > "$T/trej/x" && mv "$T/trej/x" "$T/trej/undefined.goo"
    if check_type_rejects_verdict "$T/trej" 1 > /dev/null; then
        echo "$SELF: FAIL (a type-reject fixture with the wrong declared verdict passed)"; exit 1; fi
    echo "    ok: a type-reject fixture whose declared verdict go/types contradicts fails"
    echo "$SELF: PASS"
    exit 0
fi

for s in $STAGES; do
    [ -f "$(corpus_of "$s")" ] || fail "missing $(corpus_of "$s")"
    check_fresh "$W/$s" "$s" "$(corpus_of "$s")" "$(goldens_of "$s")" "$(min_of "$s")" || fail "a stale $s golden"
done
check_rejects_are_go "$PARSE_REJECTS" 13 || fail "a parse-reject fixture"
check_type_rejects_verdict "tests/goo0/type_reject" 17 || fail "a type-reject fixture"
echo "$PROBE: PASS"
