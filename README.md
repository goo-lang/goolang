<div align="center">

# Goo Programming Language

**A Go-compatible language with no garbage collector that replays concurrent and quantum programs exactly.**

[![License: Apache-2.0 WITH LLVM-exception](https://img.shields.io/badge/License-Apache--2.0%20WITH%20LLVM--exception-blue.svg)](LICENSE)
[![Implementation: C23](https://img.shields.io/badge/Implementation-C23-00599C.svg)](https://en.cppreference.com/w/c/23)
[![Backend: LLVM 23.1.5](https://img.shields.io/badge/Backend-LLVM%2023.1.5-orange.svg)](https://llvm.org/)
[![Quantum: QIR 1.0 & OpenQASM 3](https://img.shields.io/badge/Quantum-QIR%201.0%20%7C%20OpenQASM%203-6929C4.svg)](#quantum-computing--hardware-verification)
[![CI](https://github.com/goo-lang/goolang/actions/workflows/bazel.yml/badge.svg?branch=main)](https://github.com/goo-lang/goolang/actions/workflows/bazel.yml)

[Overview](#overview) · [Features](#what-goo-adds-to-go) · [Quick Start](#quick-start) · [Known Limits](#known-limits) · [Language Tour](#language-tour) · [Quantum Computing](#quantum-computing--hardware-verification) · [Stdlib Coverage](#standard-library-coverage) · [Verification](#verification-architecture)

</div>

---

## Overview

**Goo** keeps Go's syntax, fast compilation and CSP concurrency. It replaces the garbage collector with reference counting, and it adds a simulator that replays a concurrent program from a seed, error unions, compile-time evaluation and quantum circuits:

- **Exact replay:** `goo test --sim --seeds=500` runs a test under 500 schedules. One seed gives one schedule and one trace, byte for byte, so a deadlock that occurs once in a thousand runs occurs each time that you use its seed. The simulator covers goroutines, channels, locks, timers, the network of package `far` and the sampling of package `quantum`. It does not look for data races on plain memory. The rules are in [simulation.md](docs/reference/simulation.md).
- **Go superset, in progress:** the goal is that valid Go is valid Goo, with a few [deliberate exceptions](docs/GO_SPEC_CONFORMANCE.md). Goo is not there yet: it compiles and runs [241 of 794 programs](#go-test-corpus-pass-rate) of Go's own tests, and the [known limits](#known-limits) name the everyday Go that it refuses. `.go` and `.goo` files can be in one program.
- **No garbage collector:** Automatic Reference Counting (ARC) paired with compile-time parameter, block, and local escape analysis (`src/types/*_escape.c`) elides retain/release traffic on non-escaping values, complemented by lexical `arena {}` regions.
- **Compile-Time Evaluation (`comptime`):** a `comptime const` can call a function with loops and recursion on numbers, strings and bools, and the call gives an integer. A function can have `comptime` integer parameters, and each value gets its own instance (`func kernel[T any](comptime n int, ...)`). `comptime` refuses arrays, slices, structs, `switch`, `range` and a compare of strings, and a type is not a value.
- **Type-Safe Error Unions & Nullables:** Explicit `!T` error unions (`try` / `catch`) and `?T` optional types (`if let`) eliminate unchecked `nil` dereferences and boilerplate `if err != nil` chains.
- **First-Class Hybrid Quantum–Classical Compilation:** Compile-time linear `qir.Qubit` ownership (`src/types/qir_ownership.c`) enforces the quantum no-cloning theorem, distinct multi-qubit operands, and safe uncomputation, lowering directly to **QIR 1.0 Adaptive Profile** (`--emit-qir`), **OpenQASM 3.0** (`--emit-qasm3`), or native binaries linked against an embedded 16-qubit deterministic statevector simulator (`src/runtime/qir_sim.c`).

### One Front-End, Poured Into Each Hardware Mold

Instead of Python for circuits, C++ for host decoders and OpenQASM or QIR for the QPU, one Goo front-end checks the contract of each target and lowers to its backend. The FPGA backend is a prototype on the roadmap, and no tool has made hardware from its output yet:

| Target Hardware | Goo Backend | Compile-Time Contract Enforced |
| :--- | :--- | :--- |
| **CPU** *(Host / ms-cycle QEC)* | LLVM 23.1.5 native (`-O2`) | No-GC ARC + escape-analysis elision + lexical `arena {}` regions |
| **QPU** *(Trapped-Ion / Superconducting)* | `--emit-qir` / `--emit-qasm3` | Linear `qir.Qubit` (no cloning, no aliasing, safe uncomputation) |
| **FPGA** *(Sub-µs QEC / Control — roadmap)* | `--emit-mlir` → CIRCT → `.sv` | Zero-alloc, fixed arrays, statically bounded loops |
| **Laptop** *(Pre-Flight Verification)* | Embedded `qir_sim.c` & `AerSimulator` | Deterministic native & noisy-ISA execution before touching hardware |

> [!NOTE]
> Goo is an independent compiler engineering project. It is **not** affiliated with, sponsored by, or endorsed by Google LLC or the Go project. "Go" and the Go gopher are trademarks of Google LLC.

---

## What Goo Adds to Go

Automated gates in `make verify-core` check every capability below:

| Capability | Surface Syntax | Compiler Pass / Lowering | Status |
| :--- | :--- | :--- | :---: |
| **Error Unions** | `func parse(s string) !int`, `try`, `catch err { ... }` | `src/codegen/error_union_codegen.c` | ✅ Verified |
| **Nullable Types** | `var p ?int`, `if let v = p { ... }` | `src/codegen/nullable_codegen.c` | ✅ Verified |
| **Compile-Time Evaluation** | `comptime const`, `func f(comptime N int)` | `src/comptime/`, `src/codegen/monomorphize.c` | ✅ Verified |
| **Generics** | `func Map[T, U any](s []T, fn func(T) U) []U` | `src/codegen/monomorphize.c` | ✅ Verified |
| **No-GC Ownership & Escape Elision** | Automatic ARC + `owned` / `borrowed` + `arena {}` | `src/types/param_escape.c`, `block_escape.c`, `release_decision.c` | ✅ Verified |
| **Exact Replay** | `goo run --sim --seed=7`, `goo test --sim --seeds=500` | `src/runtime/sim/` | ✅ Verified |
| **CSP & Data-Parallel Lanes** | `go`, `chan`, `select`, `lanes.Map`, `lanes.RunFar` | `src/runtime/concurrency.c`, `far_transport.c`, `goostd/lanes/` | ✅ Verified |
| **Linear Quantum Types & QIR/QASM3** | `import "qir"`, `--emit-qir`, `--emit-qasm3` | `src/types/qir_ownership.c`, `library_call_codegen.c`, `qasm3_codegen.c` | ✅ Verified |

---

## Quick Start

### Download Goo 0.1.0

You need Linux on x86-64, glibc 2.38 or later (Ubuntu 24.04, Debian 13) and `gcc`.

```bash
curl -LO https://github.com/goo-lang/goolang/releases/download/v0.1.0/goo-0.1.0-x86_64-unknown-linux-gnu.tar.gz
tar xzf goo-0.1.0-x86_64-unknown-linux-gnu.tar.gz
export PATH="$PWD/goo-0.1.0-x86_64-unknown-linux-gnu/bin:$PATH"
goo help
```

The [release page](https://github.com/goo-lang/goolang/releases/tag/v0.1.0) has the hash of the archive. With this package, write `goo` in place of `./bin/goo` in the commands below.

### Prerequisites to Build From Source

Goo builds on **Linux x86-64**. The pinned LLVM toolchain and sysroot name only `linux-x86_64` (`MODULE.bazel`), and CI runs on Ubuntu 24.04 only. The build is not tested on macOS or on another CPU.

- **`git`** and **GNU Make** (4.3 or later: the `Makefile` uses grouped targets).
- **Bazel through [`bazelisk`](https://github.com/bazelbuild/bazelisk)**, installed as `bazel` on `PATH`. `make lexer` is a wrapper over Bazel and stops with `bazel not found; install bazelisk` without it. `.bazelversion` pins Bazel 9.2.0.
- **Bison** (the Bazel build runs `bison` on `src/parser/parser.y`; the grammar comments name 3.8).
- **A host C toolchain (`gcc` on Linux) on `PATH`.** The compiler itself needs none to build, but `bin/goo` forks `gcc` to link every program that it compiles. `--linker <prog>` names another one.
- **No host LLVM.** Bazel downloads a pinned LLVM 23.1.5 and a pinned Ubuntu 24.04 sysroot, and the compiler links that LLVM. A host `llvm-config` is not read.
- **Network access, disk and time for the first build.** The first build downloads a pinned LLVM archive of about 2 GB, which extracts to about 12 GB in Bazel's cache under `~/.cache/bazel`, plus the 14 MiB sysroot. A later build in the same cache does not download again.
- **glibc 2.38 or later at run time.** `bin/goo` and the programs that it links need it.

`python3` is only a tool for the verification gates (`make verify-core`), which also need valgrind, clang, go, cmake, cppcheck and clang-tidy. A plain `make lexer` does not need them.

### Build the Compiler

```bash
git clone https://github.com/goo-lang/goolang.git
cd goolang
make lexer   # runs Bazel; installs bin/goo and lib/libgoo_runtime.a
```

`make lexer` is a wrapper over `bazel build //src/compiler:goo //src/runtime:goo_runtime_archive`, so `bin/goo` is the Bazel binary. The first run downloads the toolchain (see above) and takes the longest. A second run with no change copies nothing.

### Compile, Run, and Test

```bash
# Compile and execute a single program
./bin/goo run examples/hello.goo

# Build an optimized native binary (-O2 runs LLVM's new pass manager pipeline)
./bin/goo -O2 examples/qir_bitflip_qec_probe.goo -o bitflip_qec
./bitflip_qec

# Run a package's *_test.go / *_test.goo test suite
./bin/goo test ./goostd/sort

# Emit QIR 1.0 Adaptive Profile LLVM IR or OpenQASM 3.0
./bin/goo --emit-qir   examples/qir_teleport_probe.goo -o teleport.ll
./bin/goo --emit-qasm3 examples/qir_teleport_probe.goo -o teleport.qasm
```

---

## Known Limits

These limits come from `docs/reference/` and the open GitHub issues. They hold today.

- **Reference cycles leak.** Memory is ARC, and no cycle collector exists.
- **A local whose type has a method set is not released** (`sync.Mutex`, `bytes.Buffer`, `os.File`, a user struct with methods). A call to a function that the escape analysis cannot see also keeps its arguments alive. Both leak memory and are sound.
- **No local of a method is released**, and an unbound temporary (`len(strings.ToUpper(x))`) has no release site.
- **`arena {}` reaches only allocations that the compiler emits in the block** (`new`, `&T{}`). `append`, slice and map literals, string operations and every stdlib call are not in the arena.
- **A map with an interface key type (`map[any]V`) has no hash index.** Each lookup, store and delete reads the entries one by one, so its time grows with the size of the map. Each other map with more than 8 entries has an index.
- **Map hashing is deterministic.** Go gives each map a random seed, and Goo has one fixed seed, so a program does the same work in each run. A person who chooses the keys can thus make them collide, and a lookup then reads the entries one by one. Do not fill a large map with keys from an untrusted source.
- **`goo test` has no subtests (`t.Run`), no benchmarks, no `-run` filter, no `-v`, no example tests and no coverage.** `TestMain` is rejected. A `package foo_test` file is compiled as part of `foo`.
- **A method of a shim type does not satisfy an interface.** `any(&mu).(Locker)` for a `sync.Mutex` gives `false`, and `var l Locker = &mu` does not compile. `os.File` is Goo source, so its methods work.
- **`int` and `int64` are one type, and `uint` and `uint64` are one type.** Go refuses `i + w` for an `int` and an `int64`, and Goo compiles it. The result is correct, because both have 64 bits. Each other pair of integer types needs a conversion, as in Go.
- **Everyday Go that the compiler refuses today**, each with an error and not with a wrong result:
  - a type declaration in a function, a generic type (`type Box[T any]`), `init()` and `recover()`
  - `append` with more than one element (`append(xs, 2, 3)`) and a slice with three indexes (`s[0:2:3]`)
  - `go func(i int) { ... }(i)` (capture the value in place of the argument), `struct{}{}`, and `len` or `cap` of a channel
  - a type constraint with a list (`int | float64`) or `comparable`, and complex numbers
  - a closure that uses a loop variable (copy it first: `i := i`), and `range` over a function
  - `var a, b = 1, 2`, a composite literal without its type as a map key (`map[K]int{{1, 2}: 3}`), and an embedded field on one line (`struct{ A }`)
  - each verb of `fmt.Printf` except `%v`, `%d`, `%s`, `%t`, `%f` and `%%`, and each width, precision and flag (`%5d`, `%.2f`, `%+v`)
- **Most of the standard library is absent**, for example `bufio`, `context`, `encoding/json`, `flag`, `net/http`, `regexp`, `slices` and `sync/atomic`. [Standard Library Coverage](#standard-library-coverage) has the numbers.
- **`bin/goo` links with the host C toolchain**, so a program needs `gcc` on `PATH` and glibc 2.38 or later.
- **The Task #22-era type-system frameworks** (constraint inference, concept generics, HKT, type-level programming) are not in `bin/goo`.

These open defects surprise a Go programmer most. Each one occurs on `main` on 2026-12-29. The [issue list](https://github.com/goo-lang/goolang/issues) has all open defects.

**The compiler crashes**

- [#539](https://github.com/goo-lang/goolang/issues/539): `catch` on an element of a slice of error unions.
- [#704](https://github.com/goo-lang/goolang/issues/704): a package-level constant with `&&` or `||`, in a program that imports a package.
- [#758](https://github.com/goo-lang/goolang/issues/758): a call of a local function variable with the name `println`, `print` or `panic`.

**A program compiles and gives a different result from Go**

- [#531](https://github.com/goo-lang/goolang/issues/531): a typed constant expression that overflows compiles and wraps.
- [#721](https://github.com/goo-lang/goolang/issues/721): constant expressions are not exact (`0.1 + 0.2 == 0.3` is false).
- [#590](https://github.com/goo-lang/goolang/issues/590): an untyped constant with `1 << 63` gives a wrong signed value.
- [#767](https://github.com/goo-lang/goolang/issues/767): `new(n)` with a variable `n` gives a pointer to zero.
- [#687](https://github.com/goo-lang/goolang/issues/687): a type with an `Error` method is not an `error` for a type assertion.
- [#705](https://github.com/goo-lang/goolang/issues/705): `fmt.Println(xs...)` prints the slice with brackets.
- [#690](https://github.com/goo-lang/goolang/issues/690): `math/rand` gives the same values in every run.
- [#548](https://github.com/goo-lang/goolang/issues/548): a bare call that drops an `!T` result compiles. It must be a compile error.
- [#524](https://github.com/goo-lang/goolang/issues/524): a local `comptime const` reads the package-level `comptime const` of the same name.
- [#588](https://github.com/goo-lang/goolang/issues/588): the compiler accepts some forms of illegal Go. The issue has the list.

**The compiler refuses a program that Go accepts**

- [#544](https://github.com/goo-lang/goolang/issues/544): `==` on two `interface{}` values.
- [#553](https://github.com/goo-lang/goolang/issues/553): `n, _ = strconv.Atoi(s)` (multiple assignment from an `!T` result).
- [#587](https://github.com/goo-lang/goolang/issues/587): more forms of legal Go. The issue has the list.

**Runtime and scheduler**

- [#545](https://github.com/goo-lang/goolang/issues/545): a stack overflow on `main` (deep recursion at `-O0`) ends with SIGSEGV and no message.
- [#572](https://github.com/goo-lang/goolang/issues/572): `os.ReadLine` returns a part of a line as a full line when stdin is non-blocking.
- [#551](https://github.com/goo-lang/goolang/issues/551): a negative index prints as an unsigned number in the panic message.

**Standard library**

- [#547](https://github.com/goo-lang/goolang/issues/547): `strings.ToUpper` and `strings.ToLower` change ASCII letters only.
- [#550](https://github.com/goo-lang/goolang/issues/550): `math.Tanh` is absent.
- [#552](https://github.com/goo-lang/goolang/issues/552): `math.Log`, `Exp`, `Sin`, `Cos` and `Pow` follow the C library, not the bits of Go.
- [#555](https://github.com/goo-lang/goolang/issues/555): each `lanes.Run` call leaves heap blocks in use, so a loop of calls uses more and more memory.

---

## Language Tour

All examples below compile and run today. [`examples/`](examples/) holds the golden suite, with more than 700 programs.

### Find a rare deadlock and replay it

[`demos/replay`](demos/replay/) has a test that passes almost each time and hangs once in a while. The simulator tries 500 schedules in about one second, and each seed that deadlocks comes with the command that repeats it:

```bash
$ bin/goo test --sim --seeds=500 demos/replay/bank
sim: seed 10 deadlock
      replay: goo test --sim --seeds=1 --first-seed=10 --sim-workers=8 demos/replay/bank
...
sim: 500 seeds: 447 pass, 53 deadlock
```

[`demos/grid`](demos/grid/) does the same for a small distributed program. A coordinator and five workers draw a picture over TCP, and the picture is complete even after `kill -9` of a worker. With late messages in the simulator, 17 of 500 seeds lose a tile, and one seed shows the same loss again each time.

[`demos/fluid`](demos/fluid/) shows the flow past a cylinder in the terminal, 30 frames in a second. It is one source file that builds with `goo` and with `go`, and both compute the same bits in about the same time.

### 1. Error Unions (`!T`) and Nullables (`?T`)

Functions that can fail return `!T`; callers must handle failure via `catch` or propagate it via `try`. Optional values use `?T` and unwrap safely with `if let`:

```goo
package main

import "fmt"

func lookupPort(env string) !int {
    if env == "prod" {
        return 8443
    }
    return error("unknown environment")
}

func main() {
    port := lookupPort("prod") catch err {
        fmt.Println("error:", err)
        return
    }

    var override ?int = port
    if let p = override {
        fmt.Println("listening on port:", p)
    }
}
```

### 2. Compile-Time Execution (`comptime`) and Value Specialization

Goo's AST evaluator runs functions with loops and recursion at compile time, and makes one instance of a function for each value of a `comptime` integer parameter. The limits are in [language-features.md](docs/reference/language-features.md):

```goo
package main

import "fmt"

func syndromeMask(b0 int, b1 int) int {
    return b0 + b1*2
}

comptime const SYNDROME_Q0 int = syndromeMask(1, 0) // folded to 1
comptime const SYNDROME_Q1 int = syndromeMask(1, 1) // folded to 3
comptime const SYNDROME_Q2 int = syndromeMask(0, 1) // folded to 2

func main() {
    fmt.Println(SYNDROME_Q0, SYNDROME_Q1, SYNDROME_Q2)
}
```

### 3. Deterministic Memory (`arena {}` + Escape-Elided ARC)

Goo has no garbage collector and so no collection pauses. Values that do not escape a function or block have their reference-count traffic elided at compile time, and an `arena {}` region frees its allocations together at the closing brace. It reaches `new` and `&T{}` in the block. It does not reach `append`, a slice or map literal, or an allocation in a function that the block calls:

```goo
package main

import "fmt"

type reading struct {
    value int
    next  *reading
}

func processBatch() int {
    total := 0
    arena {
        // A linked list in the arena. The closing brace frees all of it.
        var head *reading
        for i := 1; i <= 6; i++ {
            head = &reading{value: i * 2, next: head}
        }
        for r := head; r != nil; r = r.next {
            total = total + r.value
        }
    }
    return total
}

func main() {
    fmt.Println(processBatch()) // 42
}
```

---

## Quantum Computing & Hardware Verification

Goo treats quantum control as a first-class systems programming problem: real-time Quantum Error Correction (QEC) decoders cannot tolerate stop-the-world GC pauses, and quantum circuits require compile-time linear type safety.

### Compile-Time Linear `qir.Qubit` Ownership (`src/types/qir_ownership.c`)

Importing `"qir"` activates a dedicated linear dataflow verifier after type checking. Classical Go code remains 100% unchanged, while `qir.Qubit` handles obey five strict compile-time laws:

1. **No-Cloning (Move on Copy):** Assigning a live `qir.Qubit` to another variable moves ownership; reading the source variable afterward is a compile-time error (`use of moved linear qubit`).
2. **No-Aliasing in Multi-Qubit Gates:** Passing the same `qir.Qubit` handle twice to a multi-qubit gate (`qir.CX(q, q)`, `qir.CZ(q, q)`, `qir.Swap(q, q)`, `qir.CCX(q, a, q)`) is rejected at compile time (`cannot alias qubit 'q' in multi-qubit gate`).
3. **Mandatory Uncomputation / Explicit Termination:** Every allocated qubit (`qir.Alloc()` or `qir.QubitAt(id)`) must be explicitly consumed via `qir.MeasureReset(q)` or `qir.FreeZero(q)` before scope exit or `return` (`linear qubit 'q' leaves scope without being consumed`).
4. **Control-Flow Join Agreement & Loop Invariance:** `if`/`else` branches must agree on the liveness of every qubit, and loops may neither consume an outer-scope qubit nor leave a loop-local qubit unconsumed.
5. **No Heap or Concurrency Escape:** `qir.Qubit` handles cannot be captured by closures, spawned into `go` statements or `defer`, or stored inside slices, arrays, maps, structs, or channels.

### Real-Time 3-Qubit Bit-Flip QEC Example (`examples/qir_bitflip_qec_probe.goo`)

```goo
func correctBitFlip(d0 qir.Qubit, d1 qir.Qubit, d2 qir.Qubit, a0 qir.Qubit, a1 qir.Qubit) {
    r0 := qir.ResultAt(0)
    r1 := qir.ResultAt(1)

    // Parity checks Z0*Z1 -> a0 and Z1*Z2 -> a1
    qir.CX(d0, a0)
    qir.CX(d1, a0)
    qir.Mz(a0, r0)

    qir.CX(d1, a1)
    qir.CX(d2, a1)
    qir.Mz(a1, r1)

    // Real-time classical syndrome decoding & feed-forward recovery
    syn := syndromeMask(boolBit(qir.ReadResult(r0)), boolBit(qir.ReadResult(r1)))
    if syn == SYNDROME_Q0 {
        qir.X(d0)
    } else if syn == SYNDROME_Q1 {
        qir.X(d1)
    } else if syn == SYNDROME_Q2 {
        qir.X(d2)
    }

    qir.Reset(a0)
    qir.Reset(a1)
}
```

### Backends & Verification Matrix

| Program | Backend | Target Format | Shots | Observed Fidelity / Pass Rate | Job ID |
| :--- | :--- | :--- | :---: | :---: | :--- |
| `qir_teleport_probe.goo` | Embedded `qir_sim.c` (`-O0` / `-O2`) | Native LLVM | 16 | **100.0%** (16/16) | `local` |
| `qir_bitflip_qec_probe.goo` | Embedded `qir_sim.c` (`-O0` / `-O2`) | Native LLVM | 4 fault modes | **100.0%** (4/4) | `local` |
| `qir_comptime_stabilizer_probe.goo` | Embedded `qir_sim.c` (`-O0` / `-O2`) | Native LLVM | 4 fault modes | **100.0%** (4/4) | `local` |
| `qir_teleport_probe.goo` | Qiskit `AerSimulator` (`SamplerV2`) | OpenQASM 3.0 | 1024 | **VOID** (see below; recorded 100.00%, 1024/1024) | `a867b5c5-20f2-45e3-acc8-6f67e88cf24a` |
| `qir_comptime_stabilizer_probe.goo` | Qiskit `AerSimulator` (`SamplerV2`) | OpenQASM 3.0 | 1024 (4096 rounds) | **100.00%** (4096/4096) | `a867b5c5-20f2-45e3-acc8-6f67e88cf24a` |
| `qir_teleport_probe.goo` | **IBM Heron r2 `ibm_marrakesh` (Live QPU, `12 cz`)** | OpenQASM 3.0 | 1024 | **VOID** (see below; recorded 91.02%, 932/1024) | `dc2n70inj2vs73dh0mag` |
| `qir_comptime_stabilizer_probe.goo` | **IBM Heron r2 `ibm_marrakesh` (Live QPU, `78 cz`)** | OpenQASM 3.0 | 1024 (4096 rounds) | **82.79%** logical $\|1\rangle_L$ (`67.09%` 3-bit) | `dc2n70inj2vs73dh0mag` |
| `qir_bitflip_qec_probe.goo` | **IBM Heron r2 `ibm_marrakesh` (Live QPU, `83 cz`)** | OpenQASM 3.0 | 1024 (4096 rounds) | **79.05%** logical $\|1\rangle_L$ (`59.47%` 3-bit) | `dc2n70inj2vs73dh0mag` |
| `qir_arq_canary_probe.goo` | **IBM Heron r2 `ibm_fez` (Live QPU, `18 cz`, 0 SWAPs)** | OpenQASM 3.0 | 1024 (4 regimes) | **0.53%** per-qubit tax; **27.15%** $R_z(\pi/4)$ drift; **99.41%** `CZ` attack (`0.00%` clean coincident FA) | `dc2o7nts2omc738cabp0` |
| `qir_iqpe_probe.goo` | **IBM Heron r2 `ibm_fez` (Live QPU, 2Q, `3 cz`, `3 if_else`)** | OpenQASM 3.0 | 1024 | **84.67%** exact 3-bit $\phi=3/8$ (`97.95%` LSB, `93.26%` mid, `89.06%` MSB) | `dc2o7nts2omc738cabp0` |
| `qir_dynamic_ghz_probe.goo` | **IBM Heron r2 `ibm_fez` (Live QPU, 6Q, `12 cz`, `1 if_else`)** | OpenQASM 3.0 | 1024 | **88.16%** per-qubit (**86.33%** 4Q stitched GHZ) | `dc2o7nts2omc738cabp0` |
| `qir_12q_ghz_crossover_probe.goo` | IBM Heron r2 `FakeMarrakesh` (12Q, `28 cz`, `3 if_else`, snapshot) | OpenQASM 3.0 | 1024 | **98.27%** per-qubit (**87.79%** strict 9Q $Z+X^{\otimes 9}$ GHZ) | `snapshot` |
| `fpga_qec_decoder_probe.goo` | **`-O2` LLVM vs SystemVerilog model, MLIR structure check** | Native / MLIR / `.sv` | Decode, canary exhaustive; accum 3 sampled vectors | `-O2` output matches a Python model of the `--emit-sv` assigns (`fpga-equiv-probe`). No RTL simulator or `circt-opt` runs yet. | `local` |
| `qir_teleport_probe.goo` | IBM Heron r2 `FakeMarrakesh` (`12 cz`, snapshot) | OpenQASM 3.0 | 1024 | **VOID** (see below; recorded 98.44%, 1008/1024) | `9d6130fa-7313-4196-8901-c90496e4968e` |
| `qir_comptime_stabilizer_probe.goo` | IBM Heron r2 `FakeMarrakesh` (`78 cz`, snapshot) | OpenQASM 3.0 | 1024 (4096 rounds) | **95.43%** per-round (83.50% all-4) | `9d6130fa-7313-4196-8901-c90496e4968e` |
| `qir_comptime_stabilizer_probe.goo` | IBM Heron r2 `FakeKingston` (`78 cz`, snapshot) | OpenQASM 3.0 | 1024 (4096 rounds) | **93.82%** per-round (77.44% all-4) | `b541e64c-19b8-4a05-8ed2-f78a82c7168f` |
| `qir_comptime_stabilizer_probe.goo` | IBM Heron r2 `FakeFez` (`78 cz`, snapshot) | OpenQASM 3.0 | 1024 (4096 rounds) | **91.70%** per-round (72.46% all-4) | `337cdad3-67a2-4872-a5b4-2801b5a25e67` |
| `qir_bitflip_qec_probe.goo` | Quantinuum `h2-1sc` (56Q Trapped-Ion Compiler / Syntax Pass) | QIR 1.0 Adaptive | 50 | **Verified QIR** (`0.000 HQC` syntax pass / `6.37 HQC` `h2-1e`) | `pre-flight` |

**The three OpenQASM results of `qir_teleport_probe.goo` are void.** They date from 2026-11-24. At that time the emitter dropped the condition `if qir.MeasureReset(bob)`, so the submitted circuit did not measure or reset Bob's qubit after the teleport, and it was not the circuit of the source program. Commit `58d565f2` (2026-11-27) repaired the emitter. The table has no run of the repaired circuit yet. The local row is not affected, because it does not use the OpenQASM emitter. No other program in the table has a `MeasureReset` condition, and the repair did not change its OpenQASM output.

### Quota-Safe QPU Submission Workflows

Both cloud submission scripts default to **dry-run pre-flight mode (`0` QPU seconds / `0` HQC spent)** and enforce hard server-side execution/credit caps:

```bash
# Azure Quantum (Quantinuum H2): offline HQC gate count + 0-HQC cloud syntax checker (h2-1sc)
./bin/goo --emit-qir examples/qir_bitflip_qec_probe.goo -o build/qir_qec.ll
python3 scripts/qir_submit_azure.py build/qir_qec.ll

# IBM Quantum Open Plan (600s/month limit): local ISA transpilation pre-flight +
# single-job PUB batching + 10s hard max_execution_time circuit breaker
./bin/goo --emit-qasm3 examples/qir_teleport_probe.goo -o build/qir_teleport.qasm
./bin/goo --emit-qasm3 examples/qir_bitflip_qec_probe.goo -o build/qir_qec.qasm
python3 scripts/qasm3_submit_ibm.py build/qir_teleport.qasm build/qir_qec.qasm

# FPGA Hardware Synthesis (--check-fpga, --emit-mlir CIRCT hw/comb, --emit-sv SystemVerilog)
./bin/goo --emit-mlir examples/fpga_qec_decoder_probe.goo -o build/fpga_qec.mlir
./bin/goo --emit-sv   examples/fpga_qec_decoder_probe.goo -o build/fpga_qec.sv
bazel test //tests/probes:fpga_equiv_probe
```

---

## Standard Library Coverage

Goo covers a small part of Go's standard library. [`goostd/`](goostd/) holds packages in source form: `bytes`, `cmp`, `container/list`, `container/ring`, `encoding`, `image/color`, `image/color/palette`, `io`, `math/bits`, `math/rand`, `path/filepath`, `sort`, `strconv`, `strings`, `structs`, `unicode/utf16` and `unicode/utf8`, and the Goo packages `lanes` and `quantum`. Some files are copies from Go, and others are a subset of the Go code or a version for Goo. The header of each file describes it. Nine more packages are part of the compiler and the runtime: `fmt`, `os`, `math`, `errors`, `sync`, `time`, `far`, `testing` and `qir`.

Coverage against Go's official API manifest (`$GOROOT/api/go1*.txt`) is continuously measured and gated by `make stdlib-coverage-drift` and the Bazel test `//tests/probes:stdlib_smoke_coverage`:

- **Each exported symbol of these packages** has a call in a golden fixture or in the test of its package. `scripts/check_stdlib_coverage.sh` checks this and lists the few exceptions.
- **320 Go standard-library API symbols** across **22 Go packages** (`docs/stdlib-coverage.json`, matched by name against the `linux/amd64` lines of the Go 1.27.5 API manifest, out of 8,433). 8 packages are complete: `cmp`, `container/heap`, `container/list`, `container/ring`, `encoding`, `image/color/palette`, `structs` and `unicode/utf16`. The next are `io` (**88.5%**), `math/bits` (**88.0%**), `math/rand` (**78.3%**), `strings` (**75.4%**), `image/color` (**64.7%**) and `sort` (**63.6%**).

### Go Test Corpus Pass Rate

The gate `superset_probe` compiles programs of the Go distribution's own test suite with `bin/goo`. The corpus is `third_party/go-test-corpus/go1.27.4/`: the 794 programs of `test/` and `test/fixedbugs/` in Go 1.27.4 whose first line is exactly `// run`. Programs of other kinds (`// compile`, `// errorcheck`, `// build` and so on) are not in the corpus.

| Level | What passes | Programs |
| :--- | :--- | :---: |
| L1 parse | `bin/goo --emit-ast-json` exits 0 | 574 / 794 (72.3%) |
| L2 compile | `bin/goo -o prog` exits 0 and writes a program | 245 / 794 (30.9%) |
| L3 run | the program exits 0 within 10 s with no stdin, and its stdout equals the `.out` file when one exists (45 programs have one) | 241 / 794 (30.4%) |

So **Goo compiles and runs correctly 241 of the 794 programs (30.4%)**. Most of these programs check themselves and panic on a wrong result, so L3 means "exit 0", not "output compared", for the 749 programs without a `.out` file. The corpus is not filtered further. Reproduce the numbers with:

```bash
tools/bazel_local.sh test //tests/probes:superset_probe --test_output=all   # last line: superset-probe: PASS (L1 574/794, L2 245/794, L3 241/794 ...)
```

The probe is a ratchet: a program that stops passing fails the gate, and `tests/superset/pass-L{1,2,3}.txt` list the programs recorded as passing (a lower bound until someone runs `--update`).

---

## Verification Architecture

Goo enforces a strict engineering invariant: **`src/` contains only what ships in `bin/goo` / `libgoo_runtime.a` or what an automated gate in `make verify-core` exercises.** Every compiler subsystem is guarded by teeth-checked probes (probes that include a `--self-test` proving they turn red when a defect is injected):

```bash
make lexer                  # Build compiler (bin/goo) and deterministic runtime archive
make verify-core            # Run all gates and the golden suites
bazel test //examples:test_golden                 # golden programs at -O0
bazel test //examples:test_golden_o2              # golden programs at -O2 (differential parity)
bazel test //tests/golden/reject:test_golden_reject  # compile-reject programs with exact diagnostic checks
bash tools/verify_layering.sh # Bazel strict header-layering and package visibility gate
```

| Verification Gate | What It Enforces |
| :--- | :--- |
| `//examples:test_golden` & `:test_golden_o2` | More than 700 programs compiled, executed, and diffed at `-O0` and `-O2` |
| `//tests/golden/reject:test_golden_reject` | More than 340 programs that the compiler must refuse, with the exact line, column and text |
| `escape-teeth` & `release-decision-teeth` | Mutation-tested unit suites for parameter/block/local escape and ARC elision |
| `//tests/probes:ast_free_leak_probe` | Valgrind zero-leak verification over AST construction and teardown |
| `alloc-doors-probe` | Enforces `xmalloc`/`xcalloc`/`xrealloc`/`xstrdup` across all `src/` files |
| `//tests/probes:archive_determinism_probe` | Verifies zeroed mtime/uid/gid across all members of `lib/libgoo_runtime.a` |
| `tools/verify_layering.sh` | Bazel `layering_check` ensuring zero undeclared header dependencies |
| `//tests/probes:doc_claims_probe` | Re-verifies architectural claims in `docs/adr/` against live source files |

---

## Repository Layout

```text
src/
  lexer/        Hand-written lexer with targeted Go Automatic Semicolon Insertion (ASI)
  parser/       Bison LALR(1) grammar (conflict-ratcheted via scripts/grammar-tripwire.sh)
  ast/          Typed AST nodes and deterministic teardown (ast_node_free)
  types/        Type checker, generics, escape analysis, ARC release decisions, linear qir_ownership
  comptime/     Compile-time AST interpreter and constant folder
  codegen/      LLVM IR backend (pinned LLVM 23.1.5), QIR 1.0 Adaptive emitter, and OpenQASM 3.0 emitter
  runtime/      No-GC ARC allocator, lexical arenas, CSP scheduler/channels, NNG transport, 16-qubit QIR simulator
  package/      Multi-package import resolver and symbol export filter
goostd/         Standard-library packages in source form
examples/       Golden test programs (.goo + .expected.txt)
tests/golden/   Compile-reject fixtures (tests/golden/reject/)
scripts/        Verification probes, coverage ratchets, and QPU submission utilities
docs/           Language specification, ADRs, MISRA C:2023 deviations, and design specs
```

---

## Contributing

1. Create a feature branch from `main`.
2. Add a golden probe (`examples/<name>.goo` + `.expected.txt`) or negative reject test (`tests/golden/reject/<name>.goo` + `.err.txt`) first.
3. Ensure all verification gates pass before opening a pull request:
   ```bash
   make verify-core
   ./scripts/grammar-tripwire.sh
   bash tools/verify_layering.sh
   ```

---

## License

Released under the [Apache License v2.0 with LLVM Exceptions](LICENSE)
(SPDX: `Apache-2.0 WITH LLVM-exception`), the licence of LLVM. The exception
means that a program compiled with `goo` does not have to carry this notice,
although the Goo runtime is linked into it.

Third-party code keeps its own licence: the Go test corpus in
`third_party/go-test-corpus/` is BSD-3-Clause (its `LICENSE` is beside it),
NNG is MIT, and SPIN is BSD-3-Clause. See `third_party/README.md`.
