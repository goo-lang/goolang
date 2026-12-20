#!/usr/bin/env python3
"""Check that Goo source stays inside Goo-0.

Goo-0 is defined in docs/superpowers/specs/2026-12-12-goo0-language.md. This
checker is an ALLOWLIST: a node kind, operator, type or call it does not
recognise as Goo-0 is a violation, so a construct nobody thought to forbid is
refused rather than let through.

It reads two things for each file:
  * the parse-stage program dump (`goo --emit-ast-json FILE`), for the syntax;
  * the source text, for the lexical rules the dump cannot show: it decodes
    character literals and escapes, so `'a'`, `0x61` and `97` all arrive as
    the same INT literal.

Usage: goo0_subset.py --compiler BIN FILE...
Prints one line per violation, `FILE:LINE:COL: goo0: REASON`, and exits 1 if
there is any; exits 0 with one `goo0-subset: OK` line otherwise; exits 2 when
the compiler cannot dump a file, which is not a verdict on the subset.
"""

import json
import re
import subprocess
import sys

BASIC_TYPES = {"int", "byte", "bool", "string"}
BUILTINS = {"len", "append", "make"}
CONVERSIONS = {"int", "byte", "string"}
OS_VALUES = {"Args"}
OS_CALLS = {"ReadFile", "WriteFile", "Exit"}
OS_FILES = {"Stdout", "Stderr"}
BINARY_OPS = {
    "PLUS", "MINUS", "MULTIPLY", "DIVIDE", "MODULO",
    "BIT_AND", "BIT_OR", "BIT_XOR", "LSHIFT", "RSHIFT",
    "EQ", "NE", "LT", "LE", "GT", "GE", "AND", "OR",
    "ASSIGN", "PLUS_ASSIGN", "MINUS_ASSIGN",
}
ESCAPES = set('nt\\"\'')
NUMBER = re.compile(r"0|[1-9][0-9]*")


