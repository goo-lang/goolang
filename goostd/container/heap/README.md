# container/heap

Vendored from Go go1.27.5 (`src/container/heap`), with the Go license header kept in the file.

One part is different. Goo does not parse the embedded `sort.Interface` in `type Interface interface`. The three methods `Len() int`, `Less(i, j int) bool` and `Swap(i, j int)` replace it, and the import of `sort` is gone. The `override` row in `goostd/VENDOR.tsv` names this change. A type that has these methods still works with `sort`.

| File | sha256 |
|---|---|
| heap.go of Go (also `third_party/go1.27.4-src/container/heap/heap.go`) | 5a04882f60417c2535138f37daeaeb254a77487d0abd0bc1958290d50b8043ec |
| heap.go of Goo | 85724ac58c94f0965eb89800d293993dbed52bea22dbc9f502485473718f0c1e |

Check: `diff $GOROOT/src/container/heap/heap.go goostd/container/heap/heap.go` shows only this change.

## Go version

The other vendored packages come from go1.27.4, but this copy comes from go1.27.5. The directory of the Go originals keeps the name `go1.27.4-src`, because `vendor-drift-probe` accepts one version only. We have no proof that `heap.go` is the same in go1.27.4. The file has the sha256 above in go1.25.3, go1.26.12, go1.27.0 and go1.27.5.

## Tests

`heap_test.goo` holds the seven tests of Go. Its header names the lines that are different. `//tests/probes:package_test_probe` runs it.

## Known limit

`import h "container/heap"` does not compile. The compiler lets the import alias into the source of the package, where `h` is the name of a parameter. A different alias, such as `hp`, works. This is a defect of the compiler and not of this copy. A package of the user with a parameter `h` fails in the same way.

## Memory

This package leaks in Goo, as far as an `int` element goes. Each change of an `int` to `any` makes a box of 24 bytes, and ARC does not free it. A push and a pop of one `int` thus leave two boxes.

Measured on 2026-12-29 with valgrind `--leak-check=full`. The program pushes N integers with `heap.Push`, then removes all of them with `heap.Pop`.

| N | Allocations | Frees | Blocks at exit | Bytes at exit |
|---|---|---|---|---|
| 1,000 | 2,012 | 0 | 2,012 | 64,592 |
| 10,000 | 20,016 | 0 | 20,016 | 742,416 |

For each N, 2N blocks are boxes. The other blocks are the slice of the program: the arrays that `append` replaced, the last array and the slice header. No gate holds these numbers.
