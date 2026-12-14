#!/usr/bin/env bash
# goo0-lexer-probe and goo0-parser-probe: the stage-1 compiler of Goo-0
# self-hosting (ADR 0008), written in Goo-0 in stage1/ and compiled by the C
# compiler, measured against Go's own front end one stage at a time.
#
#   --stage tokens   `stage1 tokens FILE` against go/scanner (the lexer gate)
#   --stage ast      `stage1 ast FILE` against go/parser (the parser gate)
#   --stage types    `stage1 types FILE...` against go/types (the checker gate)
#
# Four checks for the stage given:
#
#  1. THE SUBSET. tools/goo0_subset.py accepts every stage1/*.goo, so stage 1
#     is written in the language it compiles.
#  2. THE CORPUS IS COMPLETE. Every stage1/*.goo is listed in the stage's
#     corpus, itself or through its directory, and every golden has a listed
#     source, so no stage-1 file escapes the gate and no golden outlives its
#     source. An entry is a file, or a directory whose *.goo files, sorted,
#     are one package (the type checker checks stage1/ as one).
#  3. THE DUMPS. Stage 1's dump of each listed file is exactly its golden. The
#     goldens are Go's output (tools/goo0_tokens.go, tools/goo0_ast.go,
#     tools/goo0_types.go), and
#     the Make gate goo0-goldens-fresh keeps them equal to it: Go is not an
#     input of a Bazel test (tools/parity-allowlist.txt), so the comparison
#     with Go itself cannot run here.
#  4. THE REFUSALS. Every fixture in the stage's reject directory makes stage
#     1 exit 1 with the message its first line names
#     (`// goo0-lex-reject: MESSAGE`, `// goo0-parse-reject: MESSAGE`,
#     `// goo0-type-reject: MESSAGE`).
#
# --self-test proves checks 3 and 4 can go red: with a fake stage 1 over a
# canned corpus, a correct case passes (the control), and a changed token, a
# moved position, a missing golden, a failing stage 1, the wrong stage, a
# directory entry passed as anything but its sorted files, an empty corpus, a
# wrong message, an accepted reject and an empty reject list each fail.
#
# Environment: COMPILER and GOO_RUNTIME (goo_script_probe).

set -u

PROBE="goo0-stage1-probe"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

CHECK="tools/goo0_subset.py"
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo0s1.XXXXXX")"
trap 'rm -rf "$W"' EXIT

# stage_config STAGE: the corpus, goldens, rejects and floors of one stage. A
# floor is the least count a check must reach, so a corpus or a reject list
# that shrinks to nothing cannot pass by comparing nothing.
stage_config() {
    case "$1" in
        tokens)
            PROBE="goo0-lexer-probe"
            CORPUS="tests/goo0/token_corpus.txt"; GOLDENS="tests/goo0/tokens"; EXT="tokens"
            REJECTS="tests/goo0/lex_reject"; TAG="goo0-lex-reject"
            MIN_FILES=14; MIN_REJECTS=15; ORACLE="go/scanner" ;;
        ast)
            PROBE="goo0-parser-probe"
            CORPUS="tests/goo0/ast_corpus.txt"; GOLDENS="tests/goo0/ast"; EXT="ast"
            REJECTS="tests/goo0/parse_reject"; TAG="goo0-parse-reject"
            MIN_FILES=18; MIN_REJECTS=13; ORACLE="go/parser" ;;
        types)
            PROBE="goo0-checker-probe"
            CORPUS="tests/goo0/types_corpus.txt"; GOLDENS="tests/goo0/types"; EXT="types"
            REJECTS="tests/goo0/type_reject"; TAG="goo0-type-reject"
            MIN_FILES=8; MIN_REJECTS=17; ORACLE="go/types" ;;
        *) return 1 ;;
    esac
}

# golden_of GOLDENS EXT FILE: the golden of a corpus file, its path with / as __.
golden_of() { printf '%s/%s.%s' "$1" "$(printf '%s' "$3" | sed 's#/#__#g')" "$2"; }

# corpus_files CORPUS: the listed paths, without comments or blank lines.
corpus_files() { grep -v -e '^#' -e '^[[:space:]]*$' "$1"; }

