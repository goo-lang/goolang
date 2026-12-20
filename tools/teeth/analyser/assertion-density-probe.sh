#!/usr/bin/env bash
# Red control of assertion-density-probe: one GOO_ASSERT is removed, and the
# gate must go red.
#
#   assertion-density-probe.sh apply|revert <gate>
#
# The gate compares the tree with the committed floor in
# scripts/assertion-density-baseline.txt, and it is red only BELOW the floor.
# A patch alone is therefore a control only while the floor equals the
# measured count: with one assertion of margin the patched tree is still at
# the floor, the gate stays green, and family_parity refuses the control
# (issue #521; this stopped PR #513 and PR #520 in CI). Then every PR that
# adds an assertion had to edit the one-line floor, and two such PRs
# conflicted.
#
# So `apply` first raises the floor to what the clean tree measures, then
# removes the assertion. `revert` undoes both. The committed floor is free to
# lag behind the tree, as a ratchet should. The removal itself stays in
# assertion-density-probe.patch, so tools/check_control_patches.sh still
# proves that it applies.
set -euo pipefail
# A hook that exports GIT_DIR would point `git apply` at another repository.
unset GIT_DIR GIT_WORK_TREE
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
[ "$2" = "assertion-density-probe" ] || { echo "$0: unknown gate: $2" >&2; exit 2; }

PATCH=tools/teeth/analyser/assertion-density-probe.patch
FLOOR=scripts/assertion-density-baseline.txt
# Next to the floor, and not ignored by git: a run that was killed before its
# revert then shows in `git status`. No gate reads a file of this name.
SAVED="$FLOOR.control-saved"

case "$1" in
    apply)
        # A run that was killed before its revert leaves the copy behind.
        # Refuse, and say how to recover: a second apply would save the
        # RAISED floor as the original.
        [ ! -e "$SAVED" ] || {
            echo "$0: a control is already applied ($SAVED exists); run: $0 revert $2" >&2
            exit 1
        }
        cp "$FLOOR" "$SAVED"
        if ! scripts/assertion_density_probe.sh --update-baseline >/dev/null ||
           ! git apply "$PATCH"; then
            cp "$SAVED" "$FLOOR"
            rm -f "$SAVED"
            echo "$0: cannot apply the control" >&2
            exit 1
        fi
        ;;
    revert)
        [ -e "$SAVED" ] || { echo "$0: no control is applied ($SAVED is missing)" >&2; exit 1; }
        git apply -R "$PATCH"
        cp "$SAVED" "$FLOOR"
        rm -f "$SAVED"
        ;;
    *)
        echo "usage: $0 apply|revert <gate>" >&2
        exit 2
        ;;
esac
