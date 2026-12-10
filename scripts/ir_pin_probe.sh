#!/usr/bin/env bash
# IR-pin probe: comptime-generic-compose-ir-pin, lanes-monomorphize-ir-pin and
# lanes-kernel-ir-pin (Makefile recipes, deleted). One script holds the three
# gates, because the recipes shared one shape: emit the LLVM IR of one example
# with `--emit-llvm`, then grep the text. The gate name is the first argument.
#
# Why the IR and not the program output: a golden probe cannot tell "one
# specialised instance, reused" from "three instances that compute the same
# numbers". The pins read the symbols, the call edges and the array types.
#
# Every assertion of the three recipes is kept, with the same regular
# expressions. The list, by gate:
#
#   comptime-generic-compose-ir-pin (examples/comptime_generic_compose_probe.goo)
#     C1 the compile with --emit-llvm exits 0
#     C2 each of kernel__int64__n4, kernel__int64__n2 and kernel__float64__n4
#        has exactly 1 `define` line
#     C3 exactly 3 `define` lines name a kernel__ symbol (a duplicate that LLVM
#        renames to `kernel__int64__n4.1` keeps C2 green and breaks C3)
#     C4 the call edge kernel(4, 10) -> kernel__int64__n4
#     C5 the call edge kernel(2, 100) -> kernel__int64__n2
#     C6 a register-argument call edge to kernel__int64__n2 (defer and go thunk)
#     C7 the body of each instance holds its own alloca: [4 x i64], [2 x i64]
#        and [4 x double]
#
#   lanes-monomorphize-ir-pin (examples/lanes_monomorphize_probe.goo)
#     M1 the compile exits 0
#     M2 each of goo_pkg__lanes__Partition__n2 and __n4 has exactly 1 define
#     M3 exactly 2 defines name a goo_pkg__lanes__Partition__ symbol
#     M4 the call edge Partition(arrayA, 2) -> goo_pkg__lanes__Partition__n2
#     M5 the call edge Partition(arrayB, 4) -> goo_pkg__lanes__Partition__n4
#
#   lanes-kernel-ir-pin (examples/lanes_stencilstep_r2_probe.goo, -O2)
#     K1 the compile with --emit-llvm -O2 exits 0
#     K2 exactly 1 define of the goo_pkg__lanes__StencilStep__n2 family
#        (the pattern allows a `.N` suffix, so a uniquified duplicate counts)
#     K3 the body of that instance holds at least 1 `x double>` vector type
#     K4 the count of `vector.body` lines is REPORTED, never asserted
#     K5 no `call ... @goo_bounds_check` in the module
#     K6 the body holds at least 5 `fmul double` lines
#     K7 no fast-math flag word anywhere in the module
#
# Additions (stricter than the recipes, R141): none. The checks, their
# patterns and their thresholds are the recipes'.
#
#
# ---------------------------------------------------------------------------
# Rationale of each pin, moved from the comment above its Make recipe.
# A mention of a Makefile target, or of the Makefile, in it names a recipe that
# is deleted: read it as the gate of the same name in this script.
# ---------------------------------------------------------------------------
#
# --- comptime-generic-compose-ir-pin ---
# Composed generic+comptime IR pin (sub-project 2, Task 4 step 4): the golden
# probe's stdout diff alone can't tell "one specialized instance reused
# correctly" from "three instances that happen to compute the same numbers",
# so this greps the emitted LLVM IR directly for the three distinct combined
# mangled symbols the design doc's mangling scheme predicts
# (`base__<typetok>...__n<value>...`, monomorphize.c) — kernel__int64__n4,
# kernel__int64__n2, kernel__float64__n4 — each defined EXACTLY ONCE despite
# multiple call sites per tuple (dedup: kernel__int64__n4 alone is called
# from three call sites in the probe — two direct, one inside the `go`
# wrapper — and must still have only one `define`). Distinct alloca array
# sizes/types per instance are also pinned as the codegen-level proof that
# `[n]T` actually re-derived a real per-instance length and element type,
# not a shared template placeholder.
#
# The per-symbol exactly-once greps catch collapse (count 0) and misnaming,
# but NOT duplication: if the monomorphizer's dedup guard
# (LLVMGetNamedFunction / mono_seen_has) were bypassed, LLVM auto-uniquifies
# the second insertion to `@"kernel__int64__n4.1"` — the base symbol still
# counts exactly 1, so the per-symbol check passes. The TOTAL-count assertion
# (exactly 3 `kernel__`-prefixed defines) closes that hole: a `.1`-suffixed
# duplicate bumps the total to 4 and FAILs.
#
# Call-EDGE greps pin the call-site -> instance WIRING, not just instance
# generation: without them, a cross-wired dispatch (main's `kernel(2, ...)`
# call linking to `__n4`) would pass every other gate — the defines all
# exist, and the probe's stdout happens to be dispatch-insensitive for some
# shapes. Three edges are pinned: main's two direct literal-argument calls
# (the comptime value is baked into the FIRST argument, so `(i64 4, i64 10)`
# vs `(i64 2, i64 100)` ties each call site to its exact instance), and at
# least one register-argument edge to `__n2` — only the defer trampoline and
# the go-thunk call with loaded (register) first arguments, so `\(i64 %` after
# the symbol matches exactly those paths without pinning the volatile
# register names themselves.
#
# --- lanes-monomorphize-ir-pin ---
# lanes-monomorphize-ir-pin (P6 M1 Task 7): cross-package comptime
# monomorphization proof for goostd/lanes.Partition — same keystone as
# comptime-generic-compose-ir-pin, one level up the package boundary.
# examples/lanes_monomorphize_probe.goo calls lanes.Partition with two
# distinct comptime counts (2 and 4) on two different backing arrays; the
# emitted symbols are package-mangled
# (`goo_pkg__lanes__Partition__n<value>` — codegen.c's package-mangling
# composed with monomorphize.c's `__n<value>` comptime-instance suffix; see
# goostd/cpkg's `goo_pkg__cpkg__Fill__n4` precedent, monomorphize.c:793).
# Symbol spelling verified empirically against build/lm_ir.ll before this
# target was written (see docs/superpowers/sdd/task-7-report.md) — it is
# NOT guessed from the design doc's bare `lanes__Partition__n2` shorthand.
#
# Same three-part structure as comptime-generic-compose-ir-pin:
#   (i)   per-symbol exactly-once grep catches collapse (0 defines) or
#         misnaming for each of __n2 and __n4;
#   (ii)  a TOTAL-count check (exactly 2 `goo_pkg__lanes__Partition__`
#         -prefixed defines) closes the same LLVM auto-uniquify `.1` hole:
#         a bypassed dedup guard would still leave the base symbol's own
#         count at 1 (LLVM renames the SECOND insertion, not the first), so
#         only the total check catches it;
#   (iii) one call-edge grep per count, pinning call-site -> instance
#         WIRING (not just instance existence) — a cross-wired dispatch
#         would pass (i) and (ii) but land here. Partition's signature is
#         (arr []float64, comptime count int): the comptime value is the
#         SECOND argument (unlike kernel's first-argument comptime value in
#         the sibling probe), and the first argument is always a register
#         (the caller's own local slice variable, never a literal), so each
#         edge pattern anchors on the literal trailing `i64 2)`/`i64 4)` and
#         allows any register name for the slice-struct argument — the same
#         "don't pin volatile register names" principle the sibling pin's
#         doc comment states for its own register-argument edge.
#
# --- lanes-kernel-ir-pin ---
# lanes-kernel-ir-pin (M2-B2 Task 4b): the specialized kernel instance must
# exist AND show real specialization payoff at -O2 — proving the
# comptime-fold actually unlocks optimization, not just that the mangling
# plumbing produced a distinct symbol (that half is already pinned by
# lanes-monomorphize-ir-pin, one level down the same package). Sibling of
# lanes-monomorphize-ir-pin/comptime-generic-compose-ir-pin in every
# respect: same IR-production recipe shape (--emit-llvm, rc-guarded,
# build/-scoped), same "$$sym"?\( symbol-quoting-tolerant grep, same
# awk '/^define .../,/^}/' function-body scoping this Makefile already
# uses (comptime-generic-compose-ir-pin's alloca checks) rather than a
# whole-module grep — a whole-module `x double>` on this probe's compiled
# module matches 14 times in UNRELATED code and would silently false-pass
# assertion 2 if left unscoped (measured; see docs/superpowers/sdd/
# task-4-report.md's "Fix round" section).
#
# Four assertions. #1, #2 (upgraded), and #4 are exactly the brief's
# contract; #3 is new unroll evidence kept alongside #2 rather than
# dropped now that #2 is satisfiable again:
#   1. the radius-2 instance symbol exists, exactly once:
#      goo_pkg__lanes__StencilStep__n2 — proves Task 2's monomorphization.
#   2. UPGRADED (arc-17) back to the brief's original literal predicate:
#      the -O2 body contains a `<N x double>` vector type. This was
#      DOWNGRADED to an fmul-count floor at M2-B2 T4b time because it
#      FAILED — 0 matches, scoped to the function body — and the
#      documented root cause was `goo_bounds_check` calls surviving on
#      every tap access: an opaque, unconditionally-executed call into a
#      prebuilt (non-LTO'd) archive that LLVM had to treat conservatively,
#      blocking SLP/loop vectorization outright regardless of how
#      constant the trip count was. arc-17 replaced that opaque call with
#      an inline `icmp uge` + cond-br to a cold noreturn fail path
#      (src/codegen/composite_codegen.c's codegen_emit_bounds_check) —
#      removing the structural blocker, not just re-attributing it (no
#      attribute set on a conditional call into a non-LTO'd archive could
#      have worked; see runtime.c's goo_bounds_fail comment). Measured
#      before/after (this probe's own IR, function-body-scoped):
#        before (a861829, pre-arc-17): 0 `<N x double>` vector types in
#          the body; 53 unconditional `goo_bounds_check` calls in the
#          body (83 in the whole module); 16 scalar `fmul double`.
#        after (arc-17): 10 `<2 x double>` vector-type occurrences in the
#          body (2 `fmul <2 x double>`, 4 `load <2 x double>`, 4
#          `extractelement <2 x double>` operand references) — genuine
#          SLP vectorization of two adjacent tap multiplies; 15
#          `goo_bounds_fail` calls remain in the body (33 in the whole
#          module) — LLVM's own SCEV/GVN eliminated roughly 70% of the
#          in-body checks as provably redundant once they were plain
#          inline compares instead of opaque calls, though not all of
#          them (the surviving 15 are checks LLVM could not prove
#          redundant for this kernel shape — not a regression, a floor);
#          20 scalar `fmul double` (the remaining un-vectorized taps).
#      The predicate below greps the body for the literal substring
#      `x double>` (width-agnostic — LLVM's SLP width choice is a tuning
#      detail, not part of the contract) and requires at least one match.
#   3. Unroll evidence, KEPT from the T4b-era downgrade as a second,
#      independent witness (still true, still cheap, no reason to drop
#      it now that #2 is satisfiable again): >=5 `fmul double` in the
#      body. 20 found post-arc-17, comfortably clears the floor.
#   4. NO fast-math flags leaked in anywhere in the module ("fast" as a
#      whole IR keyword would break the bit-identity contract the golden
#      differentials pin) — whole-module is correct here (unlike #2/#3):
#      fast-math is a global miscompile risk regardless of which function
#      it appears in, so there is no false-pass hazard in leaving this one
#      unscoped.
#
# --self-test proves THIS script can go red. A stub compiler copies a canned IR
# file to the -o path. The control IR is green. Each mutation of it breaks one
# check, must turn the script red, and must name that check in its message. The
# stub also refuses a command line that is not the recipe's (the source file,
# --emit-llvm, and -O2 for the kernel gate only), so a script that passes a
# wrong flag fails the control.
#
# usage: ir_pin_probe.sh GATE
#        ir_pin_probe.sh --self-test
#        (COMPILER and GOO_RUNTIME in the env)
set -u

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then SELF_TEST=1; GATE=self-test
else GATE="${1:-}"; fi
fail() { echo "$GATE: FAIL ($1)"; exit 1; }

