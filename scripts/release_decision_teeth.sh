#!/usr/bin/env bash
# MUTATION-HARNESS: every run of this script IS its own negative control. It
# deletes one condition from the release decision at a time and requires
# a row of the suite to go RED for each; a mutation that stays green is reported
# UNGUARDED and fails the run. There is no --self-test because there is no mode
# in which it does not mutate.
#
# The marker is here because probe-teeth-probe used to match this file on the
# letters "MUTATE" inside the word "UNMUTATED", in a comment on line 153. The
# file had real teeth and the detector had never once seen them.
#
# Does release_decision_test actually catch a missing condition?
#
# The suite passed on its FIRST run, which proves nothing: a test that has never
# failed has not shown it can. This matters more here than anywhere else in the
# ARC leg, because a wrong `RELEASE_OK` frees live memory.
#
# Each mutation DELETES one of the conditions from `decide()` in
# src/types/release_decision.c, or a rule in one of the three files beside it, and
# records which rows notice. A condition whose removal leaves the suite green is
# unguarded, and its rows are decoration.
#
# The mutation direction is UNSAFE on purpose: deleting a condition makes the
# module approve MORE locals, which is the direction that dangles a pointer.
#
# THE TRACKED SOURCE IS NEVER WRITTEN. Earlier versions mutated it in place and
# restored it on every exit path, which was correct only while a human watched
# the run. This script is in verify-core now, so a `kill -9` between the write
# and the restore would leave the mutant on disk, and the NEXT build would
# compile it without a word. Each mutant goes to a scratch file instead, and
# `make ... RELEASE_TEETH_FILE=<file> RELEASE_DECISION_SRC=<mutant>` compiles that
# copy in its place.
#
# Usage: scripts/release_decision_teeth.sh

set -uo pipefail

REPO_ROOT="$(git rev-parse --show-toplevel 2>/dev/null)" || {
    echo "FATAL: not in a git repository" >&2; exit 2; }
cd "$REPO_ROOT" || exit 2

# The files of the release decision, with no directory and no `.c`. Each mutation goes
# to the one file that has its line.
FILES=(release_decision release_bindings release_holders release_ownership)
SRCS=("${FILES[@]/#/src/types/}")
SRCS=("${SRCS[@]/%/.c}")
# verify-core runs this on every invocation, so a work directory per run would
# accumulate without bound. A directory this script created is removed when the
# run is GREEN, and kept when it is not, because the logs are the whole evidence
# for a red verdict. A caller-supplied one is never removed.
if [ -n "${RELEASE_TEETH_WORKDIR:-}" ]; then
    WORK="$RELEASE_TEETH_WORKDIR"
    WORK_IS_OURS=no
else
    WORK="$(mktemp -d)" || { echo "FATAL: could not make a work directory" >&2; exit 2; }
    WORK_IS_OURS=yes
fi
MAKE="${MAKE:-make}"
# A PRIVATE directory for the mutant object and the test binary. The harnesses of
# the Make half run in parallel, so none of them may write the shared teeth directory or the
# repository root. Every nested make gets TEETH_DIR=$TEETH_DIR (R176).
TEETH_DIR="$WORK/teeth"
mkdir -p "$TEETH_DIR" || { echo "FATAL: could not make $TEETH_DIR" >&2; exit 2; }
BIN="$TEETH_DIR/release_decision_teeth_test"
TEETH_OBJS=("${FILES[@]/#/$TEETH_DIR/}")
TEETH_OBJS=("${TEETH_OBJS[@]/%/.o}")

# A FATAL exit keeps the work directory, so it must also say where it is. Every
# red path names its evidence; the reader should never have to hunt for it.
die() {
    printf 'FATAL: %s\n' "$*" >&2
    [ -d "${WORK:-}" ] && printf 'mutants and build/run logs kept in %s\n' "$WORK" >&2
    exit 2
}

# The property that replaced the restore: this script must leave the tracked
# source byte-identical. Asserted rather than assumed, because the whole design
# rests on it and a future edit could quietly reintroduce an in-place write.
for src in "${SRCS[@]}"; do
    [ -f "$src" ] || die "$src not found"
done
SRC_BEFORE="$(sha256sum -- "${SRCS[@]}")" || die "could not checksum ${SRCS[*]}"

