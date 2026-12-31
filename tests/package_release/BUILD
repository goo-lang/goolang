load("//tools:goo_fixture.bzl", "goo_fixture_build")

# One source in three layouts, for the gates package_release_*_probe of tests/probes. They
# count the blocks that stay for one call of a function: does a function of an imported
# package release what the same function in main releases?
#
#   main        all functions in package main
#   one_file    the functions in an imported package of one file
#   two_files   the same package, with its helpers in a second file

exports_files(["driver.goo"])

genrule(
    name = "main_source",
    srcs = [
        "driver.goo",
        "callee.go",
        "helper.go",
    ],
    outs = ["main/driver.goo"],
    cmd = """{
        sed -e '/"\\.\\/rows"/d' -e 's/\\brows\\.//g' -e 's/^\\t"fmt"$$/\\t"errors"\\n\\t"fmt"/' $(location driver.goo)
        sed -e '/^package /d' -e '/^import /d' $(location callee.go) $(location helper.go)
    } > $@""",
)

genrule(
    name = "one_file_source",
    srcs = [
        "driver.goo",
        "callee.go",
        "helper.go",
    ],
    outs = [
        "one_file/driver.goo",
        "one_file/rows/rows.go",
    ],
    cmd = """
        cp $(location driver.goo) $(location one_file/driver.goo)
        { cat $(location callee.go); sed '/^package /d' $(location helper.go); } > $(location one_file/rows/rows.go)
    """,
)

genrule(
    name = "two_files_source",
    srcs = [
        "driver.goo",
        "callee.go",
        "helper.go",
    ],
    outs = [
        "two_files/driver.goo",
        "two_files/rows/callee.go",
        "two_files/rows/helper.go",
    ],
    cmd = """
        cp $(location driver.goo) $(location two_files/driver.goo)
        cp $(location callee.go) $(location two_files/rows/callee.go)
        cp $(location helper.go) $(location two_files/rows/helper.go)
    """,
)

_PACKAGE_FILES = {
    "main": [],
    "one_file": ["one_file/rows/rows.go"],
    "two_files": [
        "two_files/rows/callee.go",
        "two_files/rows/helper.go",
    ],
}

[goo_fixture_build(
    name = layout,
    src = layout + "/driver.goo",
    inputs = files,
    tags = ["manual"],
    visibility = ["//tests/probes:__pkg__"],
) for layout, files in _PACKAGE_FILES.items()]
