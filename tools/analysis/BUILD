load("//tools:analysis.bzl", "goo_analysis_sarif", "goo_cppcheck_project", "goo_tool_path")

# The analyser lanes as Bazel actions (tools/analysis.bzl). The two targets
# below are the shipped compiler and the runtime archive it links into every
# compiled Goo program: 72 C files, the 70 of the Make compile database plus
# src/runtime/io.c and src/runtime/far_transport.c, which are in the archive
# but not in GOO_OBJS (tools/gen_compile_commands.sh, "SCOPE").
ANALYSED = [
    "//src/compiler:goo",
    "//src/runtime:goo_runtime_archive",
]

# The host gcc of the gcc -fanalyzer lane, by absolute path. CI sets
# --//tools/analysis:gcc=/usr/bin/gcc-14, as it sets CC_PROBE for the probes.
goo_tool_path(
    name = "gcc",
    build_setting_default = "/usr/bin/gcc",
    # tools/analysis.bzl, the aspect's own package, names it.
    visibility = ["//tools:__pkg__"],
)

exports_files(["lane.py"], visibility = ["//tools:__pkg__"])

# What lane.py imports or reads from tools/, outside the stage.
filegroup(
    name = "lane_inputs",
    srcs = ["//tools:clang_tidy_to_sarif.py"],
    visibility = ["//tools:__pkg__"],
)

# Every target below is tagged "analysis". The Bazel CI job that runs the lanes
# installs cppcheck and gcc-14 and sets the tool identity (tools/analysis.bzl,
# "THE TOOL IDENTITY"). The sanitizer and layering jobs build //... under
# another config and do not, so they pass --build_tag_filters=-analysis.
goo_analysis_sarif(
    name = "per_file_sarif",
    tags = ["analysis"],
    targets = ANALYSED,
)

goo_cppcheck_project(
    name = "cppcheck",
    # The files of the Make cppcheck lane, staged at their own paths, so the
    # action runs the same run_cppcheck_lane as the Make lane did.
    lane_files = [
        "//:cppcheck_lane_docs",
        "//:scripts/analyzer_lanes_probe.sh",
        "//tools:cppcheck_lane_check.py",
        "//tools:cppcheck_parts.py",
        "//tools:cppcheck_xml_to_sarif.py",
    ],
    tags = ["analysis"],
    targets = ANALYSED,
)

filegroup(
    name = "gcc_analyzer_sarif",
    srcs = [":per_file_sarif"],
    output_group = "gcc_analyzer_sarif",
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "clang_tidy_sarif",
    srcs = [":per_file_sarif"],
    output_group = "clang_tidy_sarif",
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

filegroup(
    name = "cppcheck_sarif",
    srcs = [":cppcheck"],
    output_group = "cppcheck_sarif",
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

# The three lanes' SARIF: the data of analyzer_lanes_probe and findings_probe.
filegroup(
    name = "all_sarif",
    srcs = [
        ":clang_tidy_sarif",
        ":cppcheck_sarif",
        ":gcc_analyzer_sarif",
    ],
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

# Every source and header that a lane read, with the generated parser also at
# its Make path: findings_probe reads the line of each finding from these.
filegroup(
    name = "analysed_inputs",
    srcs = [":cppcheck"],
    output_group = "analysed_inputs",
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

# The cppcheck lane's verdict data: the summary line and the run log that
# scripts/analyzer_lanes_probe.sh reads, and the database it ran on.
filegroup(
    name = "cppcheck_aux",
    srcs = [":cppcheck"],
    tags = ["analysis"],
    visibility = ["//visibility:public"],
)

# The shell scripts of this package, for //tests/probes:fixed_tmp_lint (a glob
# in //tools cannot cross into this package).
filegroup(
    name = "shell_scripts",
    srcs = glob(["*.sh"]),
    visibility = ["//tests/probes:__pkg__"],
)
