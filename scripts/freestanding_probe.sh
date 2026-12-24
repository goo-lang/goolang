#!/usr/bin/env bash
# freestanding-probe: `goo build --target i386-unknown-none-elf` writes an object that a C
# program links with no libc and no Goo runtime, and the program gives the right output.
#
#   run        build tests/freestanding/frames.goo at -O0 and -O2, link it with caller.c,
#              run the i386 program and compare its output with expected.txt
#   refuse     each program that needs a runtime, start code or a host is refused, with
#              its message and no output file
#   --self-test  the two modes go red on a wrong contract, and on a compiler that drops
#              the check
#
# caller.c makes its system calls with `int $0x80`, so the program needs a kernel that
# runs 32-bit programs. Without one the gate fails and says so. It never skips.
set -u

fail() { echo "freestanding-probe: FAIL: $1"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
DIR="$(dirname "${FREESTANDING_FIXTURE:-$ROOT/tests/freestanding/frames.goo}")"
HEADER_DIR="$(dirname "${FREESTANDING_HEADER:-$ROOT/include/goo_freestanding.h}")"
CLANG="${HERMETIC_CLANG:-$(command -v clang || true)}"
LLD="${HERMETIC_LLD:-$(command -v ld.lld || true)}"
NM="${HERMETIC_NM:-$(command -v llvm-nm || true)}"
TRIPLE=i386-unknown-none-elf

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER"
for tool in "$CLANG" "$LLD" "$NM"; do [ -x "$tool" ] || fail "a pinned tool is missing: clang='$CLANG' ld.lld='$LLD' llvm-nm='$NM'"; done
[ -f "$DIR/frames.goo" ] || fail "no fixtures in $DIR"

W="$(mktemp -d)" || fail "mktemp"
trap 'rm -rf "$W"' EXIT

# compile_c OUT EXTRA-FLAGS... : the C half
compile_c() {
    local out="$1"; shift
    "$CLANG" --target=$TRIPLE -march=i686 -std=c17 -O2 -ffreestanding -fno-stack-protector -fno-pic \
        -Wall -Wextra -Werror -I"$HEADER_DIR" "$@" -c -o "$out" "$DIR/caller.c" > "$W/cc.log" 2>&1
}

link_program() { "$LLD" -m elf_i386 -static -o "$1" "$2" "$3" > "$W/ld.log" 2>&1; }

mode_run() {
    local level rc
    compile_c "$W/caller.o" || { cat "$W/cc.log"; fail "caller.c does not compile"; }
    for level in 0 2; do
        "$COMPILER" build --target $TRIPLE -O $level -o "$W/frames$level.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 \
            || { cat "$W/goo.log"; fail "-O$level: the compiler refused frames.goo"; }
        "$NM" --defined-only --extern-only --format=just-symbols "$W/frames$level.o" | LC_ALL=C sort > "$W/symbols"
        cmp -s "$W/symbols" "$DIR/symbols.txt" || { diff "$DIR/symbols.txt" "$W/symbols"; fail "-O$level: the symbols for C differ"; }
        # A kernel has no use for an unwind table, and its linker script has no place for one.
        if grep -q eh_frame "$W/frames$level.o"; then fail "-O$level: the object has an unwind table"; fi
        link_program "$W/program$level" "$W/caller.o" "$W/frames$level.o" || { cat "$W/ld.log"; fail "-O$level: the link failed"; }
        "$W/program$level" > "$W/out$level" 2> "$W/err$level"; rc=$?
        [ $rc -eq 0 ] || fail "-O$level: the program ended with status $rc (126 or 139 at once: does this kernel run 32-bit programs?): $(tail -1 "$W/out$level")"
        cmp -s "$W/out$level" "$DIR/expected.txt" || { diff "$DIR/expected.txt" "$W/out$level"; fail "-O$level: the output differs"; }
    done
    echo "freestanding-probe: run: PASS ($(wc -l < "$DIR/expected.txt") lines at -O0 and -O2)"
}

mode_refuse() {
    local file want rc n=0
    for file in "$DIR"/refuse/*.goo; do
        want="$(sed -n 's|^// want: ||p' "$file")"
        [ -n "$want" ] || fail "$file has no '// want:' line"
        "$COMPILER" build --target $TRIPLE -O 2 -o "$W/refused.o" "$file" > "$W/goo.log" 2>&1; rc=$?
        [ $rc -eq 1 ] || fail "$(basename "$file"): status $rc, want 1"
        grep -qF -- "$want" "$W/goo.log" || { cat "$W/goo.log"; fail "$(basename "$file"): no message '$want'"; }
        [ ! -e "$W/refused.o" ] || fail "$(basename "$file"): the compiler wrote an object"
        n=$((n + 1))
    done
    [ $n -ge 5 ] || fail "only $n programs in $DIR/refuse"
    # A C call of a function with a slice parameter must not link.
    compile_c "$W/slice.o" -DCALL_SLICE || fail "caller.c does not compile with CALL_SLICE"
    "$COMPILER" build --target $TRIPLE -O 2 -o "$W/frames.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 || fail "frames.goo was refused"
    if link_program "$W/slice" "$W/slice.o" "$W/frames.o"; then fail "C can call a function with a slice parameter"; fi
    grep -q 'undefined symbol: sum' "$W/ld.log" || { cat "$W/ld.log"; fail "the link failed for another reason"; }
    echo "freestanding-probe: refuse: PASS ($n programs and one C call)"
}

self_test() {
    # The wrong contract: size_t has 32 bits here, and the object passes 64.
    compile_c "$W/caller.o" -DHOOK_LENGTH=size_t || { cat "$W/cc.log"; fail "caller.c does not compile with size_t hooks"; }
    "$COMPILER" build --target $TRIPLE -O 2 -o "$W/frames.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 || fail "frames.goo was refused"
    link_program "$W/program" "$W/caller.o" "$W/frames.o" || { cat "$W/ld.log"; fail "the link failed"; }
    "$W/program" > "$W/out" 2>&1
    if cmp -s "$W/out" "$DIR/expected.txt"; then fail "hooks with size_t give the same output"; fi
    diff "$DIR/expected.txt" "$W/out" | grep -q '^< index 20 of 20' || fail "the difference is not in the bounds hook"
    # A compiler that ignores --target, and one that writes the object in spite of it.
    cat > "$W/goo" <<STUB
#!/usr/bin/env bash
args=(); skip=0
for a in "\$@"; do
    if [ \$skip = 1 ]; then skip=0; elif [ "\$a" = --target ]; then skip=1; else args+=("\$a"); fi
done
"$COMPILER" "\${args[@]}" || true
STUB
    chmod +x "$W/goo"
    for mode in run refuse; do
        if COMPILER="$W/goo" "$0" $mode > "$W/stub.log" 2>&1; then fail "$mode is green with a compiler that ignores --target"; fi
        grep -q 'freestanding-probe: FAIL' "$W/stub.log" || { cat "$W/stub.log"; fail "$mode went red for another reason"; }
    done
    echo "freestanding-probe: self-test: PASS"
}

case "${1:-}" in
    run) mode_run ;;
    refuse) mode_refuse ;;
    --self-test) self_test ;;
    *) echo "usage: $0 run|refuse|--self-test"; exit 2 ;;
esac
