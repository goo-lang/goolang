# Goo-0: the language

Date: 2026-12-12. Status: draft, for ADR 0008. The subset is gated: see "The
first gate" at the end.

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

Three gates hold the subset, all in `verify-core`:

- **Conformance.** `examples/goo0_conformance.goo` uses every construct above
  and every I/O form. It is a golden fixture: its expected output is what
  `go run` prints, and `bin/goo`'s build must print the same at -O0, -O2 and
  under `GOO_ARC_POISON=1`. Its stderr must contain the expected line, and its
  exit code must be 3. It sits at the top of `examples/` because only files
  there are golden fixtures.
- **The subset.** `tools/goo0_subset.py` is an allowlist checker: it reads
  `bin/goo --emit-ast-json` plus a scan of the source text (the dump decodes
  `'a'` and `0x61` to the same number), and refuses anything it does not
  recognise as Goo-0. `tests/goo0/reject/` holds one fixture per construct
  left out, each refused for the reason its first line names.
- **The walking skeleton.** `tests/goo0/skeleton.goo` is a Goo-0 program that
  writes an LLVM IR module. The gate compiles it with `bin/goo`, runs it,
  compiles its IR with the pinned clang, links that against
  `libgoo_runtime.a` the way `bin/goo` links, and requires the output
  `hello from Goo-0`. IR that calls a missing runtime symbol must fail to link.

`scripts/goo0_probe.sh` runs the last two (`//tests/probes:goo0_probe`), and
its `--self-test` (`//tests/probes:goo0_selftest`) proves the reject check
can go red.

## Stage 1

The stage-1 compiler lives in `stage1/`, one package in Goo-0, and is built
one stage at a time. Every Goo-0 program is a Go program, so Go's own front
end is each stage's oracle:

| stage | file | `stage1 MODE FILE` prints | oracle |
|---|---|---|---|
| lexer | `stage1/lexer.goo` | `tokens`: one token per line | `go/scanner`, through `tools/goo0_tokens.go` |
| parser | `stage1/parser.goo` | `ast`: one node per line, with go/ast's position | `go/parser`, through `tools/goo0_ast.go` |
| checker | `stage1/checker.goo` | `types FILE...`: every name's object, every expression's mode, type and constant value | `go/types`, through `tools/goo0_types.go` |
| emitter | `stage1/emitter.goo` | `emit FILE...`: the package as textual LLVM IR | none: each program's committed result, and `bin/goo`'s build (below) |

The gates:

- `//tests/probes:goo0_lexer_probe`, `goo0_parser_probe` and
  `goo0_checker_probe` (`scripts/goo0_stage1_probe.sh --stage
  tokens|ast|types`, with one self-test, `goo0_lexer_selftest`) subset-check
  `stage1/`, build it with `bin/goo` (with `GOO_ARC_RELEASE=0`: stage 1 never
  frees), and require its dump of every entry in the stage's corpus
  (`tests/goo0/token_corpus.txt`, `ast_corpus.txt`, `types_corpus.txt`) to
  equal the committed golden (`tests/goo0/tokens/`, `ast/`, `types/`). A
  types corpus entry may be a directory, one package: `stage1` is checked as
  one. Every construct
  Go accepts that Goo-0 leaves out is an error at the token that shows it:
  `tests/goo0/lex_reject/` holds one fixture for each token (a block comment,
  a raw string, `*=`, `map`, ...) and `tests/goo0/parse_reject/` one for each
  construct (a method, a label, a struct tag, an array, a function literal,
  ...). `tests/goo0/parse/` holds the parser's edge cases: go/parser's rule
  for which `{` opens a composite literal in an `if`, `for` or `switch`
  header, its split of a parameter list into names and types, the five
  precedence levels, elided composite types, and every statement form.
  The checker follows go/types' rules for untyped constants (a constant
  converts at its root only, a condition's comparison stays untyped bool,
  `:=` gives the default type, a typed constant must fit its type) and
  refuses what go/types refuses: an unused variable or import, a missing
  return, a redeclaration, a mismatched or unassignable type.
  `tests/goo0/check/` holds its edge cases, and `tests/goo0/type_reject/` its
  rejects, each declaring on its second line whether go/types refuses it too
  (a type error) or accepts it (Go that Goo-0 leaves out, such as `&x`).
- The Make gate `goo0-goldens-fresh` regenerates each golden with Go and
  requires it to equal the committed one, so a golden can never drift into
  stage 1's own output, requires go/parser to accept each parse-reject
  fixture, so each is refused for leaving Goo-0 and not for being a syntax
  error, and requires go/types to give each type-reject fixture the verdict
  it declares. It is in the Make half because Go is not an input of a Bazel test.
- `//tests/probes:goo0_emitter_probe` (`scripts/goo0_emit_probe.sh`, with
  `goo0_emitter_selftest`) builds each program in `tests/goo0/run/` with
  stage 1 (`stage1 emit`, then the pinned clang, then the gcc link `bin/goo`
  uses) at -O0 and at -O2. Each build must give the committed result
  (`NAME.stdout`, `NAME.stderr`, `NAME.exit`; absent means empty or 0), and
  the result of `bin/goo`'s build of the same program (`GOO_ARC_RELEASE=0`).
  The emitter is built in increments (the plan:
  docs/superpowers/plans/2026-12-14-goo0-emitter-plan.md). E1 emits
  integers, booleans, locals, control flow, calls and `os.Exit`. E2 adds
  strings (literals with `bin/goo`'s immortal header, `+`, comparison,
  `len`, indexing and slicing, `string(r)`), `[]byte(s)` and
  `os.Stdout.Write`/`os.Stderr.Write`. A failed index or slice prints
  `bin/goo`'s message, which names the path the compiler was given and the
  line the expression starts on. Every other construct is refused by name. Its lowerings are `bin/goo`'s: a zero
  divisor calls `goo_panic("integer divide by zero")` (Go's text is
  `runtime error: integer divide by zero`), a signed `x / -1` takes its own
  branch, and a shift guards its count. One difference: stage 1 compares a
  shift count with the width before narrowing it, where `bin/goo` narrows
  first, so `byte(1) << 256` is 0 (as in Go) from stage 1 and 1 from
  `bin/goo`. No program in `tests/goo0/run/` shifts by 256 or more.
  Regenerate with `bash scripts/goo0_goldens_fresh.sh --regenerate`.
