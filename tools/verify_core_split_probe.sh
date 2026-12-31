#!/usr/bin/env bash
# verify-core-split-probe: each verify-core gate is in exactly ONE half.
#
# `make verify-core` runs two halves: `bazel test //:verify_core` and the Make
# prerequisite list VERIFY_MAKE_DEPS. A gate in both runs twice. A gate in
# neither is never run, and verify-core stays green without it. Two family PRs
# that move in parallel both edit //:verify_core and VERIFY_MAKE_DEPS, and a
# text merge can drop a line, so a person cannot be the check (Review Focus 5).
#
# The universe is tools/families.tsv plus VERIFY_CORE_DEPS. A gate is in the
# Bazel half when its row has a bazel_target AND a red_control (ruling R2). It
# is in the Make half when it is in VERIFY_MAKE_DEPS. The probe also requires:
#   - every table row that is NOT migrated is in VERIFY_MAKE_DEPS, unless it is a
#     heavy gate (HEAVY_DEPS): the table, not VERIFY_CORE_DEPS, is the universe,
#     so a merge that drops a gate from VERIFY_ALL_DEPS cannot hide it;
#   - //:verify_core is not empty (an empty test_suite holds every test of the
#     root package, and `bazel test` of a package with none exits 4);
#   - the tests of //:verify_core equal the migrated targets of the table.
#
# Usage: tools/verify_core_split_probe.sh [--self-test]
# Environment (the self-test uses the VSP_* files instead of make and bazel):
#   FAMILIES_TSV        the gate table (default: tools/families.tsv)
#   VSP_CORE_DEPS       a file: VERIFY_CORE_DEPS, one gate for each line
#   VSP_MAKE_DEPS       a file: VERIFY_MAKE_DEPS, one gate for each line
#   VSP_HEAVY_DEPS      a file: HEAVY_DEPS, one gate for each line (optional)
#   VSP_SUITE_TESTS     a file: tests(//:verify_core), one label for each line
#   VSP_MAKE_DB         a file: the output of `make -qp verify-core` (the self-test)
#   BAZEL               the bazel command (default: bazel; the wrapper's flags break query)
# Exit: 0 pass, 1 a violation, 2 the tool failed or a list is empty.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"

# ---------------------------------------------------------------------------
# The check, on three lists plus the table.
# ---------------------------------------------------------------------------
check_split() {  # $1 table, $2 core list, $3 make list, $4 suite list, $5 heavy list (optional)
    local tsv="$1" core="$2" make_deps="$3" suite="$4" heavy="${5:-/dev/null}" rc=0 g in_make in_bazel row
    local bazel_gates bazel_targets x total

    for x in "$tsv" "$core" "$make_deps"; do
        if [ ! -r "$x" ]; then
            echo "verify-core-split-probe: TOOL FAILURE cannot read $x" >&2
            return 2
        fi
    done
    if ! grep -q . "$core"; then
        echo "verify-core-split-probe: TOOL FAILURE the VERIFY_CORE_DEPS list is empty" >&2
        return 2
    fi

    bazel_gates="$(awk -F'\t' '$1 != "gate" && $3 != "-" && $4 != "-" {print $1}' "$tsv" | LC_ALL=C sort -u)"
    bazel_targets="$(awk -F'\t' '$1 != "gate" && $3 != "-" && $4 != "-" {print $3}' "$tsv" | LC_ALL=C sort -u)"

    while IFS= read -r g; do
        [ -n "$g" ] || continue
        in_make=0
        in_bazel=0
        grep -qxF -- "$g" "$make_deps" && in_make=1
        grep -qxF -- "$g" <<<"$bazel_gates" && in_bazel=1
        if [ "$in_make" -eq 1 ] && [ "$in_bazel" -eq 1 ]; then
            echo "verify-core-split-probe: FAIL $g is in BOTH halves (VERIFY_MAKE_DEPS and a migrated row of the table)"
            rc=1
        elif [ "$in_make" -eq 0 ] && [ "$in_bazel" -eq 0 ]; then
            echo "verify-core-split-probe: FAIL $g is in NEITHER half (not in VERIFY_MAKE_DEPS, and its row has no bazel_target and red_control)"
            rc=1
        fi
    done <"$core"

    # The table is a second universe. A merge can drop a gate from
    # VERIFY_ALL_DEPS while its row stays unmigrated: the loop above never sees
    # it, and no half runs it.
    while IFS= read -r g; do
        [ -n "$g" ] || continue
        grep -qxF -- "$g" <<<"$bazel_gates" && continue
        grep -qxF -- "$g" "$heavy" && continue
        grep -qxF -- "$g" "$make_deps" ||
            { echo "verify-core-split-probe: FAIL $g has an unmigrated row in the table but is not in VERIFY_MAKE_DEPS (dropped from VERIFY_ALL_DEPS?)"; rc=1; }
    done < <(awk -F'\t' '$1 != "gate" && $1 != "" {print $1}' "$tsv" | LC_ALL=C sort -u)

    # A migrated gate need not be in VERIFY_CORE_DEPS: its Make recipe is
    # deleted (ruling R5), and the table row is then the only record of it. It
    # must not be in VERIFY_MAKE_DEPS too (checked above, as "BOTH halves").
    total="$(grep -c . "$core")"
    while IFS= read -r g; do
        [ -n "$g" ] || continue
        grep -qxF -- "$g" "$core" || total=$((total + 1))
    done <<<"$bazel_gates"

    if [ ! -r "$suite" ] || ! grep -q . "$suite"; then
        echo "verify-core-split-probe: FAIL //:verify_core holds no test (bazel test exits 4 on it)"
        return 1
    fi
    while IFS= read -r row; do
        [ -n "$row" ] || continue
        grep -qxF -- "$row" "$suite" ||
            { echo "verify-core-split-probe: FAIL $row is migrated in the table but is not in //:verify_core"; rc=1; }
    done <<<"$bazel_targets"
    while IFS= read -r row; do
        [ -n "$row" ] || continue
        grep -qxF -- "$row" <<<"$bazel_targets" ||
            { echo "verify-core-split-probe: FAIL $row is in //:verify_core but has no migrated row in the table"; rc=1; }
    done <"$suite"

    if [ "$rc" -eq 0 ]; then
        echo "verify-core-split-probe: PASS $total gates, $(grep -c . <<<"$bazel_gates") in the Bazel half, $(grep -c . "$make_deps") in the Make half"
    fi
    return "$rc"
}

