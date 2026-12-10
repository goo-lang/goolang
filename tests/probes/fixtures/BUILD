# The sources of the printf fixture gates whose Make recipes are deleted.
#
# They began as copies extracted from those recipes. Once a gate's recipe was
# deleted, its sources moved here: this is the ONLY copy, owned and edited by
# hand, and no derivation gate reads it. No Make recipe writes a source with
# printf any more, so the extractor is gone.
# The .go files are the package directories of reldir-import-probe.
exports_files(glob([
    "**/*.goo",
    "**/*.go",
]))

# The 19 sources and the throwaway GOOROOT of comptime-value-reject-matrix. The
# script probe reads the directory, so every file of it is data.
filegroup(
    name = "comptime-value-reject-matrix-files",
    srcs = glob(["comptime-value-reject-matrix/**"]),
    visibility = ["//tests/probes:__pkg__"],
)