# files_of ENTRY: a corpus entry's files: itself, or a directory's *.goo
# files, sorted the C way so the order is the same on every machine.
files_of() {
    if [ -d "$1" ]; then
        (export LC_ALL=C; printf '%s\n' "$1"/*.goo | sort)
    else
        printf '%s\n' "$1"
    fi
}

# listed CORPUS FILE: FILE is listed, itself or through its directory.
listed() {
    corpus_files "$1" | grep -qxF "$2" || corpus_files "$1" | grep -qxF "$(dirname "$2")"
}

# check_streams BIN STAGE CORPUS GOLDENS EXT MIN: `BIN STAGE FILE` of each
# listed file equals its golden, and at least MIN files are compared.
check_streams() {
    local bin="$1" stage="$2" corpus="$3" goldens="$4" ext="$5" min="$6" n=0 f g
    while IFS= read -r f; do
        g="$(golden_of "$goldens" "$ext" "$f")"
        [ -e "$f" ] || { echo "    listed file $f does not exist"; return 1; }
        [ -f "$g" ] || { echo "    $f has no golden $g"; return 1; }
        local args=()
        while IFS= read -r a; do args+=("$a"); done < <(files_of "$f")
        if ! "$bin" "$stage" "${args[@]}" > "$W/out" 2> "$W/err"; then
            cat "$W/err"; echo "    stage 1 refused $f"; return 1
        fi
        if ! cmp -s "$W/out" "$g"; then
            diff "$g" "$W/out" | head -8
            echo "    $f: stage 1's $stage dump differs from the golden ($g)"; return 1
        fi
        n=$((n + 1))
    done < <(corpus_files "$corpus")
    # An empty list would make the loop prove nothing.
    [ "$n" -ge "$min" ] || { echo "    only $n files compared; expected at least $min"; return 1; }
    echo "    ok: $n files, each $stage dump equal to its golden"
}

# check_rejects BIN STAGE DIR TAG MIN: every DIR/*.goo makes `BIN STAGE FILE`
# exit 1 with the message its first line names, and at least MIN of them run.
check_rejects() {
    local bin="$1" stage="$2" dir="$3" tag="$4" min="$5" n=0 f want rc
    for f in "$dir"/*.goo; do
        [ -f "$f" ] || continue
        want="$(sed -n "1s#^// $tag: ##p" "$f")"
        [ -n "$want" ] || { echo "    $f has no '// $tag: MESSAGE' first line"; return 1; }
        "$bin" "$stage" "$f" > /dev/null 2> "$W/err"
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
    SELF="goo0-stage1-probe --self-test"
    T="$W/self"
    mkdir -p "$T/gold" "$T/rej"
    # A fake stage 1: refuses any stage but $T/stage, then prints $T/out.txt
    # and $T/err.txt and exits with $T/rc.
    cat > "$T/fake" <<EOF
#!/usr/bin/env bash
[ "\$1" = "\$(cat "$T/stage")" ] || { echo "fake: wrong stage \$1" >&2; exit 3; }
cat "$T/out.txt"
cat "$T/err.txt" >&2
exit "\$(cat "$T/rc")"
EOF
    chmod +x "$T/fake"
    fake() { printf '%s' "$1" > "$T/out.txt"; printf '%s' "$2" > "$T/err.txt"; printf '%s' "$3" > "$T/rc"; }
    printf 'tokens' > "$T/stage"
    printf 'package main\n' > "$T/a.goo"
    printf '%s\n' "$T/a.goo" > "$T/corpus.txt"
    good=$'1:1\tpackage\tpackage\n1:9\tIDENT\tmain\n1:13\t;\t\\n\n2:1\tEOF\t\n'
    printf '%s' "$good" > "$(golden_of "$T/gold" tokens "$T/a.goo")"
    streams() { check_streams "$T/fake" "$1" "$T/${2:-corpus.txt}" "$T/gold" "$1" 1 > /dev/null; }

    # The controls: without them a broken harness could pass every red case
    # below by failing everything.
    fake "$good" "" 0
    streams tokens || { echo "$SELF: FAIL (stream control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a dump equal to its golden passes"

    fake "${good/IDENT/INT}" "" 0
    if streams tokens; then echo "$SELF: FAIL (a changed token kind passed)"; exit 1; fi
    echo "    ok: one changed token kind fails"
    fake "${good/1:13/1:14}" "" 0
    if streams tokens; then echo "$SELF: FAIL (a moved inserted semicolon passed)"; exit 1; fi
    echo "    ok: an inserted semicolon one column off fails"
    fake "$good" "boom" 1
    if streams tokens; then echo "$SELF: FAIL (a stage 1 that exits 1 passed)"; exit 1; fi
    echo "    ok: a stage 1 that refuses a corpus file fails"
    fake "$good" "" 0
    printf '%s' "$good" > "$(golden_of "$T/gold" ast "$T/a.goo")"
    if streams ast; then echo "$SELF: FAIL (stage 1 was asked for the wrong dump and passed)"; exit 1; fi
    echo "    ok: the dump is asked for by its stage (ast to a tokens-only stage 1 fails)"
    printf '%s\n' "$T/b.goo" > "$T/corpus_nogolden.txt"
    printf 'package main\n' > "$T/b.goo"
    if streams tokens corpus_nogolden.txt; then echo "$SELF: FAIL (a file with no golden passed)"; exit 1; fi
    echo "    ok: a listed file with no golden fails"
    printf '# nothing\n' > "$T/corpus_empty.txt"
    if streams tokens corpus_empty.txt; then echo "$SELF: FAIL (an empty corpus passed)"; exit 1; fi
    echo "    ok: an empty corpus fails"

    # The parser's dump, through the same check: the control, then one node a
    # column off.
    printf 'ast' > "$T/stage"
    tree=$'file: File 1:1 main\n  decl: GenDecl 3:1 import\n    spec: ImportSpec 3:8 "os"\n'
    printf '%s' "$tree" > "$(golden_of "$T/gold" ast "$T/a.goo")"
    fake "$tree" "" 0
    streams ast || { echo "$SELF: FAIL (ast control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a tree equal to its golden passes"
    fake "${tree/3:8/3:9}" "" 0
    if streams ast; then echo "$SELF: FAIL (a node one column off passed)"; exit 1; fi
    echo "    ok: a tree with one node a column off fails"

    # A directory entry: stage 1 must be given its files, sorted. This fake
    # prints its arguments, so the golden holds the call the gate must make.
    printf 'types' > "$T/stage"
    mkdir -p "$T/pkg"
    printf 'package main\n' > "$T/pkg/b.goo"
    printf 'package main\n' > "$T/pkg/a.goo"
    printf '%s\n' "$T/pkg" > "$T/corpus_dir.txt"
    printf '#!/usr/bin/env bash\necho "$@"\n' > "$T/echo"
    chmod +x "$T/echo"
    printf 'types %s %s\n' "$T/pkg/a.goo" "$T/pkg/b.goo" > "$(golden_of "$T/gold" types "$T/pkg")"
    check_streams "$T/echo" types "$T/corpus_dir.txt" "$T/gold" types 1 > /dev/null \
        || { echo "$SELF: FAIL (directory control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a directory entry is passed as its sorted files"
    printf 'types %s %s\n' "$T/pkg/b.goo" "$T/pkg/a.goo" > "$(golden_of "$T/gold" types "$T/pkg")"
    if check_streams "$T/echo" types "$T/corpus_dir.txt" "$T/gold" types 1 > /dev/null; then
        echo "$SELF: FAIL (a directory's files in another order passed)"; exit 1; fi
    echo "    ok: a directory entry's files in another order fail"

    printf 'tokens' > "$T/stage"
    printf '// goo0-lex-reject: raw strings are not in Goo-0\npackage main\n' > "$T/rej/raw.goo"
    rejects() { check_rejects "$T/fake" tokens "$T/${1:-rej}" goo0-lex-reject 1 > /dev/null; }
    fake "" "x.goo:1:1: error: raw strings are not in Goo-0" 1
    rejects || { echo "$SELF: FAIL (reject control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a fixture refused with its named message passes"
    fake "" "x.goo:1:1: error: unexpected character" 1
    if rejects; then echo "$SELF: FAIL (a fixture refused with another message passed)"; exit 1; fi
    echo "    ok: a fixture refused with another message fails"
    fake "" "" 0
    if rejects; then echo "$SELF: FAIL (a fixture stage 1 accepts passed)"; exit 1; fi
    echo "    ok: a fixture stage 1 accepts fails"
    mkdir -p "$T/rej_empty"
    if rejects rej_empty; then echo "$SELF: FAIL (an empty reject list passed)"; exit 1; fi
    echo "    ok: an empty reject list fails"
    echo "$SELF: PASS"
    exit 0
fi

[ "${1:-}" = "--stage" ] && stage_config "${2:-}" \
    || { echo "usage: $0 --stage tokens|ast | --self-test"; exit 2; }
STAGE="$2"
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
    listed "$CORPUS" "$f" || fail "$f is not listed in $CORPUS"
done
for g in "$GOLDENS"/*."$EXT"; do
    [ -f "$g" ] || fail "no goldens in $GOLDENS"
    found=0
    while IFS= read -r f; do
        [ "$(golden_of "$GOLDENS" "$EXT" "$f")" = "$g" ] && found=1
    done < <(corpus_files "$CORPUS")
    [ "$found" -eq 1 ] || fail "$g has no source listed in $CORPUS"
done
echo "    ok: every stage1/*.goo is listed, and every golden has a listed source"

echo "  3. the $STAGE dumps, against $ORACLE's goldens"
# ADR 0008: stage 1 runs once and never frees, so it is built with the ARC
# release plan off. A wrong dump is then the stage's own error, and never a
# release that ARC got wrong (a defect the ARC gates own).
GOO_ARC_RELEASE=0 "$COMPILER" -o "$W/stage1" stage1 > "$W/build.log" 2>&1 \
    || { cat "$W/build.log"; fail "the C compiler did not build stage1/"; }
check_streams "$W/stage1" "$STAGE" "$CORPUS" "$GOLDENS" "$EXT" "$MIN_FILES" || fail "a $STAGE dump"

echo "  4. the refusals"
check_rejects "$W/stage1" "$STAGE" "$REJECTS" "$TAG" "$MIN_REJECTS" || fail "a $STAGE reject fixture"

echo "$PROBE: PASS"