assert_src_untouched() {
    local now
    now="$(sha256sum -- "${SRCS[@]}")" || die "could not re-checksum ${SRCS[*]}"
    [ "$now" = "$SRC_BEFORE" ] || die "A SOURCE WAS MODIFIED (${SRCS[*]}) -- $1"
}

# Each entry: label <TAB> the exact line to find <TAB> OPTIONAL replacement.
# With no third field the line is DELETED. With one, it is REPLACED, which is
# the only way to disable a rule whose line opens a braced block -- deleting
# such a line does not compile, and an INCONCLUSIVE-build reads almost like an
# unguarded condition.
MUTATIONS=(
"cond1-escapes	    if (escapes_uncounted(le, fn, r->name)) return RELEASE_NO_ESCAPES;"
# CONDITION 1 PERMITS EXACTLY ONE REASON. Widening the mask to GO_ARG releases a
# local that a goroutine's function keeps. Row 134.
"cond1-go-arg	    return (local_escape_local_reasons(le, fn, name) & ~ESCAPE_REASON_GO_SHARED)	    return (local_escape_local_reasons(le, fn, name) & ~(ESCAPE_REASON_GO_SHARED | ESCAPE_REASON_GO_ARG))"
# THE ELEMENTS OF AN ARRAY THAT A GOROUTINE READS have no count. Elem row 30.
"go-elems	                             && !goroutine_may_hold(le, name, nm)	                             && !(goroutine_may_hold(le, name, nm) && false)"
# AN ARRAY THAT ANOTHER LOCAL OR A CALLEE CAN WRITE has elements that nobody
# recorded. See mark_shared_elems.
"shared-elems	            bool all_owned = r && !r->elems_shared	            bool all_owned = r && !(r->elems_shared && false)"
# EACH VALUE of a slice variable brings its elements, not only the first (#698).
# Elem rows 50-54, 59 and 60.
"bound-elems	                             && bound_elems_are_owned(&c, pe, nm);	                             && (bound_elems_are_owned(&c, pe, nm) || true);"
# A RANGE VARIABLE IS AN ELEMENT WITH A NAME (#887). Elem rows 64 and 65. The second entry
# costs the release of each slice that a loop reads, row 66. range-value-* and the entries
# after them: a loop over a literal that holds the local, rows 183 to 190.
# number-holds-nothing costs the release of each object with a number that the program read,
# row 191.
"range-element-held	                             && !range_part_is_held(&c, pe, nm)	                             && !(range_part_is_held(&c, pe, nm) && false)"
"range-element-always	            && range_variable_is_held(c, pe, &c->range_sites[i])) {	            && (range_variable_is_held(c, pe, &c->range_sites[i]) || true)) {"
"number-holds-nothing	            if (!v || type_has_no_pointer(v->node_type)) continue;	            if (!v) continue;"
"range-value-held	    return range_rebinds_source(c, name) || range_gives_value(c, pe, name);	    return range_rebinds_source(c, name) || (range_gives_value(c, pe, name) && false);"
"range-value-always	            && range_variable_is_held(c, pe, site)) {	            && (range_variable_is_held(c, pe, site) || true)) {"
"range-contents	        if (!range_reads_contents_of(site->expr, name) && value_holds_local(c, pe, site->expr, name)	        if (value_holds_local(c, pe, site->expr, name)"
"range-key	    const char* const names[] = { site->key_name, site->value_name };	    const char* const names[] = { NULL, site->value_name };"
"range-inner-loop	        held = names[i] && (name_has_alias(c, pe, names[i]) || name_part_is_held(c, pe, names[i]));	        held = names[i] && name_has_alias(c, pe, names[i]);"
"range-visited	    if (site->visited) { return false; }	    if (site->visited) { return true; }"
"range-new-search	        c->range_sites[i].visited = false;	        c->range_sites[i].visited = c->range_sites[i].visited || false;"
# WHICH LOCALS A go CALL HOLDS. A row that reads false loses the retain that
# makes RELEASE_OK safe. Go rows 1 and 3-7.
"go-call-holds	            pf->go_calls[k].held[i] = local_escape_go_call_holds(les, k, slot);	            pf->go_calls[k].held[i] = local_escape_go_call_holds(les, k, slot) && false;"
# Condition 2 opens an `else if` block since condition 7 moved below it, so
# it is relaxed rather than deleted.
"cond2-owned	    } else if (!binding_is_owned((Collected*)c, pe, r->bound_value)) {	    } else if (!binding_is_owned((Collected*)c, pe, r->bound_value) && false) {"
"cond3-arena	    if (r->arena_depth > 0) return RELEASE_NO_ARENA;"
# The FIRST declaration of a name decides nothing about a later one. Row 141.
"arena-any-declaration	    if (ctx->arena_depth > r->arena_depth) { r->arena_depth = ctx->arena_depth; }	    if (r->binding_count == 0) { r->arena_depth = ctx->arena_depth; }"
"cond6-block-escape	        if (r->block_escapes) return RELEASE_NO_BLOCK_ESCAPE;"
# CONDITION 4'S LOOP HALF IS GONE, replaced by the two rules above and below.
# It read `if (r->loop_depth > 0) return RELEASE_NO_LOOP_SCOPE;` and refused
# EVERY local declared in a loop. Deleting that line is no longer an unsafe
# mutation: codegen releases a loop local at iteration end now, so the blanket
# refusal is not what keeps the module sound. The unsafe direction moved to the
# two rules that decide WHICH loop locals qualify, which is what these mutate.
"loop-header	        if (r->loop_header) return RELEASE_NO_LOOP_SCOPE;"
# CONDITION 4'S REBOUND HALF IS GONE, replaced by the two rules below. It read
# `if (r->binding_count > 1) return RELEASE_NO_REBOUND;` and refused EVERY
# rebound local. Deleting that line is no longer an unsafe mutation: codegen
# releases at the STORE now, so the blanket refusal is not what keeps the module
# sound. The unsafe direction moved to the two rules that decide WHICH rebound
# locals qualify, exactly as it did for the loop half before it.
#
# CONDITION 2'. One borrowed value among the recorded ones must refuse the whole
# local, because the store cannot tell the values apart at run time. Row 42.
"values-release-safe	        if (!all_values_release_safe((Collected*)c, pe, r)) return RELEASE_NO_NOT_OWNED;	        if (!all_values_release_safe((Collected*)c, pe, r) && false) return RELEASE_NO_NOT_OWNED;"
# A slot that only held literals and nil slices gets no release, but the array of a
# self-append is not one of the recorded values. Row 174.
"no-memory-append	    if (r->self_appended) { return false; }"
# CONDITION 7, the one nothing else provides. `p := last` holds a second pointer
# without making the value outlive the function, so local_escape reports nothing
# and condition 1 passes. Row 41.
"alias-refusal	        if (has_alias((Collected*)c, pe, r->name)) return RELEASE_NO_ALIASED;	        if (has_alias((Collected*)c, pe, r->name) && false) return RELEASE_NO_ALIASED;"
# CONDITION 7 FOR THE LOCAL ITSELF. `head = &Node{next: head}` makes the new value
# hold the old one. Rows 175 and 176.
"own-literal	                if ((is_composite_value(v) || is_method_value(v)) && value_holds_local(c, pe, v, name)) {	                if ((is_composite_value(v) || is_method_value(v)) && value_holds_local(c, pe, v, name) && false) {"
# CONDITION 7 FOR A SELF-APPENDED LOCAL. This is the guard PR #376 shipped
# without: condition 7 asked only of a local bound more than once, a
# self-append is not a binding, and codegen freed the replaced array under
# `u := xs` and seven other shapes. Restoring the old guard must turn rows
# 81-88 RED.
"self-append-alias	    if (r->binding_count > 1 || r->self_appended || addr_taken) {	    if (r->binding_count > 1 || addr_taken) {"
# THE RANGE TEMPORARY. No record holds it, so has_alias cannot see it, and a
# store in the loop body frees what the loop iterates. Rows 83 and 89.
"range-store	    return range_rebinds_source(c, name) || range_gives_value(c, pe, name);	    return (range_rebinds_source(c, name) && false) || range_gives_value(c, pe, name);"
# CONDITION 8. `set(&xs, v)` writes the caller's v into xs's slot, and no
# record of xs says so. Rows 93-95 (row 96 stays ALIASED: p's record names
# xs, and condition 7 still runs for an address-taken local).
"addr-taken	    if (addr_taken) {	    if (addr_taken && false) {"
"unreadable	    if (c->unreadable) return RELEASE_NO_UNKNOWN;"
# Not in decide(): the SELF-APPEND rule lives in note_assignment. Without it
# `L = append(L, x)` counts as a rebind and row 18 must fail.
#
# THIS ENTRY WAS DEAD FROM PR #274 UNTIL 2026-08-01. That PR gave the rule a
# braced body (note_append_elems), so the one-line form it names stopped
# existing and the script died FATAL here -- before its last mutation, every
# time. Nothing noticed, because this script was not in verify-core. `&& false`
# rather than `if (false)` keeps every name referenced, so the mutant compiles
# without an unused-function warning that could mask the result.
"self-append	    if (plain_assign && is_self_append(name, rhs)) {	    if (plain_assign && is_self_append(name, rhs) && false) {"

# Issue #602: a key that has a NAME is never handed to the map, because the
# owning setter frees a string key at the store. Key rows 2, 6 and 8.
"key-ident-owned	        if (binding_is_owned(c, pe, sites[i])) {	        if ((sites == c->key_sites && sites[i]->type == AST_IDENTIFIER) || binding_is_owned(c, pe, sites[i])) {"

# A callee writes each array that its argument HOLDS: with `w := W{parts: x}`,
# `lend(w)` can put a string of the caller in x. Element rows 45 and 46.
"callee-writes-held	    if (record && !holds_none) {	    if (record && !holds_none && false) {"
)

