# The programs and the IR checker of the sim-regression gates
# (scripts/sim_regression_probe.sh): loop_scratch.goo and alloca_in_entry.py
# for the alloca gate, stack_overflow.goo for the guard-page gate. The programs
# in shapes/ and the packages pkg_deadlock and pkg_pass are for
# scripts/sim_deadlock_probe.sh. The far_ programs and pkg_far_lost are for
# scripts/sim_far_probe.sh. fault_int.goo, pkg_fault_int and the fault_
# directories are for scripts/sim_fault_int_probe.sh.
filegroup(
    name = "fixtures",
    srcs = glob([
        "*.goo",
        "*.py",
        "*.txt",
        "fault_alias/**/*.goo",
        "fault_dep/**/*.goo",
        "fault_mix/**/*.goo",
        "fault_user/**/*.goo",
        "pkg_deadlock/*.goo",
        "pkg_far_lost/*.goo",
        "pkg_fault_int/*.goo",
        "pkg_pass/*.goo",
        "shapes/*.goo",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
