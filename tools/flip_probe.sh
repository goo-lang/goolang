#!/usr/bin/env bash
# flip-probe: `make lexer` installs the Bazel outputs, and only when they change
# (spec D5, section 5.3; plan Task 8).
#
# The gate, in this order:
#   1. The version has one source. `make GOO_VERSION=9.9.9-rc1 lexer`, with
#      BINDIR and LIBDIR in a temporary directory, gives a compiler whose
#      `goo version` prints 9.9.9-rc1. The run must not touch bin/goo or
#      lib/libgoo_runtime.a.
#   2. `make lexer` exits 0. bin/goo and lib/libgoo_runtime.a then have the
#      sha256 of bazel-bin/src/compiler/goo and
#      bazel-bin/src/runtime/libgoo_runtime.a, and `bin/goo version` prints
#      the Makefile's GOO_VERSION.
#   3. A second `make lexer` exits 0 and leaves both mtimes unchanged, to the
#      nanosecond, and both hashes still equal.
#   4. A plain `make` runs the same commands as `make lexer`. The default goal is
#      the first rule of the Makefile unless the Makefile names one, so a new rule
#      near the top can change it with no message.
#
# Step 1 runs first so that step 2 also proves the return to the default
# version: after step 1, bazel-bin holds the 9.9.9-rc1 binary.
#
# --self-test runs the same check against stub `make` scripts in a temporary
# tree, with PATH scrubbed to /usr/bin:/bin. A control stub must pass, and each
# of seven defects must fail: a copy on every run, a copy of the wrong file, a
# version override that does not reach the binary, an override that writes
# bin/goo, a stamp that is not the Makefile's version, a failing build, and a
# plain `make` that builds something else.
#
# Environment (for --self-test):
#   FLIP_MAKE   the make command (default: make)
#
# Exit: 0 PASS, 1 FAIL, 2 a tool failed.
set -uo pipefail

PROBE="flip-probe"
OVERRIDE_VERSION="9.9.9-rc1"

sha() { sha256sum "$1" 2>/dev/null | cut -d' ' -f1; }
mtime() { stat -c '%.9Y' "$1" 2>/dev/null; }
first_line() { "$1" version 2>/dev/null | head -1; }