# The table size is PINNED, in the shape of scripts/grammar-tripwire.sh's
# EXPECTED_SR. This is the #274 defect class, not a style rule: one mutation
# stopped running, and the summary line said exactly what it says when all of
# them run. A gate whose work can shrink to nothing while its verdict holds
# still is not a gate. Change this number in the same commit that adds or
# removes a mutation, and give the reason in the message.
EXPECTED_MUTATIONS=32
[ "${#MUTATIONS[@]}" -eq "$EXPECTED_MUTATIONS" ] \
    || die "mutation table holds ${#MUTATIONS[@]} entries, expected $EXPECTED_MUTATIONS"

# Build the mutant object from scratch every time. Without this the result
# depends on mtime comparison between a freshly written scratch file and the
# object left by the previous mutation, which is a race nobody should have to
# reason about for a gate that frees memory.
#
# $1: the file that the source $2 replaces. $3: the build log.
build_from() {
    rm -f "${TEETH_OBJS[@]}" "$BIN"
    "$MAKE" release_decision_teeth_test TEETH_DIR="$TEETH_DIR" RELEASE_TEETH_FILE="$1" \
        RELEASE_DECISION_SRC="$2" WERROR= > "$3" 2>&1
}

# Baseline uses the SAME binary and the SAME link path as every mutation, with
# the UNMUTATED source. Building the ordinary release_decision_test here would
# leave a fault in this script's own build path undetected. Each file has its own
# path, so each file has a baseline.
for file in "${FILES[@]}"; do
    build_from "$file" "src/types/$file.c" "$WORK/build_base_$file.log" \
        || die "baseline build of $file failed; see $WORK/build_base_$file.log"
    "$BIN" > "$WORK/run_base_$file.log" 2>&1
    base_rc=$?
    grep -qE "^release-decision-test: (PASS|FAIL|BROKEN)" "$WORK/run_base_$file.log" \
        || die "baseline of $file produced no verdict line"
    [ "$base_rc" -eq 0 ] || die "baseline of $file is RED; fix that before reading any mutation"
    echo "baseline, $file.c: $(grep -E "^release-decision-test: " "$WORK/run_base_$file.log" | tail -1)"