# check_recipe DB MAKE_LIST: the verify-core recipe runs BOTH halves. DB is the
# output of `make -qp verify-core` (the database; no recipe runs). Without this
# a merge could drop `verify-core-bazel` from the recipe and every list check
# above would still pass.
check_recipe() {
    local db="$1" make_deps="$2" rc=0 line rule ran v g
    if [ ! -r "$db" ] || ! grep -q '^verify-core:' "$db"; then
        echo "verify-core-split-probe: TOOL FAILURE the make database has no verify-core rule" >&2
        return 2
    fi
    line="$(grep -E '^verify-core:[[:space:]]*[^=]*$' "$db" | head -1)"
    for g in verify-core-bazel verify-core-make; do
        grep -qE "(^|[[:space:]])$g([[:space:]]|\$)" <<<"$line" ||
            { echo "verify-core-split-probe: FAIL the verify-core recipe does not list $g"; rc=1; }
    done
    # The recipe names the suite, or the variable whose default is the suite.
    rule="$(awk '/^verify-core-bazel:/ {f=1; next} f && /^$/ {exit} f' "$db")"
    if grep -qF -- '$(VERIFY_BAZEL_TARGETS)' <<<"$rule"; then
        rule="$(sed -n 's/^VERIFY_BAZEL_TARGETS[[:space:]]*:\{0,1\}=[[:space:]]*//p' "$db")"
    fi
    grep -qE '(^|[[:space:]])//:verify_core([[:space:]]|$)' <<<"$rule" ||
        { echo "verify-core-split-probe: FAIL the verify-core-bazel recipe does not run //:verify_core"; rc=1; }
    # A gate is run by verify-core-make when it is a prerequisite of the rule,
    # or when it is in VERIFY_MAKE_PARALLEL or VERIFY_MAKE_SERIAL and the recipe
    # names that variable. The recipe runs the two lists in two sub-makes (the
    # three mutation harnesses in parallel, the rest in sequence). A database
    # prints a recipe unexpanded, so the variable is read from its own line.
    line="$(grep -E '^verify-core-make:' "$db" | head -1)"
    rule="$(awk '/^verify-core-make:/ {f=1} f && /^$/ {exit} f' "$db")"
    ran=""
    for v in VERIFY_MAKE_PARALLEL VERIFY_MAKE_SERIAL; do
        grep -qF -- "\$($v)" <<<"$rule" || continue
        ran="$ran $(sed -n "s/^$v[[:space:]]*:\{0,1\}=[[:space:]]*//p" "$db" | head -1)"
    done
    while IFS= read -r g; do
        [ -n "$g" ] || continue
        grep -qE "(^|[[:space:]])$g([[:space:]]|\$)" <<<"$line $ran" ||
            { echo "verify-core-split-probe: FAIL verify-core-make does not run $g"; rc=1; }
    done <"$make_deps"
    return "$rc"
}