# check <root>: runs the gate against the tree at <root> with $FLIP_MAKE.
# Prints one FAIL line for each defect and returns 1, or returns 0.
check() {
    local root="$1" make_cmd fail=0 out
    read -r -a make_cmd <<<"${FLIP_MAKE:-make}"
    cd "$root" || return 2

    local goo=bin/goo lib=lib/libgoo_runtime.a
    local bgoo=bazel-bin/src/compiler/goo blib=bazel-bin/src/runtime/libgoo_runtime.a

    local want
    out="$("${make_cmd[@]}" --no-print-directory -s \
        --eval='flip-print-version: ; @echo FLIP_VERSION=$(GOO_VERSION)' \
        flip-print-version 2>/dev/null)"
    want="$(printf '%s\n' "$out" | sed -n 's/^FLIP_VERSION=//p' | tail -1)"
    if [ -z "$want" ]; then
        echo "$PROBE: FAIL (could not read GOO_VERSION from the Makefile)"
        return 1
    fi

    # --- 1. the override reaches the binary, and only the temporary one.
    local tmp before_goo before_lib
    tmp="$(mktemp -d)" || return 2
    before_goo="$(sha "$goo")"
    before_lib="$(sha "$lib")"
    if ! "${make_cmd[@]}" GOO_VERSION="$OVERRIDE_VERSION" BINDIR="$tmp/bin" LIBDIR="$tmp/lib" lexer >"$tmp/override.log" 2>&1; then
        echo "$PROBE: FAIL (make GOO_VERSION=$OVERRIDE_VERSION lexer exited non-zero)"
        sed 's/^/    /' "$tmp/override.log" | tail -20
        fail=1
    elif [ "$(first_line "$tmp/bin/goo")" != "Goo Compiler v$OVERRIDE_VERSION" ]; then
        echo "$PROBE: FAIL (make GOO_VERSION=$OVERRIDE_VERSION lexer gave a compiler that prints '$(first_line "$tmp/bin/goo")')"
        fail=1
    fi
    if [ "$(sha "$goo")" != "$before_goo" ] || [ "$(sha "$lib")" != "$before_lib" ]; then
        echo "$PROBE: FAIL (the run with BINDIR and LIBDIR in a temporary directory changed bin/goo or lib/libgoo_runtime.a)"
        fail=1
    fi
    rm -rf "$tmp"

    # --- 2. make lexer installs the Bazel outputs.
    if ! out="$("${make_cmd[@]}" lexer 2>&1)"; then
        echo "$PROBE: FAIL (make lexer exited non-zero)"
        printf '%s\n' "$out" | sed 's/^/    /' | tail -20
        return 1
    fi
    local f
    for f in "$goo" "$lib" "$bgoo" "$blib"; do
        if [ ! -f "$f" ]; then
            echo "$PROBE: FAIL (after make lexer, $f does not exist)"
            return 1
        fi
    done
    if [ "$(sha "$goo")" != "$(sha "$bgoo")" ]; then
        echo "$PROBE: FAIL ($goo sha256 $(sha "$goo") is not $bgoo sha256 $(sha "$bgoo"))"
        fail=1
    fi
    if [ "$(sha "$lib")" != "$(sha "$blib")" ]; then
        echo "$PROBE: FAIL ($lib sha256 $(sha "$lib") is not $blib sha256 $(sha "$blib"))"
        fail=1
    fi
    if [ "$(first_line "$goo")" != "Goo Compiler v$want" ]; then
        echo "$PROBE: FAIL ($goo version prints '$(first_line "$goo")', the Makefile's GOO_VERSION is $want)"
        fail=1
    fi

    # --- 3. a second make lexer changes nothing.
    local m_goo m_lib
    m_goo="$(mtime "$goo")"
    m_lib="$(mtime "$lib")"
    if ! out="$("${make_cmd[@]}" lexer 2>&1)"; then
        echo "$PROBE: FAIL (the second make lexer exited non-zero)"
        printf '%s\n' "$out" | sed 's/^/    /' | tail -20
        return 1
    fi
    if [ "$(mtime "$goo")" != "$m_goo" ]; then
        echo "$PROBE: FAIL (the second make lexer changed the mtime of $goo: $m_goo -> $(mtime "$goo"))"
        fail=1
    fi
    if [ "$(mtime "$lib")" != "$m_lib" ]; then
        echo "$PROBE: FAIL (the second make lexer changed the mtime of $lib: $m_lib -> $(mtime "$lib"))"
        fail=1
    fi
    if [ "$(sha "$goo")" != "$(sha "$bgoo")" ] || [ "$(sha "$lib")" != "$(sha "$blib")" ]; then
        echo "$PROBE: FAIL (after the second make lexer the hashes no longer match)"
        fail=1
    fi

    # --- 4. a plain make is make lexer. A dry run, so that nothing is built again.
    local plain named
    plain="$("${make_cmd[@]}" -n 2>&1)"
    named="$("${make_cmd[@]}" -n lexer 2>&1)" || { echo "$PROBE: FAIL (make -n lexer exited non-zero)"; return 1; }
    if [ "$plain" != "$named" ]; then
        echo "$PROBE: FAIL (a plain make does not run the commands of make lexer; it runs:)"
        printf '%s\n' "$plain" | sed 's/^/    /' | tail -5
        fail=1
    fi

    [ "$fail" -eq 0 ] || return 1
    echo "$PROBE: PASS (bin/goo $(sha "$goo" | cut -c1-12) and the archive $(sha "$lib" | cut -c1-12) equal the Bazel outputs; a second make lexer kept both mtimes; the override stamped $OVERRIDE_VERSION and the default $want; a plain make is make lexer)"
    return 0
}

# A stub `make`. STUB_MODE picks the defect. It "builds" into bazel-bin/ and
# installs into $BINDIR/goo and $LIBDIR/libgoo_runtime.a, as the real lexer
# recipe does. The installed goo is a script that prints its version.
write_stub() {
    cat >"$1" <<'STUB'
#!/bin/bash
mode="${STUB_MODE:-good}"
ver=1.0.0 bindir=bin libdir=lib target="" dry=""
for a in "$@"; do
    case "$a" in
        --eval=*) echo "FLIP_VERSION=${STUB_MAKEFILE_VERSION:-1.0.0}"; exit 0 ;;
        GOO_VERSION=*) ver="${a#GOO_VERSION=}" ;;
        BINDIR=*) bindir="${a#BINDIR=}" ;;
        LIBDIR=*) libdir="${a#LIBDIR=}" ;;
        -n) dry=1 ;;
        -*) ;;
        *) target="$a" ;;
    esac
done
if [ -n "$dry" ]; then
    [ "$mode" = othergoal ] && [ -z "$target" ] && { echo "build another library"; exit 0; }
    echo "build the compiler"; exit 0