done
echo

rc=0
caught=0
for entry in "${MUTATIONS[@]}"; do
    label="${entry%%$'\t'*}"
    rest="${entry#*$'\t'}"
    line="${rest%%$'\t'*}"
    # No third field means DELETE; `rest` then equals `line`.
    if [ "$rest" = "$line" ]; then replacement=""; else replacement="${rest#*$'\t'}"; fi

    mutant="$WORK/mut_$label.c"
    file=""
    for candidate in "${FILES[@]}"; do
        grep -qF -- "$line" "src/types/$candidate.c" || continue
        [ -z "$file" ] || die "mutation '$label' target line is in $file.c and in $candidate.c"
        file="$candidate"
    done
    [ -n "$file" ] || die "mutation '$label' target line not found; the script is stale"
    python3 - "src/types/$file.c" "$mutant" "$line" "$replacement" <<'PY'
import sys
src_path, dest_path, line, replacement = sys.argv[1:5]
src = open(src_path).read()
if src.count(line + "\n") != 1:
    sys.exit("target line is not unique")
new = (replacement + "\n") if replacement else ""
open(dest_path, "w").write(src.replace(line + "\n", new, 1))
PY
    [ $? -eq 0 ] || die "could not apply mutation '$label'"

    if ! build_from "$file" "$mutant" "$WORK/build_$label.log"; then
        # A mutation that does not compile looks exactly like an unguarded
        # condition would if we only read the exit status, so say so plainly.
        printf '%-18s INCONCLUSIVE-build\n' "$label"
        rc=1
        continue
    fi
    "$BIN" > "$WORK/run_$label.log" 2>&1
    run_rc=$?
    verdict_line="$(grep -E "^release-decision-test: (PASS|FAIL|BROKEN)" "$WORK/run_$label.log" | tail -1)"
    if [ -z "$verdict_line" ]; then
        # A crash before any verdict line is normally INCONCLUSIVE: it could be
        # the dangling free the mutation was meant to cause, which tells us
        # nothing about whether a row would have noticed the wrong decision.
        # One specific crash IS conclusive: GOO_ASSERT is on by default since
        # the 2026-09-02 flip (Task 24b), and an assert dying with SIGABRT
        # (134) and its own "goo: ASSERT FAILED" message is a check that
        # noticed the mutation BEFORE any row got the chance to -- earlier,
        # not weaker. Every other crash (segfault, a different signal, an
        # assert message that never made it to the log) stays
        # INCONCLUSIVE-crash, because nothing there tells us which one it was.
        if [ "$run_rc" -eq 134 ] && grep -q "goo: ASSERT FAILED" "$WORK/run_$label.log"; then
            assert_loc="$(grep -oP '(?<=  at ).*(?= in )' "$WORK/run_$label.log" | tail -1)"
            printf '%-18s CAUGHT   (assert fired at %s, before any row could run)\n' \
                "$label" "${assert_loc:-<location not found in the log>}"
            caught=$((caught + 1))
        else
            printf '%-18s INCONCLUSIVE-crash\n' "$label"
            rc=1
        fi
        continue
    fi
    # BROKEN is NOT caught. It means the suite did not run its declared rows,
    # so the mutation was never put to the rows meant to catch it -- the same
    # reason a build failure and a crash are inconclusive here.
    case "$verdict_line" in
        *": BROKEN"*)
            printf '%-18s INCONCLUSIVE-broken (the suite did not run its declared rows)\n' "$label"
            rc=1
            continue ;;
    esac
    failed=$(printf '%s' "$verdict_line" | grep -oP 'FAIL \(\K[0-9]+')
    if [ "${failed:-0}" -gt 0 ]; then
        printf '%-18s CAUGHT   (%s of %s reported check failures)\n' \
            "$label" "$failed" "$(grep -c '^  FAIL: ' "$WORK/run_$label.log")"
        caught=$((caught + 1))
    else
        printf '%-18s UNGUARDED -- no row notices this condition missing\n' "$label"
        rc=1
    fi
    assert_src_untouched "during mutation '$label'"
done

echo
assert_src_untouched "by the run as a whole"
# The mutant object carries a mutation. Leaving it on disk would hand the next
# `make release_decision_teeth_test` a stale object for a source it no longer
# names, so remove both it and the binary.
rm -f "${TEETH_OBJS[@]}" "$BIN"

# CONFIRMED requires a POSITIVE count, not merely the absence of a complaint.
# "Nothing reported a problem" is the verdict an empty run gives too.
if [ "$caught" -ne "$EXPECTED_MUTATIONS" ]; then
    echo "TEETH MISSING: $caught of $EXPECTED_MUTATIONS conditions were caught."
    rc=1
elif [ "$rc" -eq 0 ]; then
    echo "TEETH CONFIRMED: all $EXPECTED_MUTATIONS conditions have a row that catches removal."
else
    echo "TEETH MISSING: see the UNGUARDED/INCONCLUSIVE lines above."
fi

if [ "$rc" -eq 0 ] && [ "$WORK_IS_OURS" = yes ]; then
    rm -rf -- "$WORK"
else
    echo "mutants and build/run logs kept in $WORK"
fi
exit "$rc"
