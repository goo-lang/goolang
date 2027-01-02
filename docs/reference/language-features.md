# Language features

Moved verbatim from `CLAUDE.md` on 2026-12-22. Update this file, not `CLAUDE.md`, when the facts change.

## Key Features (verified — every item is probe-gated in make verify-core)

- **Go-compatible core**: functions/methods/interfaces (method-set
  enforcement), structs + embedding (incl. qualified `sync.Mutex` and an
  embedded INTERFACE, which promotes its method set and dispatches
  dynamically — Go's `sort.Reverse` shape), an interface that embeds an
  interface of its own package or of another one (`io.Writer` in the form of
  `hash.Hash`),
  packages (shim + vendored + local), goroutines/channels/select/close,
  defer (incl. in-loop), switch/type-switch, slices/maps/strings, os.Args,
  Go-parity nil and exit semantics.
- **Defer runs on panic** (#528): each function with a `defer` owns a
  `goo_defer_frame_t`, linked into a per-goroutine chain at entry and unlinked
  by `goo_defer_run` at each exit (`src/runtime/defer.c`). `goo_panic` and
  `goo_panic_n` end in `goo_panic_finish`, which runs the chain
  (`goo_defer_unwind_all`) and exits with code 2. There is no `recover()`. A
  panic inside a deferred call exits at once, and `os.Exit`, the deadlock
  abort, a stack overflow, a failed `GOO_ASSERT` and `GOO_PANIC_ABORT=1` run
  none. A runtime function MUST release its lock before it calls `goo_panic`,
  or a deferred call that takes the lock hangs. Gated by
  `//tests/probes:defer_panic_valgrind_probe` (15 programs under valgrind),
  the `defer_panic_*` golden fixtures and `//tests/unit/runtime:defer_test`.
- **`defer` and `go` with a package function** (#777): both store the values of
  the arguments when the statement runs, and a thunk emits the original call
  later. A text literal stays in the call, because `Printf` reads its format at
  compile time. `go` still refuses a function value with arguments, a method
  with a pointer receiver or of an interface, and a builtin function. Gated by
  the golden fixtures `defer_printf_probe` and `go_package_function_probe`.
- **Named results and defer** (#565): `return v` stores `v` in the named
  results, runs the deferred calls, and returns what the results then hold
  (`codegen_emit_return`). A bare return where a local hides a result is an
  error, as in Go. Gated by the `defer_named_result_*` golden fixtures.
- **`g(f())` with several results** (#584): the checker writes `S(g(f()))` as
  `r1, r2 := f()` and `S(g(r1, r2))` (`bind_results_as_arguments`). The call
  moves in front of its statement, so the statement must evaluate it always,
  once, and first (`src/types/eval_order.c`). Goo refuses the other legal
  positions with an error: after another call, behind `&&`, `||` or an
  `else if`, in the condition of a loop, in a package variable, in a map
  literal, and in a labelled statement. Gated by `multi_result_args_probe.goo`
  and `tests/golden/reject/multi_result_arg*`.
- **Code before main**: a package can have many `init` functions. The start code
  (`src/codegen/start_codegen.c`, function `goo.start`) gives the variables of a
  package their values, in the order of `init_order.c`, and then runs its `init`
  functions, files in name order, test files last. The packages follow Go's rule: again
  and again, the package with the smallest import path among those whose imports are
  complete. `import _ "p"` runs the code of `p` and binds no name. A freestanding
  object and `--emit-qasm3` refuse an `init` function and the start code of a
  package. Gated by the `init_func_*` and `pkg_var_init_*` golden fixtures.
- **A slice of an array** (`a[1:3]`, `s.arr[1:3]`) shares the memory of the array, and
  `p[i]` and `p[1:3]` work for a pointer `p` to an array. The checker writes `a[1:3]`
  as a slice of `&a`, and `p[i]` as `(*p)[i]`, as the Go specification defines them. An
  array with no storage of its own is refused, as in Go: the result of a call, a
  literal, and a value in a map. A slice of qubits is refused, and so is a slice in an
  `fpga_` function. Not supported: `len(p)` for a pointer to an array (use `len(*p)`),
  `new([3]int)`, an assignment through a slice expression (`s[1:][0] = v`), and a path
  that starts at a call, a channel receive or a type assertion (`f().arr[1:3]`, as for
  `&f().arr`). Give the slice or the result a name first.
- **Error unions** `!T` with `try`/`catch` (incl. value-yielding `catch =>`)
- **Nullable types** `?T` with `if let` / nil comparison
- **Comptime** blocks/values and inference-only monomorphized generics. A
  `comptime const` can call a function: comptime evaluates numbers, strings and
  bools, declarations, assignments (`=`, `+=`, `++`, `a, b = b, a`), `if`,
  `for` with `break`, `continue` and `return`, and calls of functions in the
  same package. The rule is that the constant equals the same call at run time.
  Where comptime cannot give that value it refuses the constant, and the error
  names the cause and its position. The constant that a call gives must be an
  integer. Comptime refuses arrays, slices, structs, `switch`, `range`, labels,
  `defer`, conversions, builtin functions, named results, and package variables
  and constants. It also refuses a `:=` that reuses a name with a value of a
  different type, because the run time reads that name with the wrong type.
  One loop has a limit of 1,000 iterations, and one constant has a limit of
  1,000,000 steps. Gated by the `comptime_*_probe.goo` golden fixtures and
  `tests/golden/reject/comptime_*`.
- **Arena regions** `arena { ... }` with escape-analysis auto-promotion
- **Interface-target assertions** (`x.(I)`, `v, ok := x.(I)`, `case I:`) and
  **conversions from one interface type to another** read a table of the dynamic
  type. Each type descriptor points to a row of vtables, one for each interface
  that the program converts to (`src/codegen/interface_convert.c`). The compiler
  fills the rows after the last function body, so a package sees a type that
  main declares, and main sees a type that a package does not export. A method of
  a shim type (`sync.Mutex.Lock`) has no function to put in a vtable, so `x.(I)`
  gives false for it. `os.File` is Goo source, so its methods work.
- **`goo test`**: runs `func TestXxx(t *testing.T)` in a package's `_test`
  files, with Go's output format and exit status (see the section above)
- **`io.Writer`**: `os.Stdout`/`os.Stderr` are real `*os.File` values, and
  `bytes.Buffer` is the second implementation. `fmt.Fprint/Fprintln/Fprintf`
  take any writer, including a user-defined one.
- **Conversion to a declared type**, of this package (`IntSlice(x)`) or of an
  imported one (`time.Duration(n)`): a number, a string, a bool, a slice, a map
  or a struct with the same fields. The result of a slice or a map conversion
  shares the memory of its operand. Refused so far: an interface, a function and
  a pointer type, `string(x)` and `bool(x)` for a declared string or bool, and a
  conversion as the length of an array. `qir.Qubit(q)` is refused by design,
  because it would give a qubit two owners. Gated by
  `examples/imported_type_conversion.goo` and
  `tests/golden/reject/conversion_*`.
- **`==` and `!=` with an interface** on one side or on both, in an expression, in a `switch` and
  in a struct field: the same dynamic type and equal dynamic values. A dynamic type without `==`
  panics (`comparing uncomparable type T`). A comparison allocates nothing. `any == error` is
  refused so far, because an `error` is not an interface value in Goo. Gated by
  `examples/iface_equality.goo` and `tests/golden/reject/iface_*`.
- **Type sets** as constraints: `[T interface{ ~int | ~string }]`, or a declared interface with
  such a union. The call checks each type argument, and `<`, `<=`, `>` and `>=` on two values of
  `T` need a set where each term has them. A term is a predeclared bool, string, integer or float
  type. `uintptr` is permitted and adds nothing, because Goo has no such type. A type set beside
  a method or an embedded interface is refused. Arithmetic on `T`, and a comparison of a `T` with
  a constant (`x > 0`), are refused too.
- **`comparable`** as a constraint. `==` and `!=` on two values of `T` need it or a type set. Go
  permits an interface, `error` or an array as the type argument, and Goo refuses them so far.
  A `switch` on a `[T any]` value is permitted, which Go refuses, and each instance checks its type.
- **Generic functions of a package**: `cmp.Compare(a, b)` and `cmp.Compare[float64](1, 2)`, also in
  a `go` and a `defer` statement. An instance sees the names of the package that declares the
  function. A generic function as a value (`f := cmp.Compare[int]`) is refused.
- **Variadic generic functions**: `func Or[T comparable](vals ...T) T`, called with values or with
  `xs...`. A `nil` beside another argument does not take its type (`Or(nil, p)` is refused).
- **LLVM-based code generation** with real -O1/2/3 pipelines (differential
  gate proves -O2 IR differs and behavior matches)

The Task #22-era type-system frameworks (constraint inference, concept
generics, HKT, type-level programming, protocol-oriented programming) are
NOT in `bin/goo` (unlinked in P5.6, kept only behind standalone test
targets) — do not describe them as shipped features.

## Package variables with no start code

Most initial values of a package variable run in the start code, before `main`. These
forms do not, so a freestanding object and a quantum circuit can have them:

- a constant and a composite literal of constants: `-5`, `1 << 2`, a name, `uint16(300)`,
  `"a" + "b"`, `[]Range{{'A', 'Z', 1}}`. The value is data that the program can write to. A
  few constant expressions still need code: an operation on `bool` values or on floats that
  have a type, and an integer with a part outside 64 bits (`1<<64 - 1`).
- `errors.New(text)` with a constant text: the error is data of the program, as `io.EOF`
  is, and it takes no heap block. Two such errors with one text are two errors.
- `var _ I = T{}` and `var _ I = (*T)(nil)`, which only ask the type checker a question

## Imports and package names

The name of a package is not unique in a program. Its import path is.

- An import binds a name in its own file only. Two files can give one name to two
  packages. A second package with the same name in one file, and a declaration with the
  name of an import, are errors, as in Go.
- `p`, `./p` and `.//p/` are one package, and so are `unicode/utf8` and `utf8`. A user
  directory with the path of a standard package keeps its `./`: `./strings`.
- The checker writes the import path into each node that names a package, and code
  generation reads only that path (`type_checker_named_package`). A pass that compares the
  name before a dot, or `Package.name`, takes one package for another (#654, #657, #659).
- A symbol is `goo_pkg__<import path>__<name>` (`codegen_pkg_mangled_symbol`). A `_` in the
  path that could look like the separator is `%5f`, and `%` is `%25`.
- `pkg.Name` is the storage of the package itself, as in Go: a program can read it, write
  it and take its address (#593). When a package is generated, each exported name gets
  its global or its constant (`Variable.emitted_value`), and `codegen_package_variable`
  gives that global to the importer. A constant, a function and a name with a small
  letter are refused. A shim package has no Goo source and no such storage, so
  `os.Args = x` is refused, and Go accepts it.

## Order of evaluation

The Go specification does not set the order of a variable read and a call in one expression.
Goo follows the Go compiler (`src/codegen/evaluation_order.c` has the rules, and
`src/codegen/held_calls.c` applies them):

- The calls run first, in the order of the source. Then the variables, fields and elements
  are read. `x + f()` adds the `x` that `f` leaves.
- These run in the order of the source, as a call does: a receive, a type assertion, a slice
  expression, `len`, `append`, `&&`, `||`, and in Goo also `try`, `catch` and `x++` as a
  value. Their own operands follow the first rule.
- A statement with more than one expression, for example `return x, f()`, runs all of its
  calls first. Each entry of a map literal is one unit.
- Go copies some values in the order of the source when it puts them in an interface:
  `f(x == 1, g())` with an `any` parameter compares the `x` before `g` changes it. This is
  true for a value with no address (`a == b`, `T{x}`, `&T{x}`, `m[k]`), but not when it is a
  string, a slice, or a number of 2, 4 or 8 bytes. A map key that is not a string or such a
  number has the same rule.
- Go has two orders for a local variable that goes into an interface, and for a map literal
  with interface values: one when it inlines the call, and one when it does not. Goo has the
  second one, that of `go build -gcflags=-l`.
- When both sides of an assignment fail, the value stops the program and not the target:
  `s[k] = s[r]` names `r`. In `s[k] += s[r]` it is the target, but not for a map.
- A tuple assignment evaluates its values before it checks its targets. When two parts of
  one tuple assignment fail, Go can report the other one: its order depends on the variables
  that the statement stores into.

Gated by `examples/read_after_*.goo`, `examples/read_into_interface.goo` and
`examples/fault_order_*.goo`, and by the random programs of `tools/go_compare.py`.

## Two integer types

Two integers of different types need a conversion, as in Go (#646). This is so for an
operator, an assignment, an argument, a result, an element, a field, a map key and a
channel. An untyped constant takes the type of the other side, and it must fit. A typed
constant (`const k int8 = 5`) needs a conversion, also when its value fits.

The limits:

- `int` and `int64` are one type in the checker, and `uint` and `uint64` are one type. Goo
  compiles `i + w` for an `int` and an `int64`, and Go refuses it. No value changes, because
  both have 64 bits. For an `any` that holds an `int`, `a.(int64)` succeeds, and in Go it
  fails. A type switch with a `case int64` takes that value too, and a switch with both
  `case int` and `case int64` is refused (`duplicate case type`).
- The arguments of a call through a field (`s.f(x)`) or through a result (`mk()(x)`) have no
  check. The value takes the width of the parameter.
- An integer goes into a float, and `float32 + float64` compiles. Go refuses both.

`tests/golden/reject/int_mixed_*` has one refused program for each place, and
`examples/int_mixed_legal_probe.goo` has the legal forms.

## Channel directions

`chan<- T` is a send-only channel and `<-chan T` is a receive-only channel, with the
rules of Go. Only the checker knows a direction: the runtime has one kind of channel.

- A `chan T` converts to a channel with one direction where a value gets a type: an
  assignment, an argument, a result, a field, or an element. The reverse is an error, and
  so is `[]chan T` for `[]<-chan T`.
- A receive or a `range` needs a channel that is not send-only. A send or `close` needs a
  channel that is not receive-only.
- `<-` belongs to the leftmost `chan`: `chan <-chan T` is `chan<- (chan T)`. Write
  `chan (<-chan T)` for the other type. Goo accepts parentheses only around the element
  of a channel, and not around other types.
- The direction is a part of the type in an interface value, a type switch and a method
  signature.
- `time.After` gives `<-chan time.Time`.
- Not supported: a conversion with parentheses, `(<-chan T)(c)`. Assign the channel to a
  variable of that type.
- A type parameter gets its type from the first argument, and a later argument does not
  convert: `f(r, c)` is refused for `func f[T any](a, b T)` if `r` is a `<-chan int` and
  `c` is a `chan int`. Assign `c` to a `<-chan int` first.

Gated by `examples/chan_directions.goo`, `tests/golden/reject/chan_*` and
`//tests/unit/types:channel_direction_test`.

## `//goo:noheap`

A function with this comment directly above it never allocates and never releases memory, and the
compiler proves it. Go ignores the comment, so the file stays valid Go.

    //goo:noheap
    func (r *Ring) push(t Transfer) bool { ... }

The proof reads the code that codegen emitted, before the optimiser, and follows each call. When a
call can reach the heap, the program does not compile. The error names the statement in the marked
function, the calls on the way and the reason:

    error: 'total' is marked //goo:noheap, but it calls size, which calls label, where + on two strings allocates

- Refused: `new` and `&T{}` on the heap, a local that the compiler puts on the heap, `append`,
  `make`, `+` on strings, a closure, `go`, `defer`, a channel, a map (only `len` is permitted), and
  each release of memory.
- Refused because the compiler cannot see the function: a call of a function value or of an
  interface method, and an `extern "C"` function.
- Permitted: a call that ends the program, for example the panic of an index check.
- A generic function is checked for each of its instances. One that the program never uses has no
  instance, so nothing is checked.
- A parameter whose address the function takes is always on the heap. Copy it to a local first.
- The proof is not about the stack, and it gives no bound for the time of a function.

A `//goo:` comment with another name, or at another place, is an error, so a spelling mistake does
not look like a proof. The forms `// goo:noheap`, `//go:noheap` and `/*goo:noheap*/` are errors too. `src/codegen/no_heap.c` lists the runtime functions that use no heap, and
`//tools:no_heap_list_test` follows each of them in the object code of the runtime. Fixtures:
`examples/noheap_directive_probe.goo` and `tests/golden/reject/noheap_*.goo`.

## `extern "C"`

`extern "C" func toupper(c int32) int32` declares a C function. `extern` stays an
ordinary identifier, and `gofmt` rejects such a file. The rules are in
`src/types/extern_check.c`, and the code is in `src/codegen/extern_decl.c` and `src/codegen/extern_codegen.c`.

- The types that cross are the integers with a fixed width, `float32`, `float64`, `bool`,
  `*T`, and named types over these. `size_t` is a type of an extern declaration only:
  `uint64` in Goo, with the width of a pointer at the call. A value that does not fit panics.
  `int`, and a pointer to it, is refused, because C `int` has 32 bits. The checker does
  not look into a struct, or at a pointer in the variable part: an `int` there has 64 bits.
- A `string` parameter takes only a constant string.
- `args ...any` makes a C variadic call. An integer constant has 32 bits. `int` and `int64`
  are one type in the checker, so a 64-bit value is written `int64(x)` or `uint64(x)`. Each
  float is a `double` there, also a `float32`, as in C.
- **Goo does not read a C header.** Each parameter and the result must have the width and the
  kind of the C function. With `float32` for a C `double`, or an integer for a float, the
  call compiles and the value is wrong, with no message.
- For BLAS, declare the `cblas_` functions. A Fortran function with a `REAL` result, such as
  `sdot_`, returns a C `float` from one Fortran compiler and a `double` from another.
- A kernel target (`--target`) refuses a float in an extern declaration and in the variable
  part. Goo has soft floats there. On i386, C returns a float in a floating-point register,
  and soft floats do not use one.
- The symbol is the C name, also in an imported package. A C function can only be called.
- A pointer that goes to C escapes, and Goo does not release a result of C. In a
  freestanding object, take the address of a package variable: a local that escapes needs
  the heap.
- C runs outside the scheduler: a C function that blocks holds its worker thread, and
  `--sim` neither orders nor replays what it does. One seed gives one schedule of the Goo
  part. A library with its own threads, or with another result in each run, still differs.