class Checker:
    def __init__(self, path):
        self.path = path
        self.violations = []
        self.structs = set()
        self.funcs = set()

    def bad(self, node, reason):
        pos = node.get("pos") if isinstance(node, dict) else None
        line, col = (pos[0], pos[1]) if pos else (0, 0)
        self.violations.append((line, col, reason))

    # ---- lexical rules, on the source text --------------------------------

    def check_text(self, text):
        i, line, col = 0, 1, 1
        n = len(text)

        def advance(k):
            nonlocal i, line, col
            for _ in range(k):
                if text[i] == "\n":
                    line, col = line + 1, 1
                else:
                    col += 1
                i += 1

        def lexbad(reason):
            self.violations.append((line, col, reason))

        while i < n:
            ch = text[i]
            if text.startswith("//", i):
                while i < n and text[i] != "\n":
                    advance(1)
            elif text.startswith("/*", i):
                lexbad("block comment")
                end = text.find("*/", i + 2)
                advance((end + 2 if end >= 0 else n) - i)
            elif ch == "`":
                lexbad("raw string literal")
                end = text.find("`", i + 1)
                advance((end + 1 if end >= 0 else n) - i)
            elif ch in "\"'":
                quote = ch
                advance(1)
                while i < n and text[i] != quote and text[i] != "\n":
                    if text[i] == "\\":
                        if i + 1 < n and text[i + 1] not in ESCAPES:
                            lexbad("escape \\" + text[i + 1])
                        advance(2)
                    else:
                        advance(1)
                advance(1)
            elif ch.isdigit():
                m = re.match(r"[0-9A-Za-z_.]+", text[i:])
                if not NUMBER.fullmatch(m.group(0)):
                    lexbad("number literal " + m.group(0))
                advance(len(m.group(0)))
            elif ch.isalpha() or ch == "_":
                m = re.match(r"[A-Za-z0-9_]+", text[i:])
                if m.group(0) == "_":
                    lexbad("blank identifier")
                advance(len(m.group(0)))
            elif ord(ch) > 127:
                lexbad("non-ASCII source byte")
                advance(1)
            else:
                advance(1)

    # ---- syntax rules, on the parse dump ----------------------------------

    def check_file(self, f):
        if f.get("package") != "main":
            self.bad(f, "package other than main")
        for imp in f.get("imports", []):
            if imp.get("path") != "os" or imp.get("alias") is not None:
                self.bad(imp, "import other than \"os\"")
        for d in f.get("decls", []):
            if d["kind"] == "TYPE_DECL" and d["decl_type"]["kind"] == "STRUCT_TYPE":
                self.structs.add(d["name"])
            elif d["kind"] == "FUNC_DECL":
                self.funcs.add(d["name"])
        for d in f.get("decls", []):
            self.top(d)

    def top(self, d):
        k = d["kind"]
        if k == "FUNC_DECL":
            if d["has_receiver"]:
                self.bad(d, "method")
            if d["type_params"] or d["is_comptime"] or d["is_unsafe"] or d["annotations"]:
                self.bad(d, "generic, comptime or annotated function")
            for p in d["params"]:
                self.type_of(p.get("decl_type"), p)
            self.result_type(d.get("return_type"))
            self.node(d["body"])
        elif k == "TYPE_DECL":
            t = d["decl_type"]
            if t["kind"] != "STRUCT_TYPE":
                self.bad(d, "named type that is not a struct")
                return
            for fld in t["fields"]:
                self.type_of(fld.get("decl_type"), fld)
        elif k == "CONST_DECL":
            for v in d["values"]:
                self.expr(v)
        elif k == "VAR_DECL":
            self.bad(d, "package-level var")
        else:
            self.bad(d, "declaration " + k)

    def result_type(self, t):
        if t is None:
            return
        if t["kind"] == "STRUCT_TYPE" and t.get("is_result_tuple"):
            for fld in t["fields"]:
                self.type_of(fld.get("decl_type"), fld)
        else:
            self.type_of(t, t)

    def type_of(self, t, at):
        if t is None:
            self.bad(at, "declaration without a type")
            return
        k = t["kind"]
        if k == "BASIC_TYPE":
            if t.get("package") is not None or (t["name"] not in BASIC_TYPES and t["name"] not in self.structs):
                self.bad(t, "type " + t["name"])
        elif k == "SLICE_TYPE":
            self.type_of(t["element_type"], t)
        elif k == "POINTER_TYPE":
            e = t["element_type"]
            if e["kind"] != "BASIC_TYPE" or e["name"] not in self.structs:
                self.bad(t, "pointer to a non-struct")
            else:
                self.type_of(e, t)
        else:
            self.bad(t, "type " + k)

    def node(self, n):
        k = n["kind"]
        if k == "BLOCK_STMT":
            for s in n["statements"]:
                self.stmt(s)
        else:
            self.stmt(n)

    def stmt(self, s):
        k = s["kind"]
        if k == "EXPR_STMT":
            self.expr(s["expr"])
        elif k == "VAR_DECL":
            if s["is_short_decl"]:
                if len(s["values"]) != 1 and len(s["values"]) != len(s["names"]):
                    self.bad(s, "declaration shape")
                for v in s["values"]:
                    self.expr(v)
            else:
                if s["values"]:
                    self.bad(s, "var with an initializer")
                self.type_of(s.get("decl_type"), s)
        elif k == "IF_STMT":
            self.expr(s["condition"])
            self.node(s["then"])
            if s["else"] is not None:
                self.node(s["else"])
        elif k == "FOR_STMT":
            if s["range_expr"] is not None:
                self.bad(s, "range")
                return
            for part in ("init", "post"):
                if s[part] is not None:
                    self.stmt(s[part])
            if s["condition"] is not None:
                self.expr(s["condition"])
            self.node(s["body"])
        elif k == "SWITCH_STMT":
            if s.get("tag") is None:
                self.bad(s, "switch without a tag")
            else:
                self.expr(s["tag"])
            for c in s["cases"]:
                if c["kind"] != "CASE_CLAUSE":
                    self.bad(c, "case " + c["kind"])
                    continue
                for e in c["exprs"]:
                    if e["kind"] not in ("LITERAL", "IDENTIFIER"):
                        self.bad(e, "case that is not a constant")
                for b in c["body"]:
                    self.stmt(b)
        elif k == "RETURN_STMT":
            for v in s["values"]:
                self.expr(v)
        elif k in ("BREAK_STMT", "CONTINUE_STMT"):
            if s.get("label"):
                self.bad(s, "label")
        elif k == "BLOCK_STMT":
            self.node(s)
        else:
            self.bad(s, "statement " + k)

    def expr(self, e):
        k = e["kind"]
        if k in ("IDENTIFIER", "LITERAL"):
            if k == "LITERAL" and e["literal_type"] not in ("INT", "STRING", "TRUE", "FALSE", "NIL"):
                self.bad(e, "literal " + e["literal_type"])
        elif k == "BINARY_EXPR":
            if e["op"] not in BINARY_OPS:
                self.bad(e, "operator " + e["op"])
            self.expr(e["left"])
            self.expr(e["right"])
        elif k == "UNARY_EXPR":
            if e["op"] == "BIT_AND":
                if e["operand"]["kind"] != "STRUCT_LITERAL":
                    self.bad(e, "address of a variable")
            elif e["op"] == "MULTIPLY":
                self.bad(e, "pointer dereference")
            elif e["op"] not in ("MINUS", "NOT"):
                self.bad(e, "unary " + e["op"])
            self.expr(e["operand"])
        elif k == "POSTFIX_EXPR":
            if e["op"] not in ("INCREMENT", "DECREMENT"):
                self.bad(e, "postfix " + e["op"])
            self.expr(e["operand"])
        elif k == "INDEX_EXPR":
            self.expr(e["expr"])
            self.expr(e["index"])
        elif k == "SLICE_INDEX_EXPR":
            self.expr(e["expr"])
            for part in ("low", "high"):
                if e.get(part) is not None:
                    self.expr(e[part])
            if e.get("max") is not None:
                self.bad(e, "three-index slice")
        elif k == "SELECTOR_EXPR":
            self.selector(e)
        elif k == "CALL_EXPR":
            self.call(e)
        elif k == "STRUCT_LITERAL":
            if e["type_name"] not in self.structs:
                self.bad(e, "literal of type " + str(e["type_name"]))
            for v in e["field_values"]:
                self.expr(v)
        elif k == "SLICE_LIT":
            self.type_of(e["elem_type"], e)
            for v in e["elements"]:
                self.expr(v)
        elif k == "SLICE_CONVERSION":
            t = e["slice_type"]
            if t["kind"] != "SLICE_TYPE" or t["element_type"].get("name") != "byte":
                self.bad(e, "slice conversion other than []byte")
            self.expr(e["operand"])
        else:
            self.bad(e, "expression " + k)

    def is_os(self, e):
        return e["kind"] == "IDENTIFIER" and e["name"] == "os"

    def selector(self, e):
        base = e["expr"]
        if self.is_os(base):
            if e["selector"] not in OS_VALUES:
                self.bad(e, "os." + e["selector"] + " as a value")
            return
        self.expr(base)

    def call(self, e):
        if e["has_spread"] or e["type_args"] or e["comptime_value_args"]:
            self.bad(e, "spread or type arguments")
        f = e["function"]
        args = e["args"]
        if f["kind"] == "IDENTIFIER":
            name = f["name"]
            if name == "append" and len(args) != 2:
                self.bad(e, "append of other than one element")
            elif name == "make":
                if len(args) != 2 or args[0]["kind"] != "SLICE_TYPE":
                    self.bad(e, "make of other than ([]T, n)")
                else:
                    self.type_of(args[0], e)
                    args = args[1:]
            elif name not in BUILTINS and name not in CONVERSIONS and name not in self.funcs:
                self.bad(e, "call of " + name)
        elif f["kind"] == "SELECTOR_EXPR" and self.is_os(f["expr"]):
            if f["selector"] not in OS_CALLS:
                self.bad(e, "os." + f["selector"])
        elif (f["kind"] == "SELECTOR_EXPR" and f["selector"] == "Write"
              and f["expr"]["kind"] == "SELECTOR_EXPR" and self.is_os(f["expr"]["expr"])
              and f["expr"]["selector"] in OS_FILES):
            pass
        else:
            self.bad(e, "call of a method or function value")
            return
        for a in args:
            self.expr(a)


