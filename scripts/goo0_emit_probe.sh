#!/usr/bin/env bash
# goo0-emitter-probe: the Goo-0 stage-1 emitter's gate (ADR 0008; the plan is
# docs/superpowers/plans/2026-12-14-goo0-emitter-plan.md).
#
# Go has no reference for code generation, so each program in
# tests/goo0/run/ is held to two verdicts at -O0 and at -O2:
#
#  1. THE EXPECTED RESULT. The program's stdout, stderr and exit code equal
#     the committed NAME.stdout, NAME.stderr and NAME.exit (an absent file
#     means empty output, or exit 0). This keeps two wrong compilers that
#     agree from passing.
#  2. BIN/GOO'S BUILD. bin/goo (GOO_ARC_RELEASE=0) builds the same program,
#     and its stdout, stderr and exit code equal stage 1's.
#
# Stage 1's build is `stage1 emit NAME.goo`, then clang at the level under
# test, then the gcc link bin/goo uses (backend_link.c: -no-pie, the runtime
# archive, -lm -lpthread). -O2 catches IR that works only unoptimised.
# Stage 1 itself is built as scripts/goo0_stage1_probe.sh builds it.
#
# --self-test proves each verdict can go red: a stage 1 whose output differs
# from the expected one (even when bin/goo agrees with it), one that differs
# from bin/goo, one that differs only at -O2, one whose stderr differs, one
# that does not build, and an empty program list each fail.
#
# Environment: COMPILER and GOO_RUNTIME (goo_script_probe), HERMETIC_CLANG
# (the pinned clang).

set -u

PROBE="goo0-emitter-probe"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

RUN="tests/goo0/run"
MIN_PROGRAMS=11

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo0emit.XXXXXX")"
trap 'rm -rf "$W"' EXIT

# run BIN PREFIX: runs BIN, keeping its stdout, stderr and exit code.
run() {
    "$1" > "$2.out" 2> "$2.err"
    echo $? > "$2.rc"
}

# expected F PREFIX: F's committed result, in run's form.
expected() {
    local base="${1%.goo}"
    if [ -f "$base.stdout" ]; then cp "$base.stdout" "$2.out"; else : > "$2.out"; fi
    if [ -f "$base.stderr" ]; then cp "$base.stderr" "$2.err"; else : > "$2.err"; fi
    if [ -f "$base.exit" ]; then cat "$base.exit" > "$2.rc"; else echo 0 > "$2.rc"; fi
}

# same A B WHAT: the two results agree on stdout, stderr and exit code.
same() {
    local part
    for part in rc out err; do
        if ! cmp -s "$1.$part" "$2.$part"; then
            echo "    $3: the $part differs"
            diff "$1.$part" "$2.$part" | head -6
            return 1
        fi
    done
}

