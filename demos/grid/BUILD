# The demo is its own gate: //tests/probes:sim_grid_demo_probe runs run_demo.sh,
# and //tests/probes:grid_live_probe runs run_live.sh --check. So the README
# cannot claim more than the compiler does.
exports_files(
    [
        "run_demo.sh",
        "run_live.sh",
    ],
    visibility = ["//tests/probes:__pkg__"],
)

filegroup(
    name = "packages",
    srcs = glob([
        "*.goo",
        "grid/*.goo",
        "tcp/*.goo",
    ]),
    visibility = ["//tests/probes:__pkg__"],
)
