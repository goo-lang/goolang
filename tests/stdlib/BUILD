# The stdlib ship table. scripts/goostd_pkg_dirs.sh reads it, and the probes
# that call that helper (doc_claims_probe, release_package_probe) take it as
# data. No glob of another package crosses into this directory.
filegroup(
    name = "tables",
    srcs = ["goostd-packages.txt"],
    visibility = ["//visibility:public"],
)

# What the stdlib-api-ratchet gate reads besides the tables: the committed API
# snapshot (the denominator) and the floor. Both are read through the script
# path, so the data needs no glob of another package.
filegroup(
    name = "ratchet",
    srcs = [
        "api-floor.txt",
        "api-linux-amd64.txt",
        "goostd-packages.txt",
    ],
    visibility = ["//visibility:public"],
)

# The external tests of the library packages, copied from Go. The gate
# package_test_probe runs them.
filegroup(
    name = "package_tests",
    srcs = glob(["**/*_test.goo"]),
    visibility = ["//visibility:public"],
)
