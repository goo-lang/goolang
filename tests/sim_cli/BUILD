# The programs and the IR checker of the sim-regression gates
# (scripts/sim_regression_probe.sh): loop_scratch.goo and alloca_in_entry.py
# for the alloca gate, stack_overflow.goo for the guard-page gate.
filegroup(
    name = "fixtures",
    srcs = glob([
        "*.goo",
        "*.py",
        "*.txt",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