# ---------------------------------------------------------------------------
# --self-test: lists in a scratch directory. No make, no bazel, no machine state.
# ---------------------------------------------------------------------------
self_test() {
    local rc=0 status
    S="$(mktemp -d)"  # global: the EXIT trap runs after this function returns
    trap 'rm -rf "$S"' EXIT
    export PATH=/usr/bin:/bin
    echo "=== verify-core-split-probe --self-test ==="

    # world: g1 migrated, g2 and g3 in the Make half, a good suite.
    world() {
        printf 'gate\tfamily\tbazel_target\tred_control\n' >"$S/tsv"
        printf 'g1\tf\t//t:g1\ttools/teeth/f/g1.sh\ng2\tf\t-\t-\ng3\tg\t//t:g3\t-\n' >>"$S/tsv"
        printf 'g1\ng2\ng3\n' >"$S/core"
        printf 'g2\ng3\n' >"$S/make"
        printf '//t:g1\n' >"$S/suite"
    }
    expect() {  # name want_exit pattern
        local out
        out="$(check_split "$S/tsv" "$S/core" "$S/make" "$S/suite" 2>&1)"
        status=$?
        if [ "$status" -ne "$2" ] || ! grep -qE -- "$3" <<<"$out"; then
            echo "  CASE FAILED: $1 (exit $status, wanted $2, pattern /$3/)"
            printf '%s\n' "$out" | sed 's/^/      /'
            rc=1
            return
        fi
        echo "  ok: $1"
    }

    world
    expect "each gate in exactly one half -> PASS" 0 'PASS 3 gates, 1 in the Bazel half, 2 in the Make half'

    world
    printf 'g1\ng2\ng3\n' >"$S/make"
    expect "a gate in both halves -> FAIL" 1 'FAIL g1 is in BOTH halves'

    world
    printf 'g3\n' >"$S/make"
    expect "a gate in neither half -> FAIL" 1 'FAIL g2 is in NEITHER half'

    world
    : >"$S/core"
    expect "an empty gate list -> exit 2" 2 'list is empty'

    world
    : >"$S/suite"
    expect "an empty //:verify_core -> FAIL" 1 'holds no test'

    world
    printf '//t:g1\n//t:extra\n' >"$S/suite"
    expect "a suite test with no table row -> FAIL" 1 'extra is in //:verify_core but has no migrated row'

    world
    printf '//t:other\n' >"$S/suite"
    expect "a migrated target missing from the suite -> FAIL" 1 'g1 is migrated in the table but is not in //:verify_core'

    world
    printf 'g1\ng2\n' >"$S/core"
    printf 'g2\ng3\n' >"$S/make"
    printf 'g1\tf\t//t:g1\ttools/teeth/f/g1.sh\ng9\tf\t//t:g9\tx\n' >>"$S/tsv"
    printf '//t:g1\n//t:g9\n' >"$S/suite"
    expect "a migrated gate whose Make recipe is deleted -> PASS" 0 'PASS 3 gates, 2 in the Bazel half, 2 in the Make half'

    world
    printf 'g1\ng3\n' >"$S/core"
    printf 'g3\n' >"$S/make"
    expect "a merge drops an unmigrated gate from VERIFY_ALL_DEPS -> FAIL naming it" 1 'FAIL g2 has an unmigrated row in the table but is not in VERIFY_MAKE_DEPS'

    world
    printf 'g1\ng3\n' >"$S/core"
    printf 'g3\n' >"$S/make"
    printf 'g2\n' >"$S/heavy"
    out="$(check_split "$S/tsv" "$S/core" "$S/make" "$S/suite" "$S/heavy" 2>&1)"
    status=$?
    if [ "$status" -ne 0 ]; then
        echo "  CASE FAILED: a heavy gate outside the Make half -> PASS (exit $status)"
        printf '%s\n' "$out" | sed 's/^/      /'
        rc=1
    else
        echo "  ok: a heavy gate outside the Make half -> PASS"
    fi

    # The recipe check, on a fabricated make database.
    db() {  # name: bazel-line  make-line  recipe-line
        {
            printf 'verify-core: GOO_PROBE_NO_SKIP = 1\n'
            printf 'verify-core: %s\n' "$1"
            printf 'verify-core-bazel:\n#  Phony target\n#  recipe to execute (from Makefile, line 1):\n%s\n\n' "$3"
            printf 'verify-core-make: %s\n\n' "$2"
        } >"$S/db"
    }
    expect_recipe() {  # name want_exit pattern
        local out
        out="$(check_recipe "$S/db" "$S/make" 2>&1)"
        status=$?
        if [ "$status" -ne "$2" ] || ! grep -qE -- "$3" <<<"$out"; then
            echo "  CASE FAILED: $1 (exit $status, wanted $2, pattern /$3/)"
            printf '%s\n' "$out" | sed 's/^/      /'
            rc=1
            return
        fi
        echo "  ok: $1"
    }
    world
    db 'verify-core-bazel verify-core-make' 'g2 g3' '	@tools/bazel_local.sh test //:verify_core'
    expect_recipe "a recipe with both halves -> PASS" 0 '^$'
    db 'verify-core-make' 'g2 g3' '	@tools/bazel_local.sh test //:verify_core'
    expect_recipe "a recipe without verify-core-bazel -> FAIL" 1 'does not list verify-core-bazel'
    db 'verify-core-bazel' 'g2 g3' '	@tools/bazel_local.sh test //:verify_core'
    expect_recipe "a recipe without verify-core-make -> FAIL" 1 'does not list verify-core-make'
    db 'verify-core-bazel verify-core-make' 'g2 g3' '	@true'
    expect_recipe "a bazel recipe that runs no suite -> FAIL" 1 'does not run //:verify_core'
    db 'verify-core-bazel verify-core-make' 'g2' '	@tools/bazel_local.sh test //:verify_core'
    expect_recipe "a make half that drops a gate -> FAIL" 1 'verify-core-make does not run g3'
    # The recipe names a variable, because a CI job gives a part of the suite there.
    local by_var='	@tools/bazel_local.sh test $(VERIFY_BAZEL_TARGETS) --config=hermetic'
    db 'verify-core-bazel verify-core-make' 'g2 g3' "$by_var"
    echo 'VERIFY_BAZEL_TARGETS := //:verify_core' >>"$S/db"
    expect_recipe "a bazel recipe that names the suite in a variable -> PASS" 0 '^$'
    db 'verify-core-bazel verify-core-make' 'g2 g3' "$by_var"
    echo 'VERIFY_BAZEL_TARGETS := //:verify_core_part' >>"$S/db"
    expect_recipe "a variable with another suite -> FAIL" 1 'does not run //:verify_core'
    db 'verify-core-bazel verify-core-make' 'g2 g3' "$by_var"
    expect_recipe "a variable with no value -> FAIL" 1 'does not run //:verify_core'
    db 'verify-core-bazel verify-core-make' 'g2 g3' '	@true'
    echo 'VERIFY_BAZEL_TARGETS := //:verify_core' >>"$S/db"
    expect_recipe "a variable that the recipe does not name -> FAIL" 1 'does not run //:verify_core'
    # The two-list recipe: the gates are in variables, and the recipe names them.
    dbv() {  # name: parallel-list serial-list recipe-text
        {
            printf 'VERIFY_MAKE_PARALLEL := %s\nVERIFY_MAKE_SERIAL := %s\n' "$1" "$2"
            printf 'verify-core: verify-core-bazel verify-core-make\n'
            printf 'verify-core-bazel:\n\t@tools/bazel_local.sh test //:verify_core\n\n'
            printf 'verify-core-make:\n#  recipe to execute (from Makefile, line 1):\n%s\n\n' "$3"
        } >"$S/db"
    }
    dbv 'g2' 'g3' '	@$(MAKE) -j3 $(VERIFY_MAKE_PARALLEL); $(MAKE) $(VERIFY_MAKE_SERIAL)'
    expect_recipe "a recipe that runs both lists -> PASS" 0 '^$'
    dbv 'g2' '' '	@$(MAKE) -j3 $(VERIFY_MAKE_PARALLEL); $(MAKE) $(VERIFY_MAKE_SERIAL)'
    expect_recipe "a serial list that drops a gate -> FAIL" 1 'verify-core-make does not run g3'
    dbv 'g2' 'g3' '	@$(MAKE) $(VERIFY_MAKE_SERIAL)'
    expect_recipe "a recipe that never names the parallel list -> FAIL" 1 'verify-core-make does not run g2'
    : >"$S/db"
    expect_recipe "an empty database -> exit 2" 2 'no verify-core rule'

    echo
    if [ "$rc" -eq 0 ]; then
        echo "verify-core-split-probe --self-test: TEETH CONFIRMED"
    else
        echo "verify-core-split-probe --self-test: TEETH MISSING"
    fi
    return "$rc"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

# ---------------------------------------------------------------------------
# The real run: ask make and bazel for the three lists.
# ---------------------------------------------------------------------------
ROOT="$(cd "$HERE/.." && pwd)"
cd "$ROOT" || exit 2
FAMILIES_TSV="${FAMILIES_TSV:-$ROOT/tools/families.tsv}"
# Plain bazel, not tools/bazel_local.sh: the wrapper adds --test_env and
# --action_env, which `bazel query` rejects (measured 2026-12-01: "Unrecognized
# option"). A query takes no build flags, so it needs no host fingerprint and
# cannot start a second analysis or restart the server.
BAZEL="${BAZEL:-bazel}"

W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT

# make_var NAME: the value of a Makefile variable, one word for each line. The
# Makefile prints its own lines while it loads (the LLVM version), so the value
# carries a marker, and only the marked line is read.
make_var() {
    local out
    out="$(make -s --no-print-directory --eval '.PHONY: _vsp_print
_vsp_print: ; @echo VSP_VALUE: $('"$1"')' _vsp_print)" || return 2
    printf '%s\n' "$out" | sed -n 's/^VSP_VALUE: //p' | tr -s '[:space:]' '\n' | grep . | LC_ALL=C sort -u
}

if [ -n "${VSP_CORE_DEPS:-}" ]; then
    core="$VSP_CORE_DEPS"
else
    make_var VERIFY_CORE_DEPS >"$W/core" || { echo "verify-core-split-probe: TOOL FAILURE make could not print VERIFY_CORE_DEPS" >&2; exit 2; }
    core="$W/core"
fi
if [ -n "${VSP_MAKE_DEPS:-}" ]; then
    make_deps="$VSP_MAKE_DEPS"
else
    make_var VERIFY_MAKE_DEPS >"$W/make" || { echo "verify-core-split-probe: TOOL FAILURE make could not print VERIFY_MAKE_DEPS" >&2; exit 2; }
    make_deps="$W/make"
fi
if [ -n "${VSP_SUITE_TESTS:-}" ]; then
    suite="$VSP_SUITE_TESTS"
else
    # The status of the query is read before anything else touches it. An empty
    # suite makes `tests()` print nothing and exit 0, which check_split reports.
    # labels(tests, ...) is the DIRECT member list. tests(...) would expand a
    # member that is itself a test_suite (asi_gocompat_probe, 11 cases) into
    # leaf tests that have no row of their own.
    "$BAZEL" query 'labels(tests, //:verify_core)' --output label >"$W/suite" 2>"$W/suite.err"
    qrc=$?
    if [ "$qrc" -ne 0 ]; then
        echo "verify-core-split-probe: TOOL FAILURE bazel query exited $qrc" >&2
        sed 's/^/    /' "$W/suite.err" >&2
        exit 2
    fi
    suite="$W/suite"
fi

if [ -n "${VSP_HEAVY_DEPS:-}" ]; then
    heavy="$VSP_HEAVY_DEPS"
else
    make_var HEAVY_DEPS >"$W/heavy" || { echo "verify-core-split-probe: TOOL FAILURE make could not print HEAVY_DEPS" >&2; exit 2; }
    heavy="$W/heavy"
fi

check_split "$FAMILIES_TSV" "$core" "$make_deps" "$suite" "$heavy"
split_rc=$?
if [ -n "${VSP_MAKE_DB:-}" ]; then
    db="$VSP_MAKE_DB"
else
    # -q exits 1 when a target is out of date, so the status is not read. The
    # content is: check_recipe fails on a database without the verify-core rule.
    make -qp verify-core >"$W/db" 2>/dev/null
    db="$W/db"
fi
check_recipe "$db" "$make_deps"
recipe_rc=$?
[ "$split_rc" -ge "$recipe_rc" ] && exit "$split_rc"
exit "$recipe_rc"
