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

The files of `goostd/unicode/utf16`, `goostd/cmp`, `goostd/image/color` and
`goostd/image/color/palette` are the files of Go 1.27.4 with no change. The `Ordered` of `cmp` names `uintptr`, which
Goo does not have, so the term permits nothing. Go permits an interface, `error` or an array
as the type argument of `cmp.Or`, and Goo refuses them with a message.

`io.EOF` is one fixed object of the runtime (`goo_io_eof`), because the runtime
returns it from C. The variable `EOF` of `goostd/io` holds that object from the
start, so `err == io.EOF` is true for the end of a file and for a `Reader` in Goo.
`ERROR_VALUES` in `shim_signatures.c` names it for the checker, codegen and
`returns_fresh.c`. The object and its message have an immortal header, so a
release does nothing, and a function that returns `io.EOF` on one path still
gives a new error on another path to its caller. As in Go, a program can assign to
`io.EOF`. The runtime does not see that assignment.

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
tracked in #552, and that change must update this paragraph. `math` has seven
such functions (`Sqrt`, `Pow`, `Abs`, `Exp`, `Log`, `Sin`, `Cos`); `Tanh` and
the others are absent (#550).

`math` is part source and part shim. `goostd/math` holds the functions whose
result is exact by definition (`Floor`, `Round`, `Mod`, `Min`, `Max`, `Frexp`,
`FMA` and so on), copied from Go, so they equal Go bit for bit. The functions of
the C library and the four bit conversions stay in the shim. A name resolves to
an export of the source first, then to the shim. Inside such a package a bare
call of a shim function works (`Float64bits(x)` in `goostd/math`), because
`qualify_own_shim_call` makes it `math.Float64bits(x)`. The shim half is absent
when the package is the entry package, so its tests are external, in
`tests/stdlib/math`. The gate `package_test_probe` runs the tests of every
library package.

`os` is part source and part shim also. `goostd/os/file.go` holds the type `File` and
its methods. A method calls a shim function whose name begins with a small letter
(`fileWrite`), and only the source of the package can use that name. `os.Stdout` and
`os.Stderr` are fixed objects of the runtime (`goo_os_stdout`), with the layout of
`File` and an immortal header.

- A `File` holds a handle and not a descriptor. The table `src/runtime/file_table.c`
  gives the handle, and a handle of a closed file stays invalid.
- `Write` gives the count and the error of the system, with the text of Go. An empty
  write is one call too, so a full disk is an error there. The bytes of two calls of
  `Write` on one file do not mix. `fmt.Println` does not use that lock, so its text can go
  between the parts of a large `Write` to `os.Stdout`.
- A `Write` waits while a non-blocking pipe is full, as in Go.
- `ReadAt`, `WriteAt`, `Truncate`, `Sync`, `Close`, `Open`, `OpenFile` and `Rename` have
  the results and the texts of Go. `ReadAt` gives `io.EOF` when the file ends before the
  buffer is full. `Sync` of a directory keeps the names in it.
- ARC frees a buffer after a call of `ReadAt`, `WriteAt` or `Write`, because the methods
  only read or fill it (gate `os_file_heap_probe`). The `File` itself stays, as each local
  whose type has methods, and it has no finalizer. A program must call `Close`.
- `Close` does not wait for a call that is in progress. That call ends, and then the file
  closes. The descriptors 0, 1 and 2 never belong to a file that a program opens, so
  `fmt.Println` cannot write into a file after `os.Stdout.Close()`.
- `os.ErrInvalid`, `ErrPermission`, `ErrExist`, `ErrNotExist` and `ErrClosed` are fixed
  objects, as `io.EOF` is. `errors.Is` finds them behind an error of `os.WriteFile` and
  of `Write`. It does not find them behind an error of `os.ReadFile`: a `![]byte` holds a
  text and no error object.
- Differences from Go: there are no types `PathError` and `LinkError`, a call on
  `&os.File{}` gives `os.ErrInvalid`, where Go panics, and the permissions of
  `os.WriteFile` are an `int` and not an `os.FileMode`.

`math.Float64bits`, `Float64frombits`, `Float32bits` and `Float32frombits` have
no runtime function. Codegen emits one LLVM `bitcast`, so the bits are exact,
also those of a NaN, and a call allocates nothing. Goo source cannot read the bits
of a float, because Goo has no `unsafe.Pointer`.

A package that is copied from Go's library gets a target of
`scripts/heap_growth_probe.sh`, because the Go source expects a garbage collector
and Goo has none. The probe counts the blocks that a program allocates for N and
for 100N calls.

`math/rand` is a third kind: a Goo-AUTHORED package in `goostd/rand` with Go's
API, NOT vendored source. Its generator is SplitMix64, so a seed gives a
different sequence than Go's, and the shared generator starts at seed 1 (Go
before 1.20). `Read`, `ExpFloat64`, `NormFloat64` and `NewZipf` are absent.

`testing/crash` is Goo-authored too, and Go has no such package. Its source calls three
functions of the runtime (`src/runtime/confirmed.c`), as `os` does. The simulator
documentation (`simulation.md`) tells what it is for.

A shim package that exports a TYPE WITH A METHOD SET (`sync.Mutex`,
`time.Time`, `testing.T`) cannot use the signature table — it has
no way to spell a receiver — so it gets a bespoke `seed_<pkg>_package_exports`
in `src/types/package_exports.c`. `imported_package` in `src/types/package_checker.c` calls it
for each file that imports the package.

A seeded method has no Goo source, so it is not in a vtable. A type that programs put
in an interface needs a source half, as `os.File` has.
