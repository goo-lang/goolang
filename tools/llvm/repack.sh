#!/usr/bin/env bash
# repack.sh: make the trimmed, deterministic LLVM archive from the upstream one.
#
# Usage: tools/llvm/repack.sh --upstream FILE --out DIR
#        tools/llvm/repack.sh --self-test
#        tools/llvm/repack.sh --check-pins
#        tools/llvm/repack.sh --gate [--pin F --module F --expected F]  (--self-test, then --check-pins)
#
# See tools/llvm/README.md. Exit: 0 made and equal to expected.sha256,
# 1 a check failed (sha256 pin, manifest entry, expected tar_sha256, pins that
# disagree), 2 the tool failed or the arguments are wrong.
set -uo pipefail

SELF="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"

# ---------------------------------------------------------------------------
# The self-test. It makes a tiny synthetic "upstream" archive, so it needs no
# LLVM, and it runs this script against it.
# ---------------------------------------------------------------------------
self_test() {
    # A self-test must not read machine state: a PATH tool that appears or
    # disappears must not change the verdict.
    export PATH=/usr/bin:/bin
    local tool
    for tool in tar xz sha256sum awk sed sort mktemp touch timeout; do
        command -v "$tool" >/dev/null || { echo "repack self-test: tool missing: $tool" >&2; return 2; }
    done

    local T fails=0 checks=0
    T="$(mktemp -d)" || return 2
    # shellcheck disable=SC2064  # $T is fixed now, on purpose
    trap "chmod -R u+w '$T' 2>/dev/null; rm -rf '$T'" EXIT

    # shellcheck disable=SC2001  # the prefix goes on every line, not one substitution
    expect() {  # name want_rc want_text got_text got_rc
        checks=$((checks + 1))
        if [ "$5" -ne "$2" ]; then
            echo "FAIL  $1 (exit $5, wanted $2)"; echo "$4" | sed 's/^/      /'; fails=$((fails + 1)); return
        fi
        case "$4" in
            *"$3"*) echo "PASS  $1" ;;
            *) echo "FAIL  $1 (output lacks: $3)"; echo "$4" | sed 's/^/      /'; fails=$((fails + 1)) ;;
        esac
    }
    same() {  # name a b
        checks=$((checks + 1))
        if [ -n "$2" ] && [ "$2" = "$3" ]; then echo "PASS  $1"; else
            echo "FAIL  $1 ($2 vs $3)"; fails=$((fails + 1)); fi
    }
    differ() {  # name a b
        checks=$((checks + 1))
        if [ -n "$2" ] && [ -n "$3" ] && [ "$2" != "$3" ]; then echo "PASS  $1"; else
            echo "FAIL  $1 ($2 vs $3)"; fails=$((fails + 1)); fi
    }

    # make_upstream DIR BYTE MTIME [abslink]: a fake upstream archive in
    # DIR/up.tar.xz. A fourth argument adds a symlink to an absolute path.
    make_upstream() {
        local d="$1" byte="$2" mt="$3" r="$1/tree/FAKE-1.0-Linux-X64"
        rm -rf "$d/tree"
        mkdir -p "$r/bin" "$r/lib" "$r/include/h/sub" "$r/include/cxx" "$r/doc"
        printf 'tool-a %s\n' "$byte" >"$r/bin/tool-a"; chmod 755 "$r/bin/tool-a"
        ln -s tool-a "$r/bin/tool-link"
        [ -z "${4:-}" ] || ln -s /etc/hostname "$r/bin/tool-abs"
        printf 'skip\n' >"$r/bin/skip"
        printf 'x1\n' >"$r/lib/libX1.a"
        printf 'x2\n' >"$r/lib/libX2.a"
        printf 'other\n' >"$r/lib/libY.a"
        printf 'a\n' >"$r/include/h/a.h"
        printf 'b\n' >"$r/include/h/sub/b.h"
        printf 'big\n' >"$r/include/cxx/big.h"
        printf 'doc\n' >"$r/doc/readme"
        find "$d/tree" -exec touch -h -d "@$mt" {} +
        (cd "$d/tree" && LC_ALL=C tar --format=gnu --owner=1234 --group=77 --numeric-owner \
            -cf - FAKE-1.0-Linux-X64 | xz -T1 -1 >"$d/up.tar.xz") || return 2
    }
    # make_pin FILE SHA256: a fake upstream.txt, the file that repack.sh reads.
    make_pin() {
        cat >"$1" <<PIN
# a fake upstream pin
url=https://example.invalid/FAKE-1.0-Linux-X64.tar.xz
sha256=$2
strip_prefix=FAKE-1.0-Linux-X64
version=1.0
PIN
    }
    # make_module FILE SHA256 URL PREFIX [VERSION [OTHER_BLOCK_VERSION]]: a fake
    # MODULE.bazel with the pin of the trimmed archive, for --check-pins. The
    # real file has a second llvm_version in another block, so the fake can
    # put one BEFORE the toolchain block.
    make_module() {
        {
            [ -z "${6:-}" ] || printf 'other.ext(\n    llvm_version = "%s",\n)\n' "$6"
            cat <<MOD
llvm_tc.toolchain(
    name = "llvm_toolchain",
    llvm_version = "${5:-1.0}",
    sha256 = {"linux-x86_64": "$2"},
    strip_prefix = {"linux-x86_64": "$4"},
    urls = {"linux-x86_64": ["$3"]},
)
MOD
        } >"$1"
    }

    mkdir -p "$T/a" "$T/b" "$T/c"
    make_upstream "$T/a" one 1000000000 || { echo "repack self-test: cannot make the fake upstream" >&2; return 2; }
    make_upstream "$T/b" two 1000000000 || return 2
    make_upstream "$T/c" one 1500000000 || return 2
    mkdir -p "$T/d"
    make_upstream "$T/d" one 1000000000 abslink || return 2
    local sha_a sha_b sha_c
    sha_a="$(sha256sum "$T/a/up.tar.xz")"; sha_a="${sha_a%% *}"
    sha_b="$(sha256sum "$T/b/up.tar.xz")"; sha_b="${sha_b%% *}"
    sha_c="$(sha256sum "$T/c/up.tar.xz")"; sha_c="${sha_c%% *}"
    local sha_d
    sha_d="$(sha256sum "$T/d/up.tar.xz")"; sha_d="${sha_d%% *}"
    make_pin "$T/mod_a" "$sha_a"
    make_pin "$T/mod_b" "$sha_b"
    make_pin "$T/mod_c" "$sha_c"
    make_pin "$T/mod_d" "$sha_d"
    make_pin "$T/mod_wrong" "0000000000000000000000000000000000000000000000000000000000000000"
    printf 'NOTICE of the fake archive\n' >"$T/NOTICE.txt"
    cat >"$T/manifest" <<'MAN'
