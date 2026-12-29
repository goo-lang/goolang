#!/usr/bin/env bash
# --target-cpu: the CPU the backend and the optimizer's cost model target.
# codegen_set_target stored a CPU for years, but no flag reached it, so every
# program was built for the generic x86-64 baseline (SSE2).
#
# THE POINT IS A VISIBLE EFFECT, not that the flag parses. A discarded flag
# still builds a working program, so the proof is the machine code: at -O2
# tests/target_cpu/axpy.goo's loop vectorizes, with 128-bit xmm registers on
# the baseline and 256-bit ymm registers only when the CPU has AVX. The haswell
# build must use ymm in axpy; the default and x86-64 builds must not. Every
# build must also print Go's answer.
#
# --self-test proves THIS script can go red, against stub compilers that drop
# the flag or force a CPU, with a pass-through stub as the control.

set -u

fail() { echo "FAIL: $1"; exit 1; }

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPILER="${COMPILER:-$ROOT/bin/goo}"
FIXTURE="${TARGET_CPU_FIXTURE:-$ROOT/tests/target_cpu/axpy.goo}"
OBJDUMP="${OBJDUMP:-$(command -v llvm-objdump || true)}"

[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
[ -n "$OBJDUMP" ] && [ -x "$OBJDUMP" ] || fail "llvm-objdump not found (set OBJDUMP)"
[ -f "$FIXTURE" ] || fail "fixture not found at $FIXTURE"
# The CPU names below are x86 ones; another host would fail for the wrong reason.
[ "$(uname -m)" = "x86_64" ] || fail "this probe needs an x86_64 host, not $(uname -m)"

if [ "${1:-}" = "--self-test" ]; then
    SELF="target-cpu-probe --self-test"
    W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
    bad_self=0
    # A stub compiler: $1 rewrites the argument list, then the real goo runs.
    stub() {
        cat > "$W/goo" <<STUB
#!/usr/bin/env bash
args=()
for a in "\$@"; do
$1
done
exec "$COMPILER" "\${args[@]}"
STUB
        chmod +x "$W/goo"
    }
    run() { COMPILER="$W/goo" "$0" >"$W/out.log" 2>&1; }

    stub '    args+=("$a")'
    if run; then echo "    ok: control (pass-through stub) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$W/out.log"; exit 1; fi

    check() {
        stub "$2"
        if run; then echo "$SELF: FAIL (stayed green after: $1)"
             sed 's/^/        /' "$W/out.log"; bad_self=1
        else echo "    ok: '$1' turns it red"; fi
    }
    check "--target-cpu dropped" '    case "$a" in --target-cpu=*) ;; *) args+=("$a") ;; esac'
    check "every CPU forced to haswell" '    case "$a" in --target-cpu=*) args+=("--target-cpu=haswell") ;; *) args+=("$a") ;; esac'
    check "an empty value accepted" '    case "$a" in --target-cpu=) args+=("--target-cpu=x86-64") ;; *) args+=("$a") ;; esac'
    [ "$bad_self" -eq 0 ] || exit 1
    echo "target-cpu-probe --self-test: PASS"
    exit 0
fi

W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT

# Build at -O2 with the given extra flags into $W/$1, run it, and print the
# number of ymm operands in axpy's disassembly.
build() {
    local name="$1"; shift
    "$COMPILER" -O2 "$@" -o "$W/$name" "$FIXTURE" >"$W/$name.log" 2>&1 \
        || { sed 's/^/    /' "$W/$name.log"; fail "build '$name' ($*) failed"; }
    local out; out="$("$W/$name")" || fail "'$name' exited $?"
    [ "$out" = "1e+06" ] || fail "'$name' printed '$out', want Go's 1e+06"
    "$OBJDUMP" -d --no-show-raw-insn "$W/$name" > "$W/$name.dis" || fail "objdump of '$name' failed"
    awk '/<goo_main\.axpy>:/,/^$/' "$W/$name.dis" > "$W/$name.axpy"
    [ -s "$W/$name.axpy" ] || fail "no axpy symbol in '$name'"
    grep -c 'ymm' "$W/$name.axpy" || true
}

n=$(build default) || { echo "$n"; exit 1; }
[ "$n" -eq 0 ] || fail "the default build uses $n ymm operands in axpy; the default CPU must stay generic"
echo "    ok: default build: no ymm in axpy"

n=$(build x86_64 --target-cpu=x86-64) || { echo "$n"; exit 1; }
[ "$n" -eq 0 ] || fail "--target-cpu=x86-64 uses $n ymm operands in axpy"
echo "    ok: --target-cpu=x86-64: no ymm in axpy"

n=$(build haswell --target-cpu=haswell) || { echo "$n"; exit 1; }
[ "$n" -gt 0 ] || fail "--target-cpu=haswell left axpy without ymm: the CPU did not reach the backend"
echo "    ok: --target-cpu=haswell: $n ymm operands in axpy"

n=$(build native --target-cpu=native) || { echo "$n"; exit 1; }
echo "    ok: --target-cpu=native builds and runs ($n ymm operands on this host)"

# An empty value would silently mean "generic". It must be refused, by goo
# itself (no Usage text, which would mean getopt refused the spelling).
if "$COMPILER" --target-cpu= -o "$W/empty" "$FIXTURE" >"$W/empty.log" 2>&1; then
    fail "--target-cpu= with no value was accepted"
fi
grep -q -- '--target-cpu needs a value' "$W/empty.log" \
    || { sed 's/^/    /' "$W/empty.log"; fail "--target-cpu= did not say it needs a value"; }
echo "    ok: --target-cpu= is refused"

# A CPU LLVM does not know (bogus), or one that cannot run 64-bit code (i386),
# made LLVM print "not a recognized processor" six times and then abort with
# "LLVM ERROR: 64-bit code requested on a subtarget that doesn't support it!".
# goo must refuse each with ONE diagnostic of its own that names the flag.
for cpu in bogus i386; do
    if "$COMPILER" -O2 "--target-cpu=$cpu" -o "$W/bad" "$FIXTURE" >"$W/bad.log" 2>&1; then
        fail "--target-cpu=$cpu was accepted"
    fi
    if grep -q 'LLVM ERROR' "$W/bad.log"; then
        sed 's/^/    /' "$W/bad.log"; fail "--target-cpu=$cpu reached an LLVM fatal error"
    fi
    n=$(grep -c "^goo: error: --target-cpu=$cpu: " "$W/bad.log")
    [ "$n" -eq 1 ] || { sed 's/^/    /' "$W/bad.log"; fail "--target-cpu=$cpu gave $n goo errors naming the flag, want 1"; }
    if grep -v "^goo: error: --target-cpu=$cpu: " "$W/bad.log" | grep -q .; then
        sed 's/^/    /' "$W/bad.log"; fail "--target-cpu=$cpu printed more than its one diagnostic"
    fi
    echo "    ok: --target-cpu=$cpu is refused with one diagnostic"
done

echo "target-cpu-probe: PASS"
