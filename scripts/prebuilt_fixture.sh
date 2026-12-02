#!/usr/bin/env bash
# shellcheck disable=SC2034  # FIXTURE_BIN is read by the sourcing script
# Sourced by the valgrind probes (scripts/arc_*_probe.sh). Not run alone.
#
# A probe that measures a COMPILED program under valgrind has two parts: the
# compile and the measurement. Bazel runs the compile as a build action
# (tools/goo_fixture.bzl) and gives the probe the result, so a compiler change
# that leaves a binary byte-identical leaves the verdict cached. Make has no
# such action, so the probe compiles itself.
#
#   get_fixture_bin KEY OUT SRC MODE [GOOFLAGS...]
#
# KEY names the build. When $PREBUILT_<KEY> names a built binary (Bazel sets
# it, or sets PREBUILT_DIR so that $PREBUILT_DIR/<KEY>.bin is the binary), the
# compile status next to it is checked and FIXTURE_BIN is that
# binary. Otherwise the probe compiles SRC with $COMPILER into OUT.
# MODE is the compile environment: off (GOO_ARC_RELEASE=0), on (the default
# environment) or debug (GOO_ARC_DEBUG=1). BUILD uses the same three words.
#
# Also sets FIXTURE_CERR, the file that holds the compiler's stderr (and, under
# Make, its stdout too: the compile redirects both).
#
# Returns 0 and sets FIXTURE_BIN, or returns 1 after it prints the reason.
# The caller exits: `get_fixture_bin ... || exit 1`.
get_fixture_bin() {
    local key="$1" out="$2" src="$3" mode="$4"
    shift 4
    local var="PREBUILT_$key" prebuilt
    prebuilt="${!var:-}"
    # PREBUILT_DIR names a directory of KEY.bin files (one gate with a glob of
    # fixtures). With it set, a key that has no binary is a FAILURE: the probe
    # must not fall back to a compile and read a stale or missing build as
    # green.
    if [ -z "$prebuilt" ] && [ -n "${PREBUILT_DIR:-}" ]; then
        prebuilt="$PREBUILT_DIR/$key.bin"
        if [ ! -e "$prebuilt" ]; then
            echo "  FAIL (no prebuilt binary $prebuilt for $key)"
            return 1
        fi
    fi
    FIXTURE_BIN=""
    FIXTURE_CERR=""
    if [ -n "$prebuilt" ]; then
        local stem="${prebuilt%.bin}" rc
        if [ ! -r "$stem.compile_exit" ]; then
            echo "  FAIL (no compile status next to $prebuilt)"
            return 1
        fi
        rc="$(head -n1 "$stem.compile_exit")"
        if [ "$rc" != 0 ]; then
            echo "  FAIL (compile $key, exit $rc)"
            cat "$stem.compile_stderr"
            return 1
        fi
        if [ ! -s "$prebuilt" ]; then
            echo "  FAIL (compile $key wrote no binary)"
            return 1
        fi
        FIXTURE_BIN="$prebuilt"
        FIXTURE_CERR="$stem.compile_stderr"
        return 0
    fi
    [ -x "${COMPILER:-}" ] || { echo "  FAIL (no compiler for $key: COMPILER='${COMPILER:-}')"; return 1; }
    local envs=()
    case "$mode" in
        off)   envs=(GOO_ARC_RELEASE=0) ;;
        debug) envs=(GOO_ARC_DEBUG=1) ;;
        on)    ;;
        *) echo "  FAIL (get_fixture_bin: unknown mode '$mode')"; return 1 ;;
    esac
    # -u first: the ARC kill switch in the caller's environment would turn
    # release off, and a probe built that way would measure nothing.
    if ! env -u GOO_ARC_RELEASE ${envs[@]+"${envs[@]}"} "$COMPILER" "$@" -o "$out" "$src" > "$out.cerr" 2>&1; then
        echo "  FAIL (compile $key, mode $mode)"
        cat "$out.cerr"
        return 1
    fi
    FIXTURE_BIN="$out"
    FIXTURE_CERR="$out.cerr"
    return 0
}

# TEETH: scripts/arena_valgrind_probe.sh

# --- helpers for the --self-test of the three valgrind probes ---------------
# arena_valgrind_probe.sh, arc_loop_carried_probe.sh and arc_release_probe.sh
# each run their own assertions against C programs with a KNOWN result, before
# the real fixtures. A probe that has only ever passed has not shown it can go
# red (scripts/probe_teeth_probe.sh).

# make_fakes DIR: DIR/good (clean), DIR/leaky (leaks 100 bytes), DIR/bad (a
# use-after-free read). All print "ok" and nothing else: each fake differs from
# good in ONE property, so a self-test case is red for one reason only and a
# teeth patch that disables that one check turns it green (bad once printed
# the freed byte, and arc-loop-carried's output-diff check hid its teeth).
# The volatile local is what keeps the freed read: no C compiler may drop it.
# $CC_PROBE may carry a launcher word, so it stays unquoted.
make_fakes() {
    local d="$1" cc="${CC_PROBE:-cc}"
    cat > "$d/good.c" <<'C'
#include <stdio.h>
#include <stdlib.h>
int main(void) { char *p = malloc(100); p[0] = 'o'; free(p); puts("ok"); return 0; }
C
    cat > "$d/leaky.c" <<'C'
#include <stdio.h>
#include <stdlib.h>
static char *keep;
int main(void) { keep = malloc(100); keep[0] = 'o'; keep = NULL; puts("ok"); return 0; }
C
    cat > "$d/bad.c" <<'C'
#include <stdio.h>
#include <stdlib.h>
int main(void) { volatile char *p = malloc(100); p[0] = 'o'; free((void *)p); volatile char c = p[0]; (void)c; puts("ok"); return 0; }
C
    local n
    for n in good leaky bad; do
        # shellcheck disable=SC2086
        $cc -O0 -o "$d/$n" "$d/$n.c" || { echo "self-test: FAIL (cannot compile the $n control with $cc)"; return 1; }
    done
}

# fake_build STEM BIN: lay out BIN as a successful build STEM.bin.
fake_build() {
    cp "$2" "$1.bin" && printf '0\n' > "$1.compile_exit" && : > "$1.compile_stderr"
}
