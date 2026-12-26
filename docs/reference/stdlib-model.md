# Standard library model

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## Stdlib model

Two layers, both gated by `scripts/check_stdlib_coverage.sh` in verify-core:

- **C shim packages** (`fmt`, `os`, `time`, `sync`, ...): declarative
  signature table in `src/types/shim_signatures.c`, implementations in the
  runtime archive (`src/runtime/`).
- **Vendored source packages** (`strings`, `strconv`, `unicode/utf8`, `io`,
  `bytes`, ...): real Goo/Go source under `goostd/`, resolved via GOOROOT
  (bare import = GOOROOT-then-local; `./name` = source-dir only).

`os.ReadFile` returns `![]byte`, as Go's returns `[]byte`, so `data, err :=
os.ReadFile(p)` ports unchanged; convert with `string(data)`. It returned
`!string` until 2026-12-12, so older Goo code that compares or concatenates
the result as a string needs `string(...)`. The slice takes over the runtime's
read buffer (no copy).

`os.ReadLine()` returns one line of standard input as `!string`, without its
line ending. It removes the `\n` AND a `\r` before it, so a CRLF file and an LF
file give the same lines. This is by design (owner decision, 2026-12-20): a
caller that needs the raw bytes reads with `os.ReadFile`. It is a Goo function
with no Go equivalent.

`math.Log` (and each `math` function that the C library backs) can differ
from Go's in the last bit: Goo calls the C `libm`, and Go has its own code.
Measured 2026-12-20 on main at 904f5475, 100,000 inputs: 7,322 results of
`math.Log` differ by one unit in the last place, and glibc equals Goo on all
of them. This is an expected library difference, not a defect (owner decision
D4, 2026-12-20). A test compares with a tolerance, never bit for bit, unless
a fixture says that it needs identical bits. A port of Go's algorithms is
tracked in #552, and that change must update this paragraph. `math` has nine
functions (`Sqrt`, `Pow`, `Abs`, `Min`, `Max`, `Exp`, `Log`, `Sin`, `Cos`);
`Tanh` and the others are absent (#550).

`math/rand` is a third kind: a Goo-AUTHORED package in `goostd/rand` with Go's
API, NOT vendored source. Its generator is SplitMix64, so a seed gives a
different sequence than Go's, and the shared generator starts at seed 1 (Go
before 1.20). `Read`, `ExpFloat64`, `NormFloat64` and `NewZipf` are absent.

A shim package that exports a TYPE WITH A METHOD SET (`sync.Mutex`,
`time.Time`, `testing.T`, `os.File`) cannot use the signature table — it has
no way to spell a receiver — so it gets a bespoke `seed_<pkg>_package_exports`
in `src/types/type_checker.c`. `imported_package` in the same file calls it for each
file that imports the package.

A seeded method has no Goo source, so nothing implements it. Codegen emits an
ADAPTER under the ordinary mangled package symbol
(`codegen_get_or_emit_shim_method_adapter`), which is what lets the direct
method-call path and the interface thunk builder both resolve it with no
special case. `os.File.Write` is the first.
