# Goo-0: the language

Date: 2026-12-12. Status: draft, for ADR 0008. Nothing here is verified by a
gate yet; the conformance fixture at the end is the first gate to write.

## The rule that sizes it

Goo-0 is the language the stage-1 compiler is written in, and the language
stage 1 compiles. So it is **closed under self-compilation**: anything the
compiler's source uses, the compiler must implement. A library is part of the
language unless it is itself written in Goo-0. That rules out every `goostd`
package (`sort` needs methods and an interface, `strings.Builder` and `bytes`
need methods, `strconv` spreads with `...`) and `fmt` (variadic `any`
arguments). The compiler writes its own helpers (integer to text, hashing,
byte comparison) in Goo-0.

Every Goo-0 program is also a Go program with the same output, so the C
compiler and `go run` are both oracles.

## What is in it

**Source.** One package, `package main`, in one or more `.goo` files of one
directory. The only import is `"os"`. Comments are `//` only. Semicolons are
inserted as Go inserts them.

**Literals.** Decimal integers; character literals (`'a'`, `'\n'`); string
literals with the escapes `\n \t \\ \" \'` only; `true`, `false`, `nil`.

**Types.** `int` (64-bit, wrapping), `byte`, `bool`, `string`, `[]T`, named
structs (`type Node struct { ... }`), and `*S` where `S` is a named struct.
No other named types, arrays, maps, interfaces, function types or channels.

**Declarations.** At package level: `const` (with `iota`), `type` and `func`
only, so there is no package-level `var` and no initialization order. In a
function: `var x T` (zero value), `x := e`, and `a, b := f()`.

**Expressions.**
- operators: `+ - * / %`, `& | ^ << >>`, `== != < <= > >=`, `&& || !`,
  unary `-`;
- indexing `s[i]` (a string yields a `byte`), slicing `s[i:j]`;
- field access `x.f`, which dereferences a pointer automatically;
- calls of top-level functions (recursion allowed);
- composite literals `S{f: e}` and `[]T{e, ...}`, and `&S{...}`, the only
  way to make a pointer;
- conversions `string(b)`, `[]byte(s)`, `int(b)`, `byte(i)`.

There is no `&x` on a variable and no `*p` expression. Every pointer comes
from `&S{...}`, so no local is address-taken.

**Builtins.** `len(x)`, `append(s, e)` (one element), and `make([]T, n)`.
Not `cap`, `copy`, `new`, `delete`, `panic`, `print` or `println`. Goo's
`println` writes to stdout and Go's to stderr, so a program using it would
not be a Go program with the same output.

**Statements.** Assignment `=`, `+=`, `-=`, `i++`, `i--`; `if` / `else`;
`for {}`, `for cond {}`, `for init; cond; post {}`; expression `switch` with
constant case lists and `default` (no fallthrough, no init statement); and
`break`, `continue`, `return`. No `range`, labels, `goto`, `defer` or `go`.

**Functions.** Top-level only, with any number of parameters and results.
No methods, closures, variadic parameters or function values.

## I/O: five primitive forms

Stage 1 recognizes these call forms by name, as the C compiler's shim table
does, and lowers each to one runtime call:

| Form | Use |
|---|---|
| `data, err := os.ReadFile(path)` | read the source |
| `err := os.WriteFile(path, data, 420)` | write the `.ll` output; 420 is 0644, since Goo-0 has decimal literals only (needs the `[]byte` WriteFile change) |
| `os.Args` | the command line |
| `os.Exit(code)` | the exit status |
| `os.Stdout.Write(b)`, `os.Stderr.Write(b)` | output and diagnostics, as statements |

`error` exists only as these results, and the only thing a program does with
one is compare it with `nil`.

## Left out on purpose

Maps, methods, interfaces, closures, generics, goroutines and channels,
`defer`, `range`, arrays, named non-struct types, floats, `fmt`, the `goostd`
packages, and Goo's extensions (`!T`, `?T`, enums and `match`, comptime,
arenas). Any of them can come back once stage 1 compiles itself, each as a
gated change.

## The first gate

`examples/goo0/conformance.goo` uses every construct above once, and every
I/O form, and prints a checksum. The gate builds it with `bin/goo` and with
`go run`, and requires the same output from both. A reject list holds one
fixture per construct left out; that list is the subset's reject gate.