# a comment, then a blank line

bin/tool-*
lib/libX*.a
include/h/**
include/cxx/
MAN

    run() {  # module upstream out manifest expected; sets OUT and RC
        OUT="$(bash "$SELF" --pin "$1" --upstream "$2" --out "$3" --manifest "$4" \
            --notice "$T/NOTICE.txt" --expected "$5" 2>&1)"
        RC=$?
    }
    field() { printf '%s\n' "$OUT" | sed -n "s/^$1=//p" | head -n1; }

    # 1. Two runs agree.
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o1" "$T/manifest" none
    expect "run 1 succeeds" 0 "tar_sha256=" "$OUT" "$RC"
    local tar1 txz1 tar2 txz2
    tar1="$(field tar_sha256)"; txz1="$(field txz_sha256)"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o2" "$T/manifest" none
    expect "run 2 succeeds" 0 "tar_sha256=" "$OUT" "$RC"
    tar2="$(field tar_sha256)"; txz2="$(field txz_sha256)"
    same "two runs: same tar_sha256" "$tar1" "$tar2"
    same "two runs: same txz_sha256" "$txz1" "$txz2"
    local f="$T/o1/FAKE-1.0-Linux-X64-goo1.tar.xz" got
    same "the file sha256 is the printed txz_sha256" "$(sha256sum "$f" | sed 's/ .*//')" "$txz1"

    # 2. The content is the selection, plus the notice, in order, with the
    #    symlink kept and the empty directory empty.
    got="$(tar -tvf "$f" 2>&1 | sed 's/^\([^ ]*\) [^ ]* *[0-9]* [^ ]* [^ ]* /\1 /' )"
    expect "kept: a manifest file" 0 "FAKE-1.0-Linux-X64/bin/tool-a" "$got" 0
    expect "kept: a symlink stays a symlink" 0 "FAKE-1.0-Linux-X64/bin/tool-link -> tool-a" "$got" 0
    expect "kept: a nested ** file" 0 "FAKE-1.0-Linux-X64/include/h/sub/b.h" "$got" 0
    expect "kept: NOTICE.txt at the archive root" 0 "FAKE-1.0-Linux-X64/NOTICE.txt" "$got" 0
    expect "kept: the empty directory" 0 "FAKE-1.0-Linux-X64/include/cxx/" "$got" 0
    # The negative checks need a positive control: an empty listing would
    # pass all of them.
    local lst
    lst="$(tar -tvf "$f" 2>/dev/null)"
    checks=$((checks + 1))
    if [ -z "$lst" ]; then echo "FAIL  the archive listing is empty"; fails=$((fails + 1))
    elif printf '%s\n' "$lst" | grep -qE 'bin/skip|libY|big\.h|doc/'; then
        echo "FAIL  dropped: an unlisted file is in the archive"; printf '%s\n' "$lst" | sed 's/^/      /'; fails=$((fails + 1))
    else echo "PASS  dropped: unlisted files are not in the archive"; fi
    checks=$((checks + 1))
    if [ -z "$lst" ] || printf '%s\n' "$lst" | awk '{print $2}' | grep -qv '^0/0$'; then
        echo "FAIL  owner is not 0/0 for every member"; fails=$((fails + 1))
    else echo "PASS  owner is 0/0 for every member"; fi
    checks=$((checks + 1))
    if [ -z "$lst" ] || printf '%s\n' "$lst" | awk '{print $4}' | grep -qv '^1970-01-01$'; then
        echo "FAIL  mtime is not the epoch for every member"; fails=$((fails + 1))
    else echo "PASS  mtime is the epoch for every member"; fi

    # 3. The input mtime and owner do not change the output; a byte does.
    run "$T/mod_c" "$T/c/up.tar.xz" "$T/o3" "$T/manifest" none
    same "other mtime in the upstream: same tar_sha256" "$tar1" "$(field tar_sha256)"
    run "$T/mod_b" "$T/b/up.tar.xz" "$T/o4" "$T/manifest" none
    differ "one changed file byte: different tar_sha256" "$tar1" "$(field tar_sha256)"

    # 4. A manifest entry that matches nothing fails and names the entry.
    { cat "$T/manifest"; echo 'lib/libNOPE*.a'; } >"$T/manifest_bad"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o5" "$T/manifest_bad" none
    expect "an entry that matches nothing fails and names it" 1 "lib/libNOPE*.a" "$OUT" "$RC"

    # 5. A wrong upstream sha256 is refused, and the message gives both values.
    run "$T/mod_wrong" "$T/a/up.tar.xz" "$T/o6" "$T/manifest" none
    expect "a wrong upstream sha256 is refused" 1 "pinned 0000000000000000000000000000000000000000000000000000000000000000" "$OUT" "$RC"
    expect "the refusal gives the actual sha256" 1 "actual $sha_a" "$OUT" "$RC"

    # 6. An empty manifest exits 2.
    printf '# only a comment\n\n' >"$T/manifest_empty"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o7" "$T/manifest_empty" none
    expect "an empty manifest exits 2" 2 "no entry" "$OUT" "$RC"

    # 7. The expected file: equal passes, a different tar fails, and the same
    #    tar with a different xz output is reported as an xz difference.
    printf 'tar_sha256 %s\ntxz_sha256 %s\n' "$tar1" "$txz1" >"$T/exp_ok"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o8" "$T/manifest" "$T/exp_ok"
    expect "expected values equal: pass" 0 "match expected" "$OUT" "$RC"
    printf 'tar_sha256 %s\ntxz_sha256 %s\n' "$tar1" "$sha_b" >"$T/exp_xz"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o9" "$T/manifest" "$T/exp_xz"
    # The tar digest is the identity. A txz difference is reported, never fatal.
    expect "same tar, other txz: reported, exit 0" 0 "txz_sha256 differs" "$OUT" "$RC"
    expect "txz report names the expected value" 0 "expected $sha_b" "$OUT" "$RC"
    expect "txz report names the xz version" 0 "xz (XZ Utils)" "$OUT" "$RC"
    printf 'tar_sha256 %s\ntxz_sha256 %s\n' "$sha_b" "$txz1" >"$T/exp_tar"
    run "$T/mod_a" "$T/a/up.tar.xz" "$T/o10" "$T/manifest" "$T/exp_tar"
    expect "other tar: tar_sha256 differs" 1 "tar_sha256 differs" "$OUT" "$RC"

    # 8. A flag with no value is an argument error, and the loop must end.
    OUT="$(timeout 10 bash "$SELF" --upstream 2>&1)"; RC=$?
    expect "a flag with no value exits 2" 2 "usage" "$OUT" "$RC"

    # 9. The environment of the caller does not change the output bytes.
    #    en_US.utf8 is in `locale -a` of the dev host. If it is absent, the
    #    locale is ignored and the check proves less, so use C.utf8 there.
    local loc=en_US.utf8
    locale -a 2>/dev/null | grep -qx "$loc" || loc=C.utf8
    OUT="$(umask 077; LC_ALL=$loc XZ_OPT='-0 --check=sha256' XZ_DEFAULTS=--check=none TAR_OPTIONS=--format=posix \
        bash "$SELF" --pin "$T/mod_a" --upstream "$T/a/up.tar.xz" --out "$T/o11" \
        --manifest "$T/manifest" --notice "$T/NOTICE.txt" --expected none 2>&1)"; RC=$?
    expect "hostile environment: run succeeds" 0 "tar_sha256=" "$OUT" "$RC"
    same "hostile environment: same tar_sha256" "$tar1" "$(field tar_sha256)"
    same "hostile environment: same txz_sha256" "$txz1" "$(field txz_sha256)"

    # 10. A symlink to an absolute path is refused, and the message names it.
    run "$T/mod_d" "$T/d/up.tar.xz" "$T/o12" "$T/manifest" none
    expect "an absolute symlink is refused and named" 1 "bin/tool-abs" "$OUT" "$RC"

    # 11. --check-pins: the pin of MODULE.bazel must agree with upstream.txt,
    #     expected.sha256 and the asset name that repack.sh makes.
    local asset=FAKE-1.0-Linux-X64-goo1.tar.xz good_url=https://example.invalid/dl/toolchain-llvm-1.0-goo1/FAKE-1.0-Linux-X64-goo1.tar.xz
    printf 'tar_sha256 %s\ntxz_sha256 %s\n' "$sha_b" "$sha_a" >"$T/exp_pins"
    make_module "$T/m_ok" "$sha_a" "$good_url" FAKE-1.0-Linux-X64
    make_module "$T/m_sha" "$sha_b" "$good_url" FAKE-1.0-Linux-X64
    make_module "$T/m_url" "$sha_a" "https://example.invalid/dl/FAKE-1.0-Linux-X64.tar.xz" FAKE-1.0-Linux-X64
    make_module "$T/m_pre" "$sha_a" "$good_url" OTHER-1.0-Linux-X64
    make_module "$T/m_none" "$sha_a" "" FAKE-1.0-Linux-X64
    make_module "$T/m_tag" "$sha_a" "https://example.invalid/dl/toolchain-llvm-9.9-goo1/$asset" FAKE-1.0-Linux-X64
    make_module "$T/m_ver" "$sha_a" "$good_url" FAKE-1.0-Linux-X64 9.9
    make_module "$T/m_other" "$sha_a" "$good_url" FAKE-1.0-Linux-X64 1.0 9.9
    pins() {  # module; sets OUT and RC
        OUT="$(bash "$SELF" --check-pins --module "$1" --pin "$T/mod_a" --expected "$T/exp_pins" 2>&1)"; RC=$?
    }
    pins "$T/m_ok"
    expect "check-pins: agreeing pins pass" 0 "pins agree" "$OUT" "$RC"
    pins "$T/m_sha"
    expect "check-pins: another sha256 fails and names both" 1 "pins sha256 $sha_b" "$OUT" "$RC"
    expect "check-pins: the sha256 failure names the expected value" 1 "txz_sha256 $sha_a" "$OUT" "$RC"
    pins "$T/m_url"
    expect "check-pins: a url without the asset name fails" 1 "$asset" "$OUT" "$RC"
    pins "$T/m_pre"
    expect "check-pins: another strip_prefix fails" 1 "strip_prefix" "$OUT" "$RC"
    pins "$T/m_none"
    expect "check-pins: an unreadable pin exits 2" 2 "cannot read" "$OUT" "$RC"
    pins "$T/m_tag"
    expect "check-pins: a url with another release tag fails" 1 "toolchain-llvm-1.0-goo1/$asset" "$OUT" "$RC"
    pins "$T/m_ver"
    expect "check-pins: another llvm_version fails" 1 "llvm_version" "$OUT" "$RC"
    pins "$T/m_other"
    expect "check-pins: an llvm_version in another block is not read" 0 "pins agree" "$OUT" "$RC"

    echo "repack self-test: $((checks - fails)) of $checks checks passed"
    # A check that is skipped or removed must not pass unseen: the count of
    # checks that ran must equal this total. Change it with every added check.
    local expected_checks=38
    if [ "$checks" -ne "$expected_checks" ]; then
        echo "FAIL  checks that ran: $checks, expected $expected_checks"; fails=$((fails + 1))
    fi
    [ "$fails" -eq 0 ]
}

