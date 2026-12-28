# container/list

Vendored from Go go1.27.4 (`src/container/list`). The files are unchanged copies of the non-test source files, with the Go license header kept in each file.

| File | sha256 (copy and Go original, identical) |
|---|---|
| list.go | 88d1eadd6ac199fe42872bf52ff71264235fa51b0c5034be3d099fcfddcf640e |

Check: compare `sha256sum goostd/container/list/*.go` with `sha256sum $GOROOT/src/container/list/<file>` for go1.27.4.

`list_test.goo` holds the ten tests of Go. Its header names the lines that are different. `//tests/probes:package_test_probe` runs it.

## Memory

This package leaks in Goo. ARC does not free an object that a field holds, so each element stays until the program ends, also after `Remove`. A program that uses a list as a queue thus needs more and more memory. `Next`, `Prev`, `PushFront` and `MoveToFront` leave one more small block for each call.

`//tests/probes:container_list_heap_probe` holds the exact number of blocks for each operation.
