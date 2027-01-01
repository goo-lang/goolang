#!/usr/bin/env python3
"""Print the files that hold the Make recipes: Makefile, then each part that it includes.

    python3 tools/makefiles.py ROOT

A tool that reads Make recipes as text gets its files here, and not from a pattern such
as mk/*.mk. A pattern gives no error when the parts are absent, for example in a sandbox
without them. The tool would then judge a part of the recipes and report success.

Exit 1 when the list MK_PARTS of the Makefile and the files in mk/ differ.
"""
import pathlib
import re
import sys


def main():
    root = pathlib.Path(sys.argv[1])
    makefile = root / "Makefile"
    listed = re.search(r"^MK_PARTS\s*:=((?:.*\\\n)*.*)", makefile.read_text(), re.M)
    parts = re.findall(r"\S+\.mk", listed[1]) if listed else []
    present = {p.relative_to(root).as_posix() for p in (root / "mk").glob("*.mk")}
    if set(parts) != present:
        sys.exit(f"makefiles: MK_PARTS in {makefile} and the directory mk/ differ: "
                 f"{' '.join(sorted(set(parts) ^ present))}")
    print(makefile, *(root / p for p in parts), sep="\n")


if __name__ == "__main__":
    main()