# ---------------------------------------------------------------------------
# The repack.
# ---------------------------------------------------------------------------
RELEASE_SUFFIX="goo1"

die() {  # $1 exit code, rest message
    local rc="$1"; shift
    echo "repack: $*" >&2
    exit "$rc"
}

# One value of the upstream pin, tools/llvm/upstream.txt (key=value lines).
upstream_pin() {  # $1 key
    sed -n "s/^$1=//p" "$PIN" | head -n1
}

# One value of the llvm_tc.toolchain pin of MODULE.bazel, for linux-x86_64.
# MODULE.bazel pins the TRIMMED archive, not the upstream one.
module_pin() {  # $1 key
    sed -n "s/^[[:space:]]*$1 = {\"linux-x86_64\": *\[\{0,1\}\"\([^\"]*\)\".*/\1/p" "$MODULE" | head -n1
}

# llvm_version of the llvm_tc.toolchain block only: MODULE.bazel has another
# llvm_version line in a different block, and the first match of the whole file
# is that one only by the order of the blocks.
module_llvm_version() {
    awk '/^llvm_tc\.toolchain\(/ { f = 1; next }
         f && /^\)/ { exit }
         f && match($0, /^[[:space:]]*llvm_version = "[^"]*"/) {
             v = substr($0, RSTART, RLENGTH); sub(/^[^"]*"/, "", v); sub(/"$/, "", v); print v; exit
         }' "$MODULE"
}