# check_programs DIR MIN STAGE1_BUILD REF_BUILD: every DIR/*.goo meets both
# verdicts at -O0 and -O2. A build is a command: BUILD FILE LEVEL OUT.
check_programs() {
    local dir="$1" min="$2" s1="$3" ref="$4" n=0 f O
    for f in "$dir"/*.goo; do
        [ -f "$f" ] || continue
        expected "$f" "$W/want"
        for O in 0 2; do
            "$s1" "$f" "$O" "$W/s1bin" > "$W/build.log" 2>&1 \
                || { cat "$W/build.log"; echo "    stage 1 did not build $f at -O$O"; return 1; }
            run "$W/s1bin" "$W/s1"
            same "$W/want" "$W/s1" "$f at -O$O: stage 1's build against the expected result" || return 1
            "$ref" "$f" "$O" "$W/refbin" > "$W/build.log" 2>&1 \
                || { cat "$W/build.log"; echo "    bin/goo did not build $f at -O$O"; return 1; }
            run "$W/refbin" "$W/ref"
            same "$W/ref" "$W/s1" "$f at -O$O: stage 1's build against bin/goo's" || return 1
        done
        n=$((n + 1))
    done
    [ "$n" -ge "$min" ] || { echo "    only $n programs checked; expected at least $min"; return 1; }
    echo "    ok: $n programs, each with its expected result and bin/goo's, at -O0 and -O2"
}

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    T="$W/t"
    mkdir -p "$T/run"
    printf 'package main\n' > "$T/run/a.goo"
    echo 3 > "$T/run/a.exit"
    # A fake build writes a program that prints $FAKE_OUT and exits with
    # $FAKE_RC, both read when the build runs; at -O2 it uses the _O2 ones.
    fakebuild() {
        local out="$FAKE_OUT" rc="$FAKE_RC" err="$FAKE_ERR"
        if [ "$2" = 2 ]; then out="$FAKE_OUT_O2"; rc="$FAKE_RC_O2"; fi
        [ "$FAKE_BUILD_OK" = 1 ] || return 1
        printf '#!/usr/bin/env bash\nprintf "%%s" "%s"\nprintf "%%s" "%s" >&2\nexit %s\n' "$out" "$err" "$rc" > "$3"
        chmod +x "$3"
    }
    refbuild() {
        printf '#!/usr/bin/env bash\nprintf "%%s" "%s"\nexit %s\n' "$REF_OUT" "$REF_RC" > "$3"
        chmod +x "$3"
    }
    reset() {
        FAKE_OUT=""; FAKE_RC=3; FAKE_OUT_O2=""; FAKE_RC_O2=3; FAKE_ERR=""
        FAKE_BUILD_OK=1; REF_OUT=""; REF_RC=3
    }
    try() { check_programs "$T/run" 1 fakebuild refbuild > /dev/null; }

    reset
    try || { echo "$SELF: FAIL (control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a build with the expected result and bin/goo's passes"
    reset; FAKE_RC=4; FAKE_RC_O2=4; REF_RC=4
    if try; then echo "$SELF: FAIL (a result bin/goo agrees with but the expected one does not passed)"; exit 1; fi
    echo "    ok: a wrong result fails even when bin/goo's agrees with it"
    reset; REF_OUT="x"
    if try; then echo "$SELF: FAIL (a result that differs from bin/goo's passed)"; exit 1; fi
    echo "    ok: a result that differs from bin/goo's fails"
    reset; FAKE_RC_O2=5
    if try; then echo "$SELF: FAIL (a result wrong only at -O2 passed)"; exit 1; fi
    echo "    ok: a result wrong only at -O2 fails"
    reset; FAKE_ERR="panic"
    if try; then echo "$SELF: FAIL (an unexpected stderr passed)"; exit 1; fi
    echo "    ok: an unexpected stderr fails"
    reset; FAKE_BUILD_OK=0
    if try; then echo "$SELF: FAIL (a program stage 1 did not build passed)"; exit 1; fi
    echo "    ok: a program stage 1 does not build fails"
    reset
    mkdir -p "$T/none"
    if check_programs "$T/none" 1 fakebuild refbuild > /dev/null; then
        echo "$SELF: FAIL (an empty program list passed)"; exit 1; fi
    echo "    ok: an empty program list fails"
    echo "$SELF: PASS"
    exit 0
fi

: "${COMPILER:?COMPILER is not set}"
: "${GOO_RUNTIME:?GOO_RUNTIME is not set}"
: "${HERMETIC_CLANG:?HERMETIC_CLANG is not set}"

# ADR 0008: stage 1 runs once and never frees.
GOO_ARC_RELEASE=0 "$COMPILER" -o "$W/stage1" stage1 > "$W/build.log" 2>&1 \
    || { cat "$W/build.log"; fail "the C compiler did not build stage1/"; }

stage1_build() {
    "$W/stage1" emit "$1" > "$W/prog.ll" || return 1
    "$HERMETIC_CLANG" -O"$2" -Wno-override-module -c "$W/prog.ll" -o "$W/prog.o" || return 1
    gcc -no-pie -o "$3" "$W/prog.o" "$GOO_RUNTIME" -lm -lpthread
}

ref_build() {
    GOO_ARC_RELEASE=0 "$COMPILER" -O"$2" -o "$3" "$1"
}

echo "  the programs in $RUN"
check_programs "$RUN" "$MIN_PROGRAMS" stage1_build ref_build || fail "a program in $RUN"
echo "$PROBE: PASS"
