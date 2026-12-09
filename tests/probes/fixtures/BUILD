# The sources of the printf fixture gates whose Make recipes are deleted.
#
# They began as copies extracted from those recipes into ../src/, which
# tools/probe_source_drift.sh keeps equal to the recipes. Once a gate's recipe
# is deleted, its sources move here: this is the ONLY copy, owned and edited by
# hand, and no derivation gate reads it. ../src/ keeps only derived files.
# The .go files are the package directories of reldir-import-probe.
exports_files(glob([
    "**/*.goo",
    "**/*.go",
]))