# The pins of MODULE.bazel, upstream.txt and expected.sha256 must agree. This
# reads the real files, so the self-test does not call it on them.
check_pins() {
    [ -r "$PIN" ] || die 2 "cannot read $PIN"
    [ -r "$MODULE" ] || die 2 "cannot read $MODULE"
    [ -r "$EXPECTED" ] || die 2 "cannot read $EXPECTED"
    local up_prefix up_version mod_sha mod_url mod_prefix mod_version want_txz asset tag
    up_prefix="$(upstream_pin strip_prefix)"
    up_version="$(upstream_pin version)"
    mod_version="$(module_llvm_version)"
    mod_sha="$(module_pin sha256)"
    mod_url="$(module_pin urls)"
    mod_prefix="$(module_pin strip_prefix)"
    want_txz="$(sed -n 's/^txz_sha256[[:space:]]\{1,\}\([0-9a-f]\{64\}\).*/\1/p' "$EXPECTED" | head -n1)"
    [ -n "$up_prefix" ] && [ -n "$up_version" ] && [ -n "$mod_sha" ] && [ -n "$mod_url" ] &&
        [ -n "$mod_prefix" ] && [ -n "$mod_version" ] && [ -n "$want_txz" ] ||
        die 2 "cannot read strip_prefix and version of $PIN, sha256, urls, strip_prefix and llvm_version of $MODULE, or txz_sha256 of $EXPECTED"
    asset="$up_prefix-$RELEASE_SUFFIX.tar.xz"
    # The same tag that the publish job makes (release_tag, below).
    tag="toolchain-llvm-$up_version-$RELEASE_SUFFIX"
    local bad=0
    if [ "$mod_sha" != "$want_txz" ]; then
        echo "check-pins: FAIL, $MODULE pins sha256 $mod_sha, and $EXPECTED has txz_sha256 $want_txz" >&2; bad=1
    fi
    case "$mod_url" in
        */"$tag/$asset") ;;
        *) echo "check-pins: FAIL, the url of $MODULE does not end with $tag/$asset: $mod_url" >&2; bad=1 ;;
    esac
    if [ "$mod_version" != "$up_version" ]; then
        echo "check-pins: FAIL, llvm_version of $MODULE is $mod_version, and $PIN has version $up_version" >&2; bad=1
    fi
    # The trimmed archive keeps the upstream top directory.
    if [ "$mod_prefix" != "$up_prefix" ]; then
        echo "check-pins: FAIL, strip_prefix of $MODULE is $mod_prefix, and $PIN has $up_prefix" >&2; bad=1
    fi
    [ "$bad" -eq 0 ] || exit 1
    echo "check-pins: OK, pins agree ($asset, sha256 $mod_sha)"
}