# Under Bazel $0 is the test wrapper, so the root of the runfiles comes from
# TEST_SRCDIR. Under a hand run it is above scripts/.
if [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
GOO_RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
[ -r "$GOO_RUNTIME" ] || fail "runtime archive not found at $GOO_RUNTIME"
GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
export GOO_RUNTIME
# lanes.goo lives in goostd/.
[ -d "$ROOT/goostd" ] || fail "no goostd/ under $ROOT"
export GOOROOT="${GOOROOT:-$ROOT}"

# ---------------------------------------------------------------------------
# The three gates. Each takes the IR file as $1.
# ---------------------------------------------------------------------------
gate_compose() {
    local ir="$1" sym n total
    for sym in kernel__int64__n4 kernel__int64__n2 kernel__float64__n4; do
        n=$(grep -cE "^define[^{]*@\"?${sym}\"?\(" "$ir")
        if [ "$n" != "1" ]; then fail "$sym: expected exactly 1 define, found $n"; fi
        echo "  PASS $sym defined exactly once"
    done
    total=$(grep -cE "^define[^{]*@\"?kernel__" "$ir")
    if [ "$total" != "3" ]; then
        grep -nE "^define[^{]*@\"?kernel__" "$ir"
        fail "expected exactly 3 kernel__ instance defines total, found $total -- a uniquified duplicate escaped dedup"
    fi
    echo "  PASS exactly 3 kernel__ instance defines total (no uniquified duplicates)"
    if ! grep -qE "call i64 @\"?kernel__int64__n4\"?\(i64 4, i64 10\)" "$ir"; then
        grep -nE "call [a-z0-9]+ @\"?kernel__" "$ir"
        fail "missing call edge: kernel(4, 10) -> kernel__int64__n4"
    fi
    echo "  PASS call edge kernel(4, 10) -> kernel__int64__n4"
    if ! grep -qE "call i64 @\"?kernel__int64__n2\"?\(i64 2, i64 100\)" "$ir"; then
        grep -nE "call [a-z0-9]+ @\"?kernel__" "$ir"
        fail "missing call edge: kernel(2, 100) -> kernel__int64__n2"
    fi
    echo "  PASS call edge kernel(2, 100) -> kernel__int64__n2"
    if ! grep -qE "call i64 @\"?kernel__int64__n2\"?\(i64 %" "$ir"; then
        grep -nE "call [a-z0-9]+ @\"?kernel__" "$ir"
        fail "missing defer/go-thunk register-arg call edge to kernel__int64__n2"
    fi
    echo "  PASS defer/go-thunk register-arg call edge -> kernel__int64__n2"
    local n4_alloca n2_alloca f4_alloca
    n4_alloca=$(awk '/^define i64 @"?kernel__int64__n4"?\(/,/^}/' "$ir" | grep -c "alloca \[4 x i64\]")
    n2_alloca=$(awk '/^define i64 @"?kernel__int64__n2"?\(/,/^}/' "$ir" | grep -c "alloca \[2 x i64\]")
    f4_alloca=$(awk '/^define double @"?kernel__float64__n4"?\(/,/^}/' "$ir" | grep -c "alloca \[4 x double\]")
    if [ "$n4_alloca" -lt 1 ] || [ "$n2_alloca" -lt 1 ] || [ "$f4_alloca" -lt 1 ]; then
        fail "distinct per-instance alloca sizes/types not found: n4=$n4_alloca n2=$n2_alloca f4=$f4_alloca"
    fi
    echo "  PASS distinct alloca sizes/types ([4 x i64], [2 x i64], [4 x double])"
}

gate_monomorphize() {
    local ir="$1" sym n total
    for sym in goo_pkg__lanes__Partition__n2 goo_pkg__lanes__Partition__n4; do
        n=$(grep -cE "^define[^{]*@\"?${sym}\"?\(" "$ir")
        if [ "$n" != "1" ]; then fail "$sym: expected exactly 1 define, found $n"; fi
        echo "  PASS $sym defined exactly once"
    done
    total=$(grep -cE "^define[^{]*@\"?goo_pkg__lanes__Partition__" "$ir")
    if [ "$total" != "2" ]; then
        grep -nE "^define[^{]*@\"?goo_pkg__lanes__Partition__" "$ir"
        fail "expected exactly 2 goo_pkg__lanes__Partition__ instance defines total, found $total -- a uniquified duplicate escaped dedup"
    fi
    echo "  PASS exactly 2 goo_pkg__lanes__Partition__ instance defines total (no uniquified duplicates)"
    if ! grep -qE 'call %Partitioned @"?goo_pkg__lanes__Partition__n2"?\(\{ ptr, i64, i64 \} %[A-Za-z0-9_]+, i64 2\)' "$ir"; then
        grep -nE 'call [^@]+@"?goo_pkg__lanes__Partition__' "$ir"
        fail "missing call edge: Partition(arrayA, 2) -> goo_pkg__lanes__Partition__n2"
    fi
    echo "  PASS call edge Partition(arrayA, 2) -> goo_pkg__lanes__Partition__n2"
    if ! grep -qE 'call %Partitioned @"?goo_pkg__lanes__Partition__n4"?\(\{ ptr, i64, i64 \} %[A-Za-z0-9_]+, i64 4\)' "$ir"; then
        grep -nE 'call [^@]+@"?goo_pkg__lanes__Partition__' "$ir"
        fail "missing call edge: Partition(arrayB, 4) -> goo_pkg__lanes__Partition__n4"
    fi
    echo "  PASS call edge Partition(arrayB, 4) -> goo_pkg__lanes__Partition__n4"
}

gate_kernel() {
    local ir="$1" n vec vb bc fmul body
    n=$(grep -cE '^define[^{]*@"?goo_pkg__lanes__StencilStep__n2(\.[0-9]+)?"?\(' "$ir")
    if [ "$n" != "1" ]; then
        fail "goo_pkg__lanes__StencilStep__n2 family: expected exactly 1 define, found $n -- a .N-suffixed duplicate means LLVM uniquified a double-emission"
    fi
    echo "  PASS goo_pkg__lanes__StencilStep__n2 defined exactly once (family count, catches .N-uniquified duplicates)"
    body="$W/n2_body.ll"
    awk '/^define void @"?goo_pkg__lanes__StencilStep__n2"?\(/,/^}/' "$ir" > "$body"
    vec=$(grep -c "x double>" "$body")
    if [ "$vec" -lt 1 ]; then
        cat "$body"
        fail "SLP evidence: expected >=1 '<N x double>' vector type in the specialized instance body, found $vec"
    fi
    echo "  PASS >=1 '<N x double>' vector type in the body ($vec found -- STRAIGHT-LINE SLP only; loop vectorization is not claimed)"
    # Reported, not asserted: the module holds no loop-vectorized block today,
    # and a hard check would pin the gate red. docs/lanes.md records why.
    vb=$(grep -c "vector.body" "$ir")
    echo "  INFO vector.body blocks in the module: $vb (0 = no LOOP vectorization; SLP above is not the same thing)"
    # Regression guard for arc-17: codegen lowers a bounds check to an inline
    # icmp and a cold goo_bounds_fail edge. A call to the opaque
    # goo_bounds_check would block SLP again.
    bc=$(grep -cE "call .*@goo_bounds_check" "$ir")
    if [ "$bc" -ne 0 ]; then
        fail "goo_bounds_check call sites: expected 0 in the module, found $bc -- the inline bounds-check lowering from arc-17 has regressed"
    fi
    echo "  PASS 0 goo_bounds_check call sites in the module (inline lowering intact)"
    fmul=$(grep -c "fmul double" "$body")
    if [ "$fmul" -lt 5 ]; then
        cat "$body"
        fail "unroll evidence: expected >=5 'fmul double' in the specialized instance body, found $fmul -- the comptime-fold specialization payoff is not real for this kernel shape"
    fi
    echo "  PASS >=5 fmul double in the specialized instance body ($fmul found -- unroll evidence, second witness alongside the vector-type check)"
    if grep -qwE "fast|reassoc|nnan|ninf|nsz|arcp|afn|contract" "$ir"; then
        grep -nwE "fast|reassoc|nnan|ninf|nsz|arcp|afn|contract" "$ir"
        fail "fast-math flags present in the module -- would break the bit-identity contract the golden differentials pin"
    fi
    echo "  PASS no fast-math flags (incl. individual reassoc/contract/... flags) anywhere in the module"
}

# ---------------------------------------------------------------------------
# --self-test
# ---------------------------------------------------------------------------
if [ "$SELF_TEST" -eq 1 ]; then
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/irpin-selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT

    good_ir() {  # good_ir GATE: writes the green IR text of GATE on stdout
        case "$1" in
        comptime-generic-compose-ir-pin) cat <<'IR'
define i64 @kernel__int64__n4(i64 %0, i64 %1) {
  %buf = alloca [4 x i64], align 8
  ret i64 0
}
define i64 @kernel__int64__n2(i64 %0, i64 %1) {
  %buf = alloca [2 x i64], align 8
  ret i64 0
}
define double @kernel__float64__n4(i64 %0, double %1) {
  %buf = alloca [4 x double], align 8
  ret double 0.0
}
define i32 @main() {
  %a = call i64 @kernel__int64__n4(i64 4, i64 10)
  %b = call i64 @kernel__int64__n2(i64 2, i64 100)
  %c = call i64 @kernel__int64__n2(i64 %x, i64 %y)
  ret i32 0
}
IR
        ;;
        lanes-monomorphize-ir-pin) cat <<'IR'
