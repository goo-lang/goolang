# The Go spec conformance fixtures, as data for spec-conformance. `goo` is the
# work list of the compile actions (one file for each run or reject row).
# `all` is everything the aggregating test reads: the manifest, the sources,
# the .expected.txt and .exit sidecars, and the two package directories.
# `dirs` holds the packages that a fixture imports as "./pkg_multifile_dir"
# and that `goo test` compiles; the compiler resolves them from the fixture's
# own directory, so a per-fixture action needs them as inputs.
filegroup(
    name = "goo",
    srcs = glob(["*.goo"]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "dirs",
    srcs = glob(["*/**"]),
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "all",
    srcs = glob(["**"]),
    visibility = ["//tests/probes:__pkg__"],
)
