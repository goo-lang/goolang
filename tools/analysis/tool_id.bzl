"""The tool identity of the analyser lanes, as a file (tools/analysis.bzl, "THE TOOL IDENTITY").

The value of GOO_ANALYSIS_FP comes in through `--repo_env`, which is in the
key of NO action. This rule writes it to @goo_analysis_tool_id//:tool_id.txt,
and only the gcc and cppcheck lane actions list that file as an input. A
changed value then changes the key of those actions and of no other. The
repository re-runs when the value changes, because getenv records it.

The rule downloads nothing. An unset value gives an empty file: a job that does
not build the lanes needs no identity, and a lane action with an empty file
stops with "tool identity" (tools/analysis/lane.py).
"""

IDENTITY_VAR = "GOO_ANALYSIS_FP"

def _tool_id_impl(rctx):
    # No trailing newline: lane.py compares the value as it reads it.
    rctx.file("tool_id.txt", rctx.getenv(IDENTITY_VAR, ""))
    rctx.file("BUILD.bazel", 'exports_files(["tool_id.txt"], visibility = ["//visibility:public"])\n')

goo_tool_id = repository_rule(
    implementation = _tool_id_impl,
    environ = [IDENTITY_VAR],
    local = True,
    doc = "A repository with one file, tool_id.txt: the value of GOO_ANALYSIS_FP.",
)
