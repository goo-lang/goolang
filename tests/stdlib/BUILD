# The stdlib ship table. scripts/goostd_pkg_dirs.sh reads it, and the probes
# that call that helper (doc_claims_probe, release_package_probe) take it as
# data. No glob of another package crosses into this directory.
filegroup(
    name = "tables",
    srcs = ["goostd-packages.txt"],
    visibility = ["//visibility:public"],
)