define %Partitioned @goo_pkg__lanes__Partition__n2({ ptr, i64, i64 } %0, i64 %1) {
  ret %Partitioned zeroinitializer
}
define %Partitioned @goo_pkg__lanes__Partition__n4({ ptr, i64, i64 } %0, i64 %1) {
  ret %Partitioned zeroinitializer
}
define i32 @main() {
  %p = call %Partitioned @goo_pkg__lanes__Partition__n2({ ptr, i64, i64 } %a, i64 2)
  %q = call %Partitioned @goo_pkg__lanes__Partition__n4({ ptr, i64, i64 } %b, i64 4)
  ret i32 0
}
IR
        ;;
        lanes-kernel-ir-pin) cat <<'IR'
define void @goo_pkg__lanes__StencilStep__n2(ptr %0, i64 %1, { ptr, i64, i64 } %2) local_unnamed_addr {
  %v = fmul <2 x double> %a, %b
  %s1 = fmul double %c, %d
  %s2 = fmul double %c, %d
  %s3 = fmul double %c, %d
  %s4 = fmul double %c, %d
  %s5 = fmul double %c, %d
  %t = fadd double %s1, %s2
  ret void
}
define i32 @main() {
  ret i32 0
}
IR
        ;;
        esac
    }

    # The stub compiler. $SW/want holds the command line the recipe uses,
    # $SW/ir the text to write, $SW/rc a compile exit code. A command line that
    # differs from the recipe's is a failed compile, so the control goes red.
    cat > "$SW/goo" <<'STUB'