# The manifest as ERE patterns for awk, one "<regex><TAB><entry>" for each
# entry. One `*` stays inside one path part, `**` crosses parts, a trailing `/`
# names the directory itself and nothing under it.
manifest_to_regex() {  # $1 manifest; prints TSV
    local e re
    while IFS= read -r e; do
        case "$e" in '' | '#'*) continue ;; esac
        re="${e%/}"
        # Escape the ERE metacharacters first, then turn the glob signs into
        # ERE. \001 holds `**` while the single `*` is rewritten.
        re="$(printf '%s' "$re" | sed -e 's/[]^$.+(){}|\\[]/\\&/g' -e 's/\*\*/\x01/g' \
            -e 's/\*/[^\/]*/g' -e 's/?/[^\/]/g' -e 's/\x01/.*/g')"
        case "$e" in
            */\*\*) re="${re%/.*}(/.*)?" ;;  # `dir/**` matches dir itself too
        esac
        printf '^%s$\t%s\n' "$re" "$e"
    done <"$1"
}

# shellcheck disable=SC2016  # an awk program, no shell expansion wanted
SELECT_AWK='
BEGIN { FS = "\t" }
FNR == NR { re[++n] = $1; ent[n] = $2; next }
{ nm = $0; sub(/\/+$/, "", nm); have[nm] = 1; orig[nm] = $0; names[++m] = nm }
END {
    pl = length(prefix) + 1
    for (i = 1; i <= m; i++) {
        nm = names[i]
        if (nm == prefix) continue
        if (substr(nm, 1, pl) != prefix "/") { outside++; continue }
        rel = substr(nm, pl + 1)
        for (j = 1; j <= n; j++) if (rel ~ re[j]) { hit[j] = 1; sel[nm] = 1 }
    }
    for (nm in sel) {
        print nm > selected; print orig[nm] > extract
        p = nm
        while (sub(/\/[^\/]*$/, "", p) && p != "") {
            if (p in have) anc[p] = 1
        }
    }
    for (p in anc) if (!(p in sel)) { print p > selected; print orig[p] > extract }
    if (!(prefix in sel) && !(prefix in anc) && (prefix in have)) { print prefix > selected; print orig[prefix] > extract }
    for (j = 1; j <= n; j++) if (!hit[j]) print ent[j] > unmatched
    close(selected); close(extract); close(unmatched)
    print (outside + 0)
}'