def main(argv):
    if len(argv) < 4 or argv[1] != "--compiler":
        print("usage: goo0_subset.py --compiler BIN FILE...", file=sys.stderr)
        return 2
    compiler, files = argv[2], argv[3:]
    dumps = []
    for path in files:
        r = subprocess.run([compiler, "--emit-ast-json", path], capture_output=True, text=True)
        if r.returncode != 0:
            print("goo0-subset: %s: the compiler could not dump it (exit %d): %s"
                  % (path, r.returncode, r.stderr.strip()[:200]), file=sys.stderr)
            return 2
        dumps.append((path, json.loads(r.stdout)))
    # Struct and function names are package-wide, so collect them first.
    structs, funcs = set(), set()
    for path, dump in dumps:
        for f in dump["files"]:
            for d in f.get("decls", []):
                if d["kind"] == "TYPE_DECL" and d["decl_type"]["kind"] == "STRUCT_TYPE":
                    structs.add(d["name"])
                elif d["kind"] == "FUNC_DECL":
                    funcs.add(d["name"])
    total = 0
    for path, dump in dumps:
        c = Checker(path)
        c.structs, c.funcs = set(structs), set(funcs)
        with open(path, encoding="utf-8", errors="replace") as fh:
            c.check_text(fh.read())
        for f in dump["files"]:
            c.check_file(f)
        for line, col, reason in sorted(set(c.violations)):
            print("%s:%d:%d: goo0: %s" % (path, line, col, reason))
        total += len(set(c.violations))
    if total:
        return 1
    print("goo0-subset: OK (%d file%s)" % (len(files), "" if len(files) == 1 else "s"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