fi
[ "$target" = lexer ] || { echo "stub: unknown target '$target'" >&2; exit 2; }
[ "$mode" = fail ] && { echo "stub: build failed" >&2; exit 1; }
[ "$mode" = stalever ] && ver=1.0.0
mkdir -p bazel-bin/src/compiler bazel-bin/src/runtime
printf '#!/bin/bash\necho "Goo Compiler v%s"\n' "$ver" > bazel-bin/src/compiler/goo.new
chmod +x bazel-bin/src/compiler/goo.new
cmp -s bazel-bin/src/compiler/goo.new bazel-bin/src/compiler/goo || mv bazel-bin/src/compiler/goo.new bazel-bin/src/compiler/goo
rm -f bazel-bin/src/compiler/goo.new
[ -f bazel-bin/src/runtime/libgoo_runtime.a ] || echo archive > bazel-bin/src/runtime/libgoo_runtime.a
if [ "$mode" = touchbin ]; then bindir=bin; fi
mkdir -p "$bindir" "$libdir"
install_one() {  # src dst
    if [ "$mode" = always ]; then
        n=$(( $(cat .stub_n 2>/dev/null || echo 0) + 1 )); echo "$n" > .stub_n
        cp "$1" "$2"; touch -d "@$((1000000 + n))" "$2"; return
    fi
    cmp -s "$1" "$2" || cp "$1" "$2"
}
install_one bazel-bin/src/compiler/goo "$bindir/goo"
install_one bazel-bin/src/runtime/libgoo_runtime.a "$libdir/libgoo_runtime.a"
if [ "$mode" = wrongcopy ]; then echo extra >> "$libdir/libgoo_runtime.a"; fi
exit 0
STUB
    chmod +x "$1"
}

self_test() {
    # A scrubbed PATH: the verdict must not depend on the tools of this machine.
    export PATH=/usr/bin:/bin
    local d bad=0
    d="$(mktemp -d)" || return 2
    trap 'rm -rf "$d"' RETURN
    write_stub "$d/make"

    # run_mode <mode> [makefile-version]: a fresh tree, so no state leaks
    # from one case into the next.
    run_mode() {
        rm -rf "$d/t"; mkdir -p "$d/t"
        ( FLIP_MAKE="$d/make" STUB_MODE="$1" STUB_MAKEFILE_VERSION="${2:-1.0.0}" check "$d/t" ) >"$d/out" 2>&1
    }

    if run_mode good; then
        echo "    ok: control (a stub that copies only on a difference) is GREEN"
    else
        echo "$PROBE --self-test: FAIL (the control is red; the harness is broken)"
        sed 's/^/        /' "$d/out"
        return 1
    fi

    expect_red() {  # mode, the FAIL text that names the defect, description
        if run_mode "$1"; then
            echo "$PROBE --self-test: FAIL (stayed green: $3)"
            sed 's/^/        /' "$d/out"; bad=1
        elif ! grep -qF -- "$2" "$d/out"; then
            echo "$PROBE --self-test: FAIL (red for the wrong reason: $3; no '$2')"
            sed 's/^/        /' "$d/out"; bad=1
        else
            echo "    ok: $3 turns it red"
        fi
    }
    expect_red always "changed the mtime" "a copy on every run"
    expect_red wrongcopy "is not bazel-bin/src/runtime/libgoo_runtime.a" "an installed file that is not the Bazel output"
    expect_red stalever "gave a compiler that prints" "a version override that does not reach the binary"
    expect_red touchbin "changed bin/goo or lib/libgoo_runtime.a" "an override run that writes bin/goo"
    expect_red fail "exited non-zero" "a failing build"
    expect_red othergoal "a plain make does not run the commands of make lexer" "a plain make that builds something else"

    # The Makefile says 2.0.0 and the stub stamps its own 1.0.0 default: the
    # binary does not print the Makefile's version.
    if run_mode good 2.0.0; then
        echo "$PROBE --self-test: FAIL (stayed green: a stamp that is not the Makefile's GOO_VERSION)"
        sed 's/^/        /' "$d/out"; bad=1
    elif ! grep -qF "the Makefile's GOO_VERSION is 2.0.0" "$d/out"; then
        echo "$PROBE --self-test: FAIL (red for the wrong reason: a stamp that is not the Makefile's GOO_VERSION)"
        sed 's/^/        /' "$d/out"; bad=1
    else
        echo "    ok: a stamp that is not the Makefile's GOO_VERSION turns it red"
    fi

    [ "$bad" -eq 0 ] || return 1
    echo "$PROBE --self-test: PASS (control green; 7 defects each turn it red)"
    return 0
}

case "${1:-}" in
    --self-test) self_test; exit $? ;;
    '') ;;
    *) echo "usage: $0 [--self-test]" >&2; exit 2 ;;
esac

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
check "$root"
exit $?
