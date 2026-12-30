# `//goo:noheap`: a function that never uses the heap

Status: step 3 of the plan of 2026-12-30 ("performance and control over bare metal"). The owner
approved the plan. The pull request is for review.

## Goal

A program with a hot path must know that the path allocates nothing. Today a small change can
move a local to the heap, and the compiler says nothing: `ring.push(&t)` does it when `push`
stores `*t`. The kernel target (`--target`) refuses each allocation, but only for a whole object.

    //goo:noheap
    func (l *Ledger) apply(t *Transfer) Result { ... }

The compiler refuses the program when `apply`, or a function that `apply` calls, can allocate or
release memory. The error names the line in `apply`, the calls on the way and the reason.

## Rules

1. The comment is a line of its own, directly above the function or in its doc comment. Go
   ignores it, so the file stays valid Go. gofmt keeps it.
2. A `//goo:` comment with another name, or at another place, is an error. A directive with a
   spelling mistake must not look like a proof. A comment that holds only the name in a form that
   has no effect (`// goo:noheap`, `//go:noheap`, `/*goo:noheap*/`) is an error too.
3. From the function, each call must reach one of these:
   - a function of the module, for which the same rule holds,
   - an LLVM intrinsic,
   - a function of the runtime that is in the list `k_no_heap` of `src/codegen/no_heap.c`.
4. Everything else is refused: a call of a function value or of an interface method, because the
   compiler does not know the function, and an `extern "C"` function, because it does not see
   its body.
5. A release is refused too. It takes the lock of the allocator, and its time is not bounded.
6. A function that ends the program (`goo_panic`, `goo_bounds_fail`) is permitted: the program
   does not continue.

The check reads the LLVM module before the optimiser runs, so the verdict does not change with
`-O`. A generic function is checked for each of its instances.

## Alternatives

| Alternative | For | Against |
|---|---|---|
| **A directive, checked on the IR (this design)** | Sees each allocation of codegen, also a hidden one. A new allocation path fails until somebody adds it to the list. No new syntax | A call through an interface is refused, although the method may be harmless |
| A check of the AST | Exact source positions | Codegen decides what goes to the heap, so the check would repeat that decision and drift from it |
| A freeze at run time, as in TigerBeetle: after the start, an allocation stops the program | Permits `make` with a size from a configuration | Finds a defect only on a path that runs. It can come later, and the simulator can use it |
| A keyword | Visible in the grammar | The file is no longer valid Go |

## Not in this step

- A bound for the stack or for the time of a function.
- An `extern "C"` function that the programmer declares as harmless.
- The freeze at run time.
