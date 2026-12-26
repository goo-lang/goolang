# The demo is its own gate: //tests/probes:sim_replay_demo_probe runs
# run_demo.sh, so the README cannot claim more than the compiler does.
exports_files(
    ["run_demo.sh"],
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "packages",
    srcs = glob([
        "bank/*.goo",
        "fixed/*.goo",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