#!/usr/bin/env bash
sw="$(dirname "$0")"
out=; src=; flags=
while [ $# -gt 0 ]; do
    case "$1" in
        -o) out="$2"; shift 2 ;;
        *.goo) src="$1"; shift ;;
        *) flags="$flags $1"; shift ;;
    esac
done
rc="$(cat "$sw/rc")"
if [ "$rc" != "0" ]; then echo "stub: compile failed on purpose" >&2; exit "$rc"; fi
want_src="$(cat "$sw/want_src")"; want_flags="$(cat "$sw/want_flags")"
case "$src" in *"/$want_src") ;; *) echo "stub: wrong source '$src', want '$want_src'" >&2; exit 1 ;; esac
if [ "$flags" != "$want_flags" ]; then echo "stub: wrong flags '$flags', want '$want_flags'" >&2; exit 1; fi
cp "$sw/ir" "$out"
STUB
    chmod +x "$SW/goo"

    set_gate() {  # set_gate GATE: the control for GATE
        G="$1"; echo 0 > "$SW/rc"
        good_ir "$G" > "$SW/ir"
        case "$G" in
            comptime-generic-compose-ir-pin) echo comptime_generic_compose_probe.goo > "$SW/want_src"; echo " --emit-llvm" > "$SW/want_flags" ;;
            lanes-monomorphize-ir-pin)       echo lanes_monomorphize_probe.goo > "$SW/want_src"; echo " --emit-llvm" > "$SW/want_flags" ;;
            lanes-kernel-ir-pin)             echo lanes_stencilstep_r2_probe.goo > "$SW/want_src"; echo " --emit-llvm -O2" > "$SW/want_flags" ;;
        esac
    }
    run() { COMPILER="$SW/goo" "$0" "$G" >"$SW/out.log" 2>&1; }
    # expect_red WHAT MESSAGE: the run is red AND its log names MESSAGE, so a
    # mutation cannot turn red through a check it does not aim at.
    expect_red() {
        if run; then echo "$G --self-test: FAIL (stayed green after: $1)"
            sed 's/^/        /' "$SW/out.log"; exit 1; fi
        if ! grep -qF -- "$2" "$SW/out.log"; then
            echo "$G --self-test: FAIL (red after '$1', but not on '$2')"
            sed 's/^/        /' "$SW/out.log"; exit 1; fi
        echo "    ok: '$1' turns it red on '$2'"
        good_ir "$G" > "$SW/ir"; echo 0 > "$SW/rc"
    }
    mutate() { sed -E "$1" "$SW/ir" > "$SW/ir.new" && mv "$SW/ir.new" "$SW/ir"; }
    append_dup() {  # append_dup SYMBOL: a second define under a .1 suffix
        printf 'define void @"%s.1"() {\n  ret void\n}\n' "$1" >> "$SW/ir"
    }
    control() {
        if run; then echo "    ok: control of $G is GREEN"
        else echo "$G --self-test: FAIL (control already red -- the harness is broken, not the tree)"
             sed 's/^/        /' "$SW/out.log"; exit 1; fi
    }

    set_gate comptime-generic-compose-ir-pin
    control
    echo 7 > "$SW/rc";  expect_red 'a compile that fails' 'compile failed'
    mutate 's/@kernel__int64__n2\(i64 %0/@kernel__int64__n3(i64 %0/'; expect_red 'a missing kernel__int64__n2 define' 'kernel__int64__n2: expected exactly 1 define, found 0'
    mutate 's/@kernel__float64__n4\(i64 %0/@kernel__float64__n5(i64 %0/'; expect_red 'a missing kernel__float64__n4 define' 'kernel__float64__n4: expected exactly 1 define, found 0'
    append_dup kernel__int64__n4; expect_red 'a duplicate define that LLVM renamed to .1' 'expected exactly 3 kernel__ instance defines total, found 4'
    mutate 's/\(i64 4, i64 10\)/(i64 5, i64 10)/'; expect_red 'a call edge kernel(4, 10) with another value' 'missing call edge: kernel(4, 10)'
    mutate 's/\(i64 2, i64 100\)/(i64 3, i64 100)/'; expect_red 'a call edge kernel(2, 100) with another value' 'missing call edge: kernel(2, 100)'
    mutate 's/\(i64 %x, i64 %y\)/(i64 7, i64 %y)/'; expect_red 'no register-argument call edge' 'register-arg call edge'
    mutate 's/alloca \[4 x i64\]/alloca [5 x i64]/'; expect_red 'a wrong alloca in the n4 instance' 'alloca sizes/types not found: n4=0 n2=1 f4=1'
    mutate 's/alloca \[2 x i64\]/alloca [3 x i64]/'; expect_red 'a wrong alloca in the n2 instance' 'alloca sizes/types not found: n4=1 n2=0 f4=1'
    mutate 's/alloca \[4 x double\]/alloca [4 x float]/'; expect_red 'a wrong alloca in the float64 instance' 'alloca sizes/types not found: n4=1 n2=1 f4=0'
    echo "$G --self-test: PASS"

    set_gate lanes-monomorphize-ir-pin
    control
    echo 7 > "$SW/rc";  expect_red 'a compile that fails' 'compile failed'
    mutate 's/Partition__n2\(\{ ptr, i64, i64 \} %0/Partition__n3({ ptr, i64, i64 } %0/'; expect_red 'a missing Partition__n2 define' 'Partition__n2: expected exactly 1 define, found 0'
    mutate 's/Partition__n4\(\{ ptr, i64, i64 \} %0/Partition__n5({ ptr, i64, i64 } %0/'; expect_red 'a missing Partition__n4 define' 'Partition__n4: expected exactly 1 define, found 0'
    append_dup goo_pkg__lanes__Partition__n2; expect_red 'a duplicate define that LLVM renamed to .1' 'expected exactly 2 goo_pkg__lanes__Partition__ instance defines total, found 3'
    mutate 's/(\{ ptr, i64, i64 \} %a), i64 2\)/\1, i64 3)/'; expect_red 'a call edge Partition(arrayA, 2) with another count' 'missing call edge: Partition(arrayA, 2)'
    mutate 's/(\{ ptr, i64, i64 \} %b), i64 4\)/\1, i64 5)/'; expect_red 'a call edge Partition(arrayB, 4) with another count' 'missing call edge: Partition(arrayB, 4)'
    mutate 's/Partition__n2\(\{ ptr, i64, i64 \} %a/Partition__n4({ ptr, i64, i64 } %a/'; expect_red 'the count-2 call wired to the n4 instance' 'missing call edge: Partition(arrayA, 2)'
    echo "$G --self-test: PASS"

    set_gate lanes-kernel-ir-pin
    control
    echo 7 > "$SW/rc";  expect_red 'a compile that fails' 'compile failed'
    mutate 's/StencilStep__n2\(ptr/StencilStep__n3(ptr/'; expect_red 'a missing StencilStep__n2 define' 'expected exactly 1 define, found 0'
    append_dup goo_pkg__lanes__StencilStep__n2; expect_red 'a duplicate define that LLVM renamed to .1' 'expected exactly 1 define, found 2'
    mutate 's/<2 x double>/double/'; expect_red 'no vector type in the body' 'SLP evidence'
    mutate 's/^  ret i32 0/  call void @goo_bounds_check(i64 %i, i64 %n)\n  ret i32 0/'; expect_red 'a call to the opaque goo_bounds_check' 'goo_bounds_check call sites: expected 0 in the module, found 1'
    mutate '/%s5 = /d'; expect_red 'only four scalar fmul double' 'unroll evidence: expected >=5'
    mutate 's/fadd double/fadd fast double/'; expect_red 'a fast flag' 'fast-math flags present'
    mutate 's/fadd double/fadd reassoc double/'; expect_red 'a reassoc flag' 'fast-math flags present'
    # K4 reports and never asserts: a module with a vector.body block stays green.
    printf 'vector.body:\n' >> "$SW/ir"
    if run; then echo "    ok: a vector.body block is only reported, not asserted"
    else echo "$G --self-test: FAIL (the vector.body report turned red)"; sed 's/^/        /' "$SW/out.log"; exit 1; fi
    echo "$G --self-test: PASS"
    exit 0
