#!/usr/bin/env bash
# freestanding-probe: `goo build --target` writes an object that a C program links with no
# libc and no Goo runtime, and the program gives the right output.
#
#   run TRIPLE   build tests/freestanding/frames.goo at -O0 and -O2, link it with caller.c,
#                run the program and compare its output with expected.txt
#   refuse       on each target, each program that needs a runtime, start code or a host is
#                refused, with its message and no output file
#   --self-test  the two modes go red on a wrong contract, and on a compiler that drops
#                the check
#
# The i386 program needs a kernel that runs 32-bit programs. The ARM and riscv64 programs
# need qemu-arm and qemu-riscv64. If one is missing, the gate fails. It never skips.
set -u

fail() { echo "freestanding-probe: FAIL: $1"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
DIR="$(dirname "${FREESTANDING_FIXTURE:-$ROOT/tests/freestanding/frames.goo}")"
HEADER_DIR="$(dirname "${FREESTANDING_HEADER:-$ROOT/include/goo_freestanding.h}")"
CLANG="${HERMETIC_CLANG:-$(command -v clang || true)}"
LLD="${HERMETIC_LLD:-$(command -v ld.lld || true)}"
NM="${HERMETIC_NM:-$(command -v llvm-nm || true)}"
READELF="${HERMETIC_READELF:-$(command -v llvm-readelf || true)}"
TARGETS="i386-unknown-none-elf armv5te-none-eabi riscv64-unknown-none-elf"

# The C compiler flags, the linker flags and the emulator of a target.
set_target() {
    TRIPLE="$1"
    case "$TRIPLE" in
        i386-unknown-none-elf) CFLAGS=(-march=i686); LDFLAGS=(-m elf_i386); RUN=() ;;
        armv5te-none-eabi) CFLAGS=(-mcpu=arm926ej-s); LDFLAGS=(-m armelf_linux_eabi); RUN=(qemu-arm -cpu arm926) ;;
        # A riscv64 kernel runs above 2 GiB, where only the medium code model works.
        riscv64-unknown-none-elf) CFLAGS=(-mcmodel=medany); LDFLAGS=(-m elf64lriscv --image-base=0x100000000)
            RUN=(qemu-riscv64) ;;
        *) fail "no such target: '$TRIPLE' (known: $TARGETS)" ;;
    esac
    [ ${#RUN[@]} -eq 0 ] || command -v "${RUN[0]}" > /dev/null || fail "${RUN[0]} not found (package qemu-user), and GOO_PROBE_NO_SKIP forbids a skip"
}
set_target i386-unknown-none-elf

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER"
for tool in "$CLANG" "$LLD" "$NM" "$READELF"; do [ -x "$tool" ] || fail "a pinned tool is missing: clang='$CLANG' ld.lld='$LLD' llvm-nm='$NM' llvm-readelf='$READELF'"; done
[ -f "$DIR/frames.goo" ] || fail "no fixtures in $DIR"

W="$(mktemp -d)" || fail "mktemp"
trap 'rm -rf "$W"' EXIT

# compile_c OUT EXTRA-FLAGS... : the C half
compile_c() {
    local out="$1"; shift
    "$CLANG" --target="$TRIPLE" "${CFLAGS[@]}" -std=c17 -O2 -ffreestanding -fno-stack-protector -fno-pic \
        -Wall -Wextra -Werror -I"$HEADER_DIR" -I"$DIR" "$@" -c -o "$out" "$DIR/caller.c" > "$W/cc.log" 2>&1
}

link_program() { "$LLD" "${LDFLAGS[@]}" -static -o "$1" "$2" "$3" > "$W/ld.log" 2>&1; }

# What an object says about its processor: the architecture, the ABI and unaligned access.
# The emulators permit an unaligned access that the ARM926EJ-S does wrongly, so running the
# program cannot show such an error. clang built caller.o for the same processor.
processor_of() {
    "$READELF" -h -A "$1" | awk '/Flags:/ { $1 = $1; print }
        /TagName:/ { tag = $2 }
        /Value:|Description:/ && tag ~ /^(CPU_name|CPU_arch|CPU_unaligned_access|arch|stack_align|unaligned_access)$/ { $1 = $1; print tag, $0 }'
}

mode_run() {
    local level rc
    compile_c "$W/caller.o" || { cat "$W/cc.log"; fail "caller.c does not compile"; }
    for level in 0 2; do
        "$COMPILER" build --target "$TRIPLE" -O $level -o "$W/frames$level.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 \
            || { cat "$W/goo.log"; fail "-O$level: the compiler refused frames.goo"; }
        "$NM" --defined-only --extern-only --format=just-symbols "$W/frames$level.o" | LC_ALL=C sort > "$W/symbols"
        cmp -s "$W/symbols" "$DIR/symbols.txt" || { diff "$DIR/symbols.txt" "$W/symbols"; fail "-O$level: the symbols for C differ"; }
        processor_of "$W/caller.o" > "$W/processor.c"; processor_of "$W/frames$level.o" > "$W/processor.goo"
        grep -q Flags "$W/processor.c" || fail "llvm-readelf shows no processor of caller.o"
        cmp -s "$W/processor.c" "$W/processor.goo" || { diff "$W/processor.c" "$W/processor.goo"; fail "-O$level: the processor differs from the one of clang"; }
        # A kernel has no use for an unwind table, and its linker script has no place for one.
        if grep -q eh_frame "$W/frames$level.o"; then fail "-O$level: the object has an unwind table"; fi
        link_program "$W/program$level" "$W/caller.o" "$W/frames$level.o" || { cat "$W/ld.log"; fail "-O$level: the link failed"; }
        "${RUN[@]}" "$W/program$level" > "$W/out$level" 2> "$W/err$level"; rc=$?
        [ $rc -eq 0 ] || fail "-O$level: the program ended with status $rc (126 or 139 at once on i386: does this kernel run 32-bit programs?): $(tail -1 "$W/out$level")"
        cmp -s "$W/out$level" "$DIR/expected.txt" || { diff "$DIR/expected.txt" "$W/out$level"; fail "-O$level: the output differs"; }
    done
    echo "freestanding-probe: run $TRIPLE: PASS ($(wc -l < "$DIR/expected.txt") lines at -O0 and -O2)"
}

# The first line of FILE that starts with one of the other arguments, without that start.
comment() {
    local file="$1" start; shift
    for start in "$@"; do
        sed -n "s|^// $start: ||p" "$file" | grep . && return
    done
}

refuse_programs() {
    local file only want rc n=0
    for file in "$DIR"/refuse/*.goo; do
        only="$(comment "$file" only)"
        if [ -n "$only" ] && [ "$only" != "$TRIPLE" ]; then
            "$COMPILER" build --target "$TRIPLE" -O 2 -o "$W/accepted.o" "$file" > "$W/goo.log" 2>&1 \
                || { cat "$W/goo.log"; fail "$TRIPLE: refused $(basename "$file"), which only $only refuses"; }
            continue
        fi
        want="$(comment "$file" "want $TRIPLE" want)"
        [ -n "$want" ] || fail "$file has no '// want:' line"
        "$COMPILER" build --target "$TRIPLE" -O 2 -o "$W/refused.o" "$file" > "$W/goo.log" 2>&1; rc=$?
        [ $rc -eq 1 ] || fail "$TRIPLE: $(basename "$file"): status $rc, want 1"
        grep -qF -- "$want" "$W/goo.log" || { cat "$W/goo.log"; fail "$TRIPLE: $(basename "$file"): no message '$want'"; }
        [ ! -e "$W/refused.o" ] || fail "$TRIPLE: $(basename "$file"): the compiler wrote an object"
        n=$((n + 1))
    done
    [ $n -ge 9 ] || fail "$TRIPLE: only $n programs in $DIR/refuse"
}

mode_refuse() {
    local target
    for target in $TARGETS; do set_target "$target"; refuse_programs; done
    set_target i386-unknown-none-elf
    # A C call of a function with a slice parameter must not link.
    compile_c "$W/slice.o" -DCALL_SLICE || fail "caller.c does not compile with CALL_SLICE"
    "$COMPILER" build --target "$TRIPLE" -O 2 -o "$W/frames.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 || fail "frames.goo was refused"
    if link_program "$W/slice" "$W/slice.o" "$W/frames.o"; then fail "C can call a function with a slice parameter"; fi
    grep -q 'undefined symbol: sum' "$W/ld.log" || { cat "$W/ld.log"; fail "the link failed for another reason"; }
    echo "freestanding-probe: refuse: PASS (three targets and one C call)"
}

self_test() {
    # The wrong contract: size_t has 32 bits here, and the object passes 64.
    compile_c "$W/caller.o" -DHOOK_LENGTH=size_t || { cat "$W/cc.log"; fail "caller.c does not compile with size_t hooks"; }
    "$COMPILER" build --target "$TRIPLE" -O 2 -o "$W/frames.o" "$DIR/frames.goo" > "$W/goo.log" 2>&1 || fail "frames.goo was refused"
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
    for mode in "run $TRIPLE" refuse; do
        # shellcheck disable=SC2086 # the mode and its target are two words
        if COMPILER="$W/goo" "$0" $mode > "$W/stub.log" 2>&1; then fail "$mode is green with a compiler that ignores --target"; fi
        grep -q 'freestanding-probe: FAIL' "$W/stub.log" || { cat "$W/stub.log"; fail "$mode went red for another reason"; }
    done
    echo "freestanding-probe: self-test: PASS"
}

case "${1:-}" in
    run) set_target "${2:-}"; mode_run ;;
    refuse) mode_refuse ;;
    --self-test) self_test ;;
    *) echo "usage: $0 run TRIPLE|refuse|--self-test"; exit 2 ;;
esac