repack() {
    local UP="" OUT_DIR="" MODULE="" PIN="" MANIFEST="" NOTICE="" EXPECTED="" CHECK_PINS=0 GATE=0
    local HERE ROOT
    HERE="$(dirname "$SELF")"
    ROOT="$(cd "$HERE/../.." && pwd)"
    MODULE="$ROOT/MODULE.bazel"
    PIN="$HERE/upstream.txt"
    MANIFEST="$HERE/manifest.txt"
    NOTICE="$HERE/NOTICE.txt"
    EXPECTED="$HERE/expected.sha256"
    while [ $# -gt 0 ]; do
        # Every flag takes one value. Without this, `shift 2` fails on a last
        # flag, shifts nothing, and the loop never ends.
        case "$1" in
            --upstream | --out | --module | --pin | --manifest | --notice | --expected)
                [ $# -ge 2 ] || die 2 "$1 needs a value (usage: repack.sh --upstream FILE --out DIR | --self-test)" ;;
        esac
        case "$1" in
            --upstream) UP="${2:-}"; shift 2 ;;
            --out) OUT_DIR="${2:-}"; shift 2 ;;
            --check-pins) CHECK_PINS=1; shift ;;
            --gate) GATE=1; shift ;;
            # The next five exist for the self-test, which feeds fake files.
            --module) MODULE="${2:-}"; shift 2 ;;
            --pin) PIN="${2:-}"; shift 2 ;;
            --manifest) MANIFEST="${2:-}"; shift 2 ;;
            --notice) NOTICE="${2:-}"; shift 2 ;;
            --expected) EXPECTED="${2:-}"; shift 2 ;;
            *) die 2 "unknown argument: $1 (usage: repack.sh --upstream FILE --out DIR | --self-test)" ;;
        esac
    done
    if [ "$GATE" -eq 1 ]; then
        # The Bazel gate: the self-test, then the check of the real pins. The
        # caller names the real files (--pin, --module, --expected) because
        # the path of the script is not the path of the source tree there. A
        # subshell keeps the PATH change of the self-test out of the second step.
        (self_test) || exit 1
        CHECK_PINS=1
    fi
    if [ "$CHECK_PINS" -eq 1 ]; then
        check_pins
        return 0
    fi
    [ -n "$UP" ] && [ -n "$OUT_DIR" ] || die 2 "usage: repack.sh --upstream FILE --out DIR | --self-test"
    [ -r "$UP" ] || die 2 "cannot read the upstream file: $UP"
    [ -r "$PIN" ] || die 2 "cannot read $PIN"
    [ -r "$MANIFEST" ] || die 2 "cannot read the manifest $MANIFEST"
    [ -r "$NOTICE" ] || die 2 "cannot read $NOTICE"

    # The sort order and the tar name order depend on the locale. The umask
    # fixes the mode of every directory that tar makes.
    export LC_ALL=C
    umask 022
    # These variables change the bytes of the output (xz --check, tar format).
    unset XZ_OPT XZ_DEFAULTS TAR_OPTIONS

    local pin_sha prefix version
    pin_sha="$(upstream_pin sha256)"
    prefix="$(upstream_pin strip_prefix)"
    version="$(upstream_pin version)"
    [ -n "$pin_sha" ] && [ -n "$prefix" ] && [ -n "$version" ] ||
        die 2 "cannot read sha256, strip_prefix and version from $PIN"

    local actual
    actual="$(sha256sum "$UP")" || die 2 "sha256sum failed on $UP"
    actual="${actual%% *}"
    [ "$actual" = "$pin_sha" ] ||
        die 1 "the upstream file does not match the pin of $PIN: pinned $pin_sha, actual $actual"

    local regexes
    regexes="$(manifest_to_regex "$MANIFEST")" || die 2 "cannot read the manifest"
    [ -n "$regexes" ] || die 2 "the manifest $MANIFEST has no entry"

    mkdir -p "$OUT_DIR" || die 2 "cannot make $OUT_DIR"
    local W
    W="$(mktemp -d "$OUT_DIR/work.XXXXXX")" || die 2 "cannot make a work directory in $OUT_DIR"
    # shellcheck disable=SC2064  # $W is fixed now, on purpose
    trap "chmod -R u+w '$W' 2>/dev/null; rm -rf '$W'" EXIT

    printf '%s\n' "$regexes" >"$W/regex.tsv"
    tar -tf "$UP" >"$W/members.txt" || die 2 "cannot list $UP"
    [ -s "$W/members.txt" ] || die 2 "the upstream file lists no member"
    local outside
    : >"$W/unmatched.txt"
    outside="$(awk -v prefix="$prefix" -v selected="$W/selected.txt" -v extract="$W/extract.txt" -v unmatched="$W/unmatched.txt" \
        "$SELECT_AWK" "$W/regex.tsv" "$W/members.txt")" || die 2 "the selection failed"
    [ "$outside" = "0" ] || die 1 "$outside upstream members are outside the strip_prefix $prefix/"
    if [ -s "$W/unmatched.txt" ]; then
        echo "repack: FAIL, a manifest entry matches no member of the upstream file:" >&2
        sed 's/^/    /' "$W/unmatched.txt" >&2
        exit 1
    fi
    [ -s "$W/selected.txt" ] || die 1 "the manifest selected no member"

    # Extract exactly the selected members. --no-recursion keeps a selected
    # directory empty, which is what an entry such as include/c++/ means.
    mkdir "$W/tree"
    tar -xf "$UP" -C "$W/tree" --no-recursion --preserve-permissions --no-same-owner \
        --verbatim-files-from -T "$W/extract.txt" || die 2 "extraction failed (a selected file may be a hard link to an unselected one)"

    cp "$NOTICE" "$W/tree/$prefix/NOTICE.txt" || die 2 "cannot add NOTICE.txt"
    chmod 644 "$W/tree/$prefix/NOTICE.txt"
    echo "$prefix/NOTICE.txt" >>"$W/selected.txt"

    # A symlink that points out of the selection would dangle in the archive.
    local l
    while IFS= read -r l; do
        [ -L "$W/tree/$l" ] || continue
        # -e below follows a link, and an absolute link would be tested
        # against the host file system, not the archive.
        case "$(readlink "$W/tree/$l")" in
            /*) echo "repack: FAIL, the symlink $l has an absolute target: $(readlink "$W/tree/$l")" >&2; exit 1 ;;
        esac
        [ -e "$W/tree/$l" ] || { echo "repack: FAIL, the symlink $l dangles: its target is not selected" >&2; exit 1; }
    done <"$W/selected.txt"

    # tar writes the names in the order that it gets them, so the list is
    # sorted here, byte by byte.
    sort -u "$W/selected.txt" >"$W/sorted.txt"
    local base="$prefix-$RELEASE_SUFFIX" tar_sha txz_sha
    # --format=gnu: it adds no pax header, so no atime, ctime or pid can enter
    # the output, and Bazel's extractor reads a GNU long name.
    tar --create --format=gnu --no-recursion --mtime=@0 --owner=0 --group=0 --numeric-owner \
        -C "$W/tree" --verbatim-files-from -T "$W/sorted.txt" -f "$W/$base.tar" || die 2 "tar failed"
    tar_sha="$(sha256sum "$W/$base.tar")" || die 2 "sha256sum failed"
    tar_sha="${tar_sha%% *}"
    # -T4 and not -T0: -T0 takes one thread on a one-core host, and the
    # single-threaded stream differs from the multi-threaded one. A fixed
    # count keeps the block layout, and so the bytes, the same on every host.
    xz -T4 -9 -c "$W/$base.tar" >"$OUT_DIR/$base.tar.xz" || die 2 "xz failed"
    txz_sha="$(sha256sum "$OUT_DIR/$base.tar.xz")" || die 2 "sha256sum failed"
    txz_sha="${txz_sha%% *}"

    echo "out_file=$OUT_DIR/$base.tar.xz"
    echo "release_tag=toolchain-llvm-$version-$RELEASE_SUFFIX"
    echo "members=$(wc -l <"$W/sorted.txt" | tr -d ' ')"
    echo "tar_bytes=$(stat -c %s "$W/$base.tar")"
    echo "txz_bytes=$(stat -c %s "$OUT_DIR/$base.tar.xz")"
    echo "xz_version=$(xz --version | head -n1)"
    echo "tar_sha256=$tar_sha"
    echo "txz_sha256=$txz_sha"

    [ "$EXPECTED" = "none" ] && return 0
    [ -r "$EXPECTED" ] || die 2 "cannot read $EXPECTED (use --expected none to skip the comparison)"
    local want_tar want_txz
    want_tar="$(sed -n 's/^tar_sha256[[:space:]]\{1,\}\([0-9a-f]\{64\}\).*/\1/p' "$EXPECTED" | head -n1)"
    want_txz="$(sed -n 's/^txz_sha256[[:space:]]\{1,\}\([0-9a-f]\{64\}\).*/\1/p' "$EXPECTED" | head -n1)"
    [ -n "$want_tar" ] && [ -n "$want_txz" ] || die 2 "$EXPECTED lacks a tar_sha256 or txz_sha256 line"
    if [ "$tar_sha" != "$want_tar" ]; then
        die 1 "tar_sha256 differs from $EXPECTED: expected $want_tar, got $tar_sha (the selection or the upstream changed)"
    fi
    if [ "$txz_sha" != "$want_txz" ]; then
        echo "NOTE: txz_sha256 differs (the tar is equal): expected $want_txz, got $txz_sha, $(xz --version | head -n1). The tar_sha256 is the identity, so this is not an error."
        echo "OK: tar_sha256 matches expected"
        return 0
    fi
    echo "OK: tar_sha256 and txz_sha256 match expected"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi
repack "$@"
