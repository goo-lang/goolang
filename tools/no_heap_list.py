#!/usr/bin/env python3
"""Compares the list k_no_heap of src/codegen/no_heap.c with the object code of the runtime.

The proof of //goo:noheap trusts each function of the list. This gate disassembles the runtime
library and follows the calls of each of them. A function fails when a path reaches the
allocator, an address that the code computes, or a function that is not known to be harmless.
"""

import argparse
import re
import subprocess
import sys

# Functions of the C library and of the compiler that never allocate. With -O2, clang
# calls bcmp for a memcmp whose result only answers "equal or not".
HARMLESS = {
    "bcmp", "memcmp", "memcpy", "memmove", "memset", "strlen", "strcmp", "strncmp",
    "sqrt", "sin", "cos", "pow", "exp", "log", "fabs", "clock_gettime",
    "__stack_chk_fail",
}
# The calls that a sanitizer build adds to each function.
INSTRUMENTATION = ("__asan_", "__tsan_", "__ubsan_", "__sanitizer_")

FUNCTION = re.compile(r"^[0-9a-f]+ <([^>]+)>:$")
RELOCATION = re.compile(r"\s(R_\S+)\s+([^\s+-]+)")
CALL_RELOCATION = "R_X86_64_PLT32"  # the assembler uses it for a branch only
BRANCH = re.compile(r"\t(?:\S+ )*(call|jmp|j[a-z]+)q?\s+(.*)$")
TARGET = re.compile(r"<([^>+]+)(\+0x[0-9a-f]+)?>")


def parse_calls(text):
    """Returns {function: set of functions that it calls or jumps to}. '*' is a computed address."""
    calls = {}
    current = None
    waiting = False  # the relocation of the last branch comes on the next line
    for line in text.splitlines():
        header = FUNCTION.match(line)
        if header:
            current = calls.setdefault(header.group(1), set())
            waiting = False
            continue
        if current is None:
            continue
        relocation = RELOCATION.search(line)
        if relocation:
            if waiting or relocation.group(1) == CALL_RELOCATION:
                current.add(relocation.group(2))
            waiting = False
            continue
        branch = BRANCH.search(line)
        waiting = False
        if not branch:
            continue
        operand = branch.group(2)
        if operand.startswith("*"):
            current.add("*")
            continue
        target = TARGET.search(operand)
        waiting = True
        if target and not target.group(2):
            current.add(target.group(1))
    return calls


def find_heap(calls, permitted, function, path=()):
    """Returns the first path from `function` to a call that is not harmless, or None."""
    if function in path or function in HARMLESS or function in permitted:
        return None
    if function.startswith(INSTRUMENTATION):
        return None
    path = path + (function,)
    if function not in calls:
        return path
    for callee in sorted(calls[function]):
        found = find_heap(calls, permitted, callee, path)
        if found:
            return found
    return None


def read_list(source, name):
    match = re.search(r"\b%s\[\] = \{(.*?)\};" % name, source, re.S)
    names = re.findall(r'"([^"]+)"', match.group(1)) if match else []
    if not names:
        raise SystemExit("no_heap_list: FAIL: the source has no list %s" % name)
    return names


def check(calls, listed, ends_program):
    """Returns the findings, one line each."""
    findings = []
    for function in listed:
        if function in HARMLESS:
            continue
        if function not in calls:
            findings.append("%s: the runtime does not have this function" % function)
            continue
        path = find_heap(calls, set(ends_program), function)
        if path:
            findings.append("%s: %s" % (function, " -> ".join(path)))
    return findings


def self_test():
    text = "\n".join([
        "0000 <clean>:", "   0:\tcall 5 <clean+0x5>", "\t\t\t1: R_X86_64_PLT32\tmemcmp-0x4", "   5:\tret",
        "0010 <direct>:", "  10:\tcall 15 <direct+0x5>", "\t\t\t11: R_X86_64_PLT32\tmalloc-0x4",
        "0020 <local>:", "  20:\tcall 10 <direct>",
        "0030 <tail>:", "  30:\tjmp 20 <local>",
        "0040 <computed>:", "  40:\tcall *%rax",
        "0050 <loop>:", "  50:\tjne 50 <loop>", "  52:\tcall 0 <clean>",
        "0070 <prefix>:", "  70:\tdata16 rex.W call 75 <prefix+0x5>", "\t\t\t71: R_X86_64_PLT32\tmalloc-0x4",
        "0080 <unknown_form>:", "  80:\tnewjump 85 <unknown_form+0x5>", "\t\t\t81: R_X86_64_PLT32\tmalloc-0x4",
        "0060 <dies>:", "  60:\tcall 65 <dies+0x5>", "\t\t\t61: R_X86_64_PLT32\tgoo_panic-0x4",
    ])
    calls = parse_calls(text)
    wanted = {"clean": 0, "direct": 1, "local": 1, "tail": 1, "computed": 1, "loop": 0, "prefix": 1, "unknown_form": 1,
              "dies": 0, "absent": 1}
    for function, count in wanted.items():
        got = check(calls, [function], ["goo_panic"])
        if len(got) != count:
            print("no_heap_list: SELF-TEST FAIL: %s: %d findings, not %d: %s" % (function, len(got), count, got))
            return 1
    print("no_heap_list: SELF-TEST PASS: %d functions" % len(wanted))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--objdump", default="objdump")
    parser.add_argument("--source")
    parser.add_argument("--runtime")
    parser.add_argument("--print-clean", action="store_true", help="name each runtime function that is clean")
    options = parser.parse_args()
    if options.self_test:
        return self_test()
    run = subprocess.run([options.objdump, "-dr", "--no-show-raw-insn", options.runtime],
                         capture_output=True, text=True, check=False)
    if run.returncode != 0:
        print("no_heap_list: FAIL: objdump gave %d: %s" % (run.returncode, run.stderr.strip()))
        return 1
    calls = parse_calls(run.stdout)
    with open(options.source, encoding="utf-8") as file:
        source = file.read()
    ends_program = read_list(source, "k_ends_program")
    if options.print_clean:
        names = [n for n in sorted(calls) if n.startswith("goo_") and not check(calls, [n], ends_program)]
        print("\n".join(names))
        return 0
    listed = read_list(source, "k_no_heap")
    # A control: the reader of the object code must see that these two allocate.
    findings = ["%s: the control must reach the allocator" % n
                for n in ("goo_alloc", "goo_string_concat") if not check(calls, [n], ends_program)]
    findings += check(calls, listed, ends_program)
    findings += ["%s: the runtime does not have this function" % n for n in ends_program if n not in calls]
    for finding in findings:
        print("no_heap_list: FAIL: %s" % finding)
    if not findings:
        print("no_heap_list: PASS: %d functions use no heap" % len(listed))
    return 1 if findings else 0


if __name__ == "__main__":
    sys.exit(main())