fi

# ---------------------------------------------------------------------------
# A real run
# ---------------------------------------------------------------------------
case "$GATE" in
    comptime-generic-compose-ir-pin) SRC="$ROOT/examples/comptime_generic_compose_probe.goo"; FLAGS=(--emit-llvm); CHECK=gate_compose ;;
    lanes-monomorphize-ir-pin)       SRC="$ROOT/examples/lanes_monomorphize_probe.goo";       FLAGS=(--emit-llvm); CHECK=gate_monomorphize ;;
    lanes-kernel-ir-pin)             SRC="$ROOT/examples/lanes_stencilstep_r2_probe.goo";     FLAGS=(--emit-llvm -O2); CHECK=gate_kernel ;;
    *) echo "ir-pin-probe: FAIL (unknown gate '$GATE')"; exit 1 ;;
esac
[ -r "$SRC" ] || fail "source '$SRC' is not readable"
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/irpin.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT

echo "=== $GATE ==="
"$COMPILER" "${FLAGS[@]}" "$SRC" -o "$W/ir.ll" >"$W/ir.err" 2>&1
rc=$?
if [ "$rc" -ne 0 ]; then cat "$W/ir.err"; fail "compile failed (rc=$rc)"; fi
$CHECK "$W/ir.ll"
echo "$GATE: PASS"
