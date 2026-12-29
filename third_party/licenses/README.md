# Third-party software in a Goo release package

Goo itself is under the Apache License v2.0 with LLVM Exceptions (`LICENSE`).
A release package also holds the software below. Each file in this directory is
the licence text of one of them.

| Software | Version | Where it is in the package | Licence | Text |
|---|---|---|---|---|
| LLVM | 23.1.5 | linked into `bin/goo` | Apache-2.0 WITH LLVM-exception | `llvm.txt` |
| Regular expressions of OpenBSD (Henry Spencer, University of California, Todd C. Miller) | in LLVM 23.1.5, changed by LLVM | linked into `bin/goo` | Spencer licence, BSD-3-Clause and ISC | `llvm-regex.txt` |
| xxHash (Yann Collet) | in LLVM 23.1.5, changed by LLVM | linked into `bin/goo` | BSD-2-Clause | `llvm-xxhash.txt` |
| ConvertUTF (Unicode, Inc.) | in LLVM 23.1.5, changed by LLVM | linked into `bin/goo` | Unicode licence | `llvm-convertutf.txt` |
| BLAKE3 | in LLVM 23.1.5, changed by LLVM | linked into `bin/goo` | CC0-1.0 or Apache-2.0 | `llvm-blake3.txt` |
| zlib | 1.3 | linked into `bin/goo` | Zlib | `zlib.txt` |
| Zstandard | 1.5.5 | linked into `bin/goo` | BSD-3-Clause | `zstd.txt` |
| NNG | 1.12.0 | in `lib/libgoo_runtime.a` | MIT | `nng.txt` |
| Go standard library | 1.27.4 | source files in `lib/goostd` come from it or are based on it | BSD-3-Clause | `go.txt` |
| libstdc++ and libgcc | GCC 13.3.0 | linked into `bin/goo` | GPL-3.0 with the GCC Runtime Library Exception | no text: the exception permits this use in a program under any licence |

LLVM also holds code for MD5 (Alexander Peslyak) and SHA-1, which is in the public
domain, and for SipHash (Jean-Philippe Aumasson and Daniel J. Bernstein), which is
under the licence of LLVM. They need no text of their own.

A program that you compile with `goo` can hold a part of this software. Package
`far` links NNG, and an import of a package in `lib/goostd` compiles code from Go.
When you distribute such a program, include `nng.txt` or `go.txt` with it.

The versions come from `third_party/llvm/sysroot_lock.bzl`, `MODULE.bazel` and
`third_party/README.md`. When you change a pin there, or link one more library
into `bin/goo` (`_SYSTEM_LIBS` in `third_party/llvm/llvm.bzl`), change this table
and its text too.

For a new version of LLVM, also look for new code from others: search `llvm/lib` and
`llvm/include` of its source for `Copyright`. The files `llvm-*.txt` come from
`llvm/lib/Support` (`COPYRIGHT.regex`, `regstrlcpy.c`, `xxhash.cpp`,
`ConvertUTF.cpp`, `BLAKE3/LICENSE`), and `llvm.txt` is `llvm/LICENSE.TXT`.
