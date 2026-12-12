#!/usr/bin/env bash
# The hermetic link recipe: a Goo program linked with the PINNED clang and lld
# and the pinned glibc 2.39 sysroot, through --linker and --link-flag, with no
# host C toolchain involved. ADR 0006 keeps the system C toolchain as the
# default linker; this gate keeps the escape hatch working, and CLAUDE.md
# ("Linking") documents the recipe.
#
# A program that merely links and runs proves little: the host's crt files and
# libc would satisfy the link just as well. So the linker's --trace output is
# the evidence: every C start file and every shared library it reads must come
# from inside the sysroot.
#
# --self-test proves check_trace has teeth without a toolchain: it writes
# canned --trace logs against a temporary sysroot, so its verdicts do not
# depend on which crt files the machine happens to have.

set -u

fail() { echo "FAIL: $1"; exit 1; }

# check_trace LOG SYSROOT_REAL: every C start file and shared library that LOG
# (the linker's --trace output) names must resolve inside SYSROOT_REAL, the
# sysroot with its symlinks resolved. The runtime archive and the program's own object are
# goo's, and live elsewhere on purpose. Prints its verdict; returns 0 when every
# input is inside, 2 when the trace names too few inputs to be a real link, and
# 3 when any input resolves outside.
check_trace() {
    local log="$1" sysroot="$2" inputs n outside f real
    inputs="$(grep -E '(crt1|crti|crtn|crtbegin|crtend)\.o$|\.so(\.[0-9]+)*$' "$log")"
    n=0
    [ -n "$inputs" ] && n=$(printf '%s\n' "$inputs" | grep -c '')
    if [ "$n" -lt 5 ]; then
        echo "    the trace lists $n C inputs; the recipe did not reach the linker"
        return 2
    fi
    outside=0
    while IFS= read -r f; do
        # Resolving symlinks is the point: a sysroot entry that links out to
        # the host, a directory or the file itself (an absolute libm.so link
        # from a -dev package), must count as the host.
        real="$(readlink -f -- "$f")"  # escape-ok: computes a path for comparison only; nothing is read through it
        case "$real" in
            "$sysroot"/*) ;;
            *) echo "    from outside the sysroot: $f"; outside=$((outside + 1)) ;;
        esac
    done <<< "$inputs"
    if [ "$outside" -ne 0 ]; then
        echo "    $outside C input(s) came from the host, not the sysroot"
        return 3
    fi
    echo "    ok: all $n C start files and shared libraries came from the sysroot"
    return 0
}

if [ "${1:-}" = "--self-test" ]; then
    SELF="hermetic-link-probe --self-test"
    T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
    T="$(cd "$T" && pwd -P)"  # escape-ok: the canned sysroot must be a resolved path, as SYSROOT_REAL is
    lib="$T/sys/usr/lib/x86_64-linux-gnu"
    mkdir -p "$lib" "$T/host"
    for f in crt1.o crti.o crtn.o libc.so.6 libm.so.6; do : > "$lib/$f"; : > "$T/host/$f"; done
    ln -s "$T/host" "$T/sys/usr/lib/escape"
    mkdir -p "$T/sys/usr/lib/filelink"
    ln -s "$T/host/crt1.o" "$T/sys/usr/lib/filelink/crt1.o"
    printf '%s\n' "$lib/crt1.o" "$lib/crti.o" "$lib/crtn.o" "$lib/libc.so.6" "$lib/libm.so.6" \
        "$T/goo/prog.o" > "$T/inside.log"
    sed "s#^$lib/crt1.o\$#$T/host/crt1.o#" "$T/inside.log" > "$T/host_crt.log"
    : > "$T/empty.log"
    sed "s#^$lib/crt1.o\$#$T/sys/usr/lib/escape/crt1.o#" "$T/inside.log" > "$T/symlink.log"
    sed "s#^$lib/crt1.o\$#$T/sys/usr/lib/filelink/crt1.o#" "$T/inside.log" > "$T/filelink.log"
    bad_self=0
    # expect NAME LOG WANT_RC WANT_TEXT: check_trace must return WANT_RC and
    # print WANT_TEXT, so a case cannot pass by failing for another reason.
    expect() {
        local name="$1" log="$2" want_rc="$3" want_text="$4" rc
        check_trace "$log" "$T/sys" > "$T/out" 2>&1; rc=$?
        if [ "$rc" = "$want_rc" ] && grep -qF -- "$want_text" "$T/out"; then
            echo "    ok: $name (rc $rc)"
        else
            echo "    FAIL: $name: rc $rc, want $want_rc with '$want_text'"
            sed 's/^/        /' "$T/out"
            bad_self=$((bad_self + 1))
        fi
    }
    expect "control: every input inside the sysroot" "$T/inside.log" 0 "ok: all 5 C start files"
    expect "a host crt1.o" "$T/host_crt.log" 3 "from outside the sysroot: $T/host/crt1.o"
    expect "an empty trace" "$T/empty.log" 2 "the recipe did not reach the linker"
    expect "a sysroot directory symlink to the host" "$T/symlink.log" 3 "from outside the sysroot: $T/sys/usr/lib/escape/crt1.o"
    expect "a sysroot file symlink to the host" "$T/filelink.log" 3 "from outside the sysroot: $T/sys/usr/lib/filelink/crt1.o"
    [ "$bad_self" -eq 0 ] || { echo "$SELF: FAIL ($bad_self case(s))"; exit 1; }
    echo "PASS: $SELF (control green, 4 injections red)"
    exit 0
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
CLANG="${HERMETIC_CLANG:-}"
SYSROOT="${HERMETIC_SYSROOT:-}"

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
[ -n "$CLANG" ] && [ -x "$CLANG" ] || fail "pinned clang not found (set HERMETIC_CLANG)"
[ -n "$SYSROOT" ] && [ -d "$SYSROOT" ] || fail "pinned sysroot not found (set HERMETIC_SYSROOT)"
# The link reads the sysroot through its logical path, so the sandbox checks
# those reads; the resolved copy is only for check_trace's comparison.
SYSROOT_REAL="$(cd "$SYSROOT" && pwd -P)"  # escape-ok: computes a path for comparison only; nothing is read through it

W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
cat > "$W/prog.goo" <<'GOO'
package main

import "fmt"
import "math"

func main() {
	xs := []float64{1.5, 2.5, 4.0}
	s := 0.0
	for _, x := range xs {
		s = s + math.Sqrt(x*x)
	}
	fmt.Println("sum", s, len(xs))
}
GOO

# The recipe, exactly as CLAUDE.md gives it.
"$COMPILER" -o "$W/prog" "$W/prog.goo" \
    --linker="$CLANG" \
    --link-flag=--sysroot="$SYSROOT" \
    --link-flag=-fuse-ld=lld \
    --link-flag=--rtlib=libgcc \
    --link-flag=-Wl,--trace > "$W/link.log" 2>&1 \
    || { sed 's/^/    /' "$W/link.log"; fail "the hermetic link failed"; }

out="$("$W/prog")" || fail "the hermetically linked program exited $?"
[ "$out" = "sum 8 3" ] || fail "the program printed '$out', want Go's 'sum 8 3'"
echo "    ok: links with the pinned clang, lld and sysroot, and runs"

# --trace prints each input file; check_trace holds the verdict.
check_trace "$W/link.log" "$SYSROOT_REAL" || { sed 's/^/    /' "$W/link.log"; fail "the hermetic link read C inputs from outside the sysroot, or none at all"; }

echo "hermetic-link-probe: PASS"
