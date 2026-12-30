# The programs and the IR checker of the sim-regression gates
# (scripts/sim_regression_probe.sh): loop_scratch.goo and alloca_in_entry.py
# for the alloca gate, stack_overflow.goo for the guard-page gate. The programs
# in shapes/ and the packages pkg_deadlock and pkg_pass are for
# scripts/sim_deadlock_probe.sh. The far_ programs and pkg_far_lost are for
# scripts/sim_far_probe.sh.
filegroup(
    name = "fixtures",
    srcs = glob([
        "*.goo",
        "*.py",
        "*.txt",
        "pkg_deadlock/*.goo",
        "pkg_extern/*.goo",
        "pkg_far_lost/*.goo",
        "pkg_log/*.goo",
        "pkg_pass/*.goo",
        "pkg_store/*.goo",
        "shapes/*.goo",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
