"""The MISRA addon of cppcheck, with an order that does not depend on the number of jobs.

misra.py joins one summary for each source file and name. When two files define the same
name, it reports the finding at the first or the last summary that it reads. cppcheck
writes the summaries in the order in which its jobs end, so with more than one job such
a finding moved from file to file between two equal runs. Here the summaries are sorted
first. cppcheck starts this file through its own runaddon.py, which makes `misra` available.
"""
import json
import tempfile

import misra


def order(line):
    """Summaries of one kind in the order of their files. The text decides between equal ones."""
    try:
        summary = json.loads(line)
        first = summary["data"][0]
        return summary["summary"], first["file"], first["line"], line
    except (ValueError, KeyError, IndexError, TypeError):
        return "", "", 0, line


def analyse_sorted(checker, ctu_info_files):
    lines = []
    for name in ctu_info_files:
        with open(name, encoding="utf-8") as f:
            lines += f.read().splitlines()
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".ctu-info") as f:
        f.writelines(line + "\n" for line in sorted(lines, key=order))
        f.flush()
        analyse(checker, [f.name])


analyse = misra.MisraChecker.analyse_ctu_info
misra.MisraChecker.analyse_ctu_info = analyse_sorted

if __name__ == "__main__":
    misra.main()
