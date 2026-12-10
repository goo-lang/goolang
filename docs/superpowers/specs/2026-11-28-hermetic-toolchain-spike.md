# Hermetic C toolchain spike (2026-11-28)

Branch `spike/hermetic-toolchain`, based on `wip/bvc-stack`. Bazel 9.2.0. Not for merge as it is.

## Result

The Goo compiler builds and passes the golden suite with a downloaded clang, lld and LLVM C API,
selected by `--config=hermetic_cc`. The default build is unchanged (host gcc, host LLVM).
With `--config=hermetic_cc_sysroot` (glibc 2.39 sysroot from pinned Ubuntu 24.04 packages) the build reads no host header or library.
The Chromium stretch sysroot cannot link LLVM 23, so the sysroot is built from pinned noble packages (step 8).
With `--config=hermetic_cc` alone, libstdc++/libz/libzstd/libc still come from the host.

## Choices

- toolchains_llvm 1.13.0 (BCR), registered only through `--extra_toolchains` in
  `build:hermetic_cc` (`.bazelrc`). `register_toolchains` is not used, so the default build keeps gcc.
- LLVM 23.1.5. It is the newest stable release with a `LLVM-<v>-Linux-X64.tar.xz` row and sha256 in
  `toolchain/distributions/github.jsonc` of 1.13.0 (23.1.5 is the top row). The archive, sha256 and
  strip_prefix are pinned in `MODULE.bazel`, so the pin does not rely on the data file. It is a
  stable release, and the workstation already uses LLVM 23.
- `@llvm//:llvm_c` is now an `alias` with a `select` on `--define=goo_hermetic_llvm=1` (set by the
  config). Default branch: the old host `llvm-config` target (`llvm_c_host`). Hermetic branch:
  `@llvm_hermetic//:llvm_c`, a new repository rule that symlinks `include/` and the static
  libraries out of `@llvm_toolchain_llvm` (the same download). The `select` keeps the 2 GB fetch out of the default build.

## Step 4: what the distribution holds

- `bin/llvm-config` (23.1.5), `bin/clang`, `bin/ld.lld`, `bin/llvm-ar`, and the full tool set.
- `include/llvm-c/*.h` and `include/llvm/Config/*.def` (the `.def` files are needed: `llvm-c/Target.h` includes `Targets.def`).
- 222 static libraries `lib/libLLVM*.a`. There is NO `libLLVM.so` and no `libLLVM-23.so`.
- `llvm-config --link-static --system-libs` reports `-lrt -ldl -lm -lz <host>/libzstd.a -lxml2`.
  The archives were built with zstd and zlib, and against libstdc++ (they need `std::_Rb_tree_*`).

Consequences: the Makefile and `llvm.bzl` use `llvm-config --libs core`, which on the host means one
shared `-lLLVM`. Here it means 7 archives, which is not enough. The hermetic rule lists the 67
archives from `llvm-config --link-static --libs core analysis passes native bitwriter webassembly`
(`webassembly` because `codegen.c` initialises that target). The list is literal in `llvm.bzl`
because the rule must not run a host binary. lld is order independent for archives.
It also adds `-lstdc++ -lz -lzstd -lrt -ldl -lm -lpthread` from the host.

## Failures and fixes (step 5)

1. `bazel build @llvm_toolchain_llvm//:BUILD` failed: wrong target name. Cosmetic. The download had worked.
2. Link: `undefined symbol LLVMVerifyModule ...` and `std::string::operator=`. First
   attempt linked 7 archives (the `core` set) only. Fix: the 67-archive list (above).
3. Link: `undefined symbol std::_Rb_tree_decrement`. LLVM archives need libstdc++, but the toolchain
   links libc++ by default. Fix: `-lstdc++` from the host (non-hermetic; see risks).
4. Sysroot config only: `llvm/Config/Targets.def not found`. Fix: add `*.def` and `*.inc` to `hdrs`.
5. Clang warning, one: `src/runtime/testing.c:63 variable 'g_total' set but not used
   [-Wunused-but-set-global]`. gcc did not warn. The counter was dead, so it is deleted (2 lines).
   No `-w` used. The bison warnings in `parser.y` are from bison, not from the C compiler.

## Step 6: aquery evidence

Hermetic (`bazel aquery --config=hermetic_cc`):
- compile and link: `exec external/toolchains_llvm++llvm+llvm_toolchain/bin/cc_wrapper.sh`, which runs
  `external/toolchains_llvm++llvm+llvm_toolchain_llvm/bin/clang`; flags `-fuse-ld=lld`, `--target=x86_64-unknown-linux-gnu`.
- link inputs: `external/+llvm_ext+llvm_hermetic/lib/libLLVM*.a` (67 archives), `-Lexternal/toolchains_llvm++llvm+llvm_toolchain_llvm/lib`, `-l:libc++.a`.
- zero occurrences of `/usr/lib64` in the link action.
- `readelf -p .comment bin/goo`: `Linker: LLD 23.1.5` and `clang version 23.1.5`.
- `ldd bin/goo`: libm, libstdc++, libz, libzstd, libc, libgcc_s from `/lib64` (host).

Default: `exec /usr/bin/gcc`, `-fuse-ld=lld`, `-L/usr/lib64/llvm23/lib64 -lLLVM-23`; `.comment`: `LLD 23.1.6`, `GCC 16.2.1`.

## Step 7: counts, same sitting, same machine

| Suite | hermetic_cc | default (control) |
|---|---|---|
| `tools/golden_bazel.sh` | 534 passed, 9 failed (the 9 are the committed known-fail list) PASS | 534 passed, 9 failed, PASS |
| `bazel test //tests/unit/...` | 16 of 16 pass | 16 of 16 pass |
| `//tests/probes:arc_reassign_probe` | pass | pass |

`golden_bazel.sh` takes no config. It runs `bazel-bin/...`, so build with the wanted config first. A stale
`bazel-bin` from the other config would be tested silently. The `.comment` check above shows which one ran.
Note: `goo` links the Goo programs it compiles with the host linker, so the golden run does not test the toolchain linker on the output programs.
Not run: the 164 probe tests as a whole, `make verify-core` (excluded by the task).

## Step 8: sysroot

### Attempt 1: Chromium Debian stretch sysroot (failed)

Chromium Debian stretch amd64 sysroot (glibc 2.24, gcc 6.3 libstdc++), sha256
`84656a6df544ecef62169cfe3ab6e41bb4346a62d3ba2a045dc5a0a2ecea94a3`. Compile worked. Link failed with
16 undefined symbols: no libzstd (8 `ZSTD_*`), libstdc++ 6.3 too old (`__throw_bad_array_new_length`,
`_Sp_make_shared_tag::_S_eq`, `basic_stringstream`), glibc 2.24 too old (`__libc_single_threaded`).

### What the LLVM 23.1.5 archives need

Measured with `llvm-nm` on the 67 archives that `@llvm_hermetic` links: 333 symbols stay undefined
after the archives are matched against each other. Matched against the host libs:
- libstdc++: newest version is `GLIBCXX_3.4.29` (`std::__throw_bad_array_new_length`, gcc 12 or later).
- glibc: newest is `GLIBC_2.34` (`pthread_create`, `pthread_once`, ... moved into libc.so in 2.34). `__libc_single_threaded` needs 2.32.
- zlib and libzstd (LLVMSupport).

### Source chosen: pinned Ubuntu 24.04 (noble) packages, no tarball

Option 1 (a published, maintained x86_64 sysroot archive) found none that fits. Chromium publishes Debian
bullseye (glibc 2.31, gcc 10, below 2.34) for amd64; its trixie sysroot is riscv64 only. The toolchains_llvm tests use stretch.
Others in the search are generators (Docker based) with no published bytes.
Option 2 taken: build from pinned `.deb` files. Ubuntu 24.04 is also the CI runner OS (glibc 2.39).
- Source: `https://snapshot.ubuntu.com/ubuntu/20261101T000000Z/` (Canonical snapshot service, keeps old files).
- 12 packages, newest of `noble`, `noble-updates`, `noble-security` at that timestamp:
  libc6 and libc6-dev 2.39-0ubuntu8.9, linux-libc-dev 6.8.0-147.147, libgcc-13-dev, libstdc++-13-dev and gcc-13-base 13.3.0-6ubuntu2~24.04.1,
  libstdc++6, libgcc-s1 and gcc-14-base 14.2.0-4ubuntu2~24.04.1 (runtime libstdc++ has GLIBCXX up to 3.4.33),
  zlib1g and zlib1g-dev 1:1.3.dfsg-3.1ubuntu2.3, libzstd1 and libzstd-dev 1.5.5+dfsg2-2build1.1.
  noble has no `libstdc++-14-dev` in main, so headers are gcc 13 (`usr/include/c++/13`) and the runtime library is 14. Both satisfy 3.4.29.
- Pins: `third_party/llvm/sysroot_lock.bzl` holds the sha256 of each `.deb` (taken from the Packages index of that snapshot, so the pin source is Canonical's index).
  `tools/sysroot_lock.py` prints that file from the three Packages.xz indexes (sorted by name, `LC_ALL=C python3 -I`), and it is the only way the lock is made.
- Why a repository rule and not a script plus tarball: `third_party/llvm/sysroot.bzl` downloads each `.deb` (sha256 checked),
  unpacks the `ar` container (`type = "deb"`), extracts `data.tar.zst` into one directory, and adds the usr-merge symlinks `lib` and `lib64`.
  The result is a pure function of the lock file, so there is no tarball to host and no script that runs outside Bazel.
  Trade-off: a tarball would be one file to mirror. This design needs snapshot.ubuntu.com to stay up. Mirror the 12 URLs before CI depends on them.
- Wiring: `MODULE.bazel` `llvm_tc.sysroot(label = "@llvm_sysroot//sysroot")`, `stdlib = stdc++`, `cxx_include_layout = debian`. `--config=hermetic_cc_sysroot` selects it.

### Failures and fixes

1. `type = "deb"` left `data.tar.zst` unextracted, so `stdio.h` was not found. Fix: one directory for each package, then `rctx.extract` of `data.tar.zst`.
2. Nothing else. The first full build after that passed with 0 compile warnings.

### Evidence

- Build: `bazel build --config=hermetic_cc_sysroot //src/compiler:goo //src/runtime:goo_runtime_archive` passes.
- `readelf -p .comment`: `GCC: (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0` (from the sysroot crt files), `Linker: LLD 23.1.5`, `clang version 23.1.5`.
- aquery over all 127 compile, link and archive actions of the two targets (`--config=hermetic_cc_sysroot`): every compile and link
  flag set uses `--sysroot=external/+llvm_ext+llvm_sysroot/sysroot/`. The only absolute host path in the 127 actions is
  `PATH=/usr/bin:/usr/local/bin` in the action environment (`cc_wrapper.sh` needs host shell tools). No `/usr/include`, `/usr/lib`, `/lib64` in any flag.
  Positive control: the same grep on the default config finds `/usr/bin/gcc`.
- Run time (`ldd`, `readelf -d`): NEEDED `libm.so.6 libstdc++.so.6 libz.so.1 libzstd.so.1 libgcc_s.so.1 libc.so.6 ld-linux-x86-64.so.2`,
  all resolved from host `/lib64` (no RPATH, no RUNPATH). Interpreter `/lib64/ld-linux-x86-64.so.2`. Highest needed symbol versions: `GLIBC_2.38` (C23 `__isoc23_*` functions).
  So the binary needs a host with glibc 2.38 or later and the zlib and libzstd shared libs: Ubuntu 24.04 is enough. Static linking of libstdc++, zlib and zstd would remove this and is not tried.

### Counts, same sitting

| Suite | hermetic_cc_sysroot | default (control) |
|---|---|---|
| `tools/golden_bazel.sh` (build first, `.comment` checked) | 534 passed, 9 failed, PASS | 534 passed, 9 failed, PASS |
| `bazel test //tests/unit/...` plus `arc_reassign_probe` | 17 of 17 pass | 17 of 17 pass |
| `arc_reassign_probe` with `GOO_PROBE_NO_SKIP=1` (valgrind installed) | PASS, "valgrind clean" | PASS |

## Step 9: sizes

| Archive | Download | Extracted (`~/.cache/bazel/.../cache/repos/v1/contents`) |
|---|---|---|
| LLVM-23.1.5-Linux-X64.tar.xz | 2,014,093,084 bytes (1.9 GiB) | 12 GB |
| debian_stretch_amd64_sysroot.tar.xz (attempt 1, failed) | 33,286,088 bytes (32 MiB) | 191 MB |
| 12 Ubuntu noble `.deb` files (sysroot, attempt 2) | 14,679,396 bytes (14 MiB) in total | 81 MB (`du`; 9 dangling libgcc `.so` symlinks, harmless) |
| toolchains_llvm 1.13.0 and dependencies | small (less than 10 MB, not measured one by one) | |

The first fetch took about 8 minutes (extraction dominates). Every output base, CI cache and
developer checkout pays 12 GB unless the repository cache is shared.

## Step 12c: static runtime libraries

Config: `--config=hermetic_static` (`.bazelrc`) is `hermetic_cc_sysroot` plus `--define=goo_hermetic_static=1`.
`third_party/llvm/llvm.bzl` selects the `linkopts` of `@llvm_hermetic//:llvm_c` on that define:
`-static-libgcc -Wl,-Bstatic -lstdc++ -lz -lzstd -Wl,-Bdynamic -lrt -ldl -lm -lpthread`.
The default and `hermetic_cc_sysroot` link lines do not change. libc, libm and the loader stay dynamic (a static glibc breaks `dlopen` and NSS).

Static archives in the sysroot (no new `.deb`, nothing downloaded):
- `usr/lib/gcc/x86_64-linux-gnu/13/libstdc++.a`, `libgcc.a`, `libgcc_eh.a` (from libstdc++-13-dev and libgcc-13-dev)
- `usr/lib/x86_64-linux-gnu/libz.a` (zlib1g-dev), `libzstd.a` (libzstd-dev), `libm.a`

Measured, same machine and sitting (load average 8 to 10 from other sessions). Compile = `goo -O2 -o out examples/shortcircuit_probe.goo`, 5 runs after 1 warm-up, median.

| Item | hermetic_cc_sysroot | hermetic_static |
|---|---|---|
| Size of `goo` | 62,752,104 bytes | 64,950,168 bytes (+2.2 MB) |
| NEEDED | libm, libstdc++, libz, libzstd, libgcc_s, libc, ld-linux | libm, libc, ld-linux |
| Highest GLIBC_ | 2.38 | 2.38 |
| Highest GLIBCXX_ | 3.4.30 | none |
| Median compile, run 1 | 35.5 ms (earlier) / 34.2 ms | 34.4 ms |
| Median compile, run 2 | 34.4 ms | 34.5 ms |

Behaviour (both configs, same sitting): `golden_bazel.sh` 534 passed, 9 failed (the known list), PASS. `//tests/unit/...` 16 of 16 pass (the control result was cached from the earlier run).
`arc_reassign_probe` with `GOO_PROBE_NO_SKIP=1`: PASS, "valgrind clean", both configs.

Portability: `env -i PATH=/usr/bin:/bin LD_DEBUG=libs ./goo version` loads only `libm.so.6`, `libc.so.6` and the loader. The binary compiled and ran `shortcircuit_probe.goo` there.
In a new container from `localhost/goolang-build:local` (Ubuntu 24.04, glibc 2.39), `goo version` and a compile with `--linker cc` pass (that image has no `gcc` command). Limit: that image
also holds libstdc++, libz and libzstd, so the container run does not prove independence from them. The `LD_DEBUG` output does.

Recommendation: use static linking in the real switch. It passes the decision rule: same counts, valgrind clean, +2.2 MB (below 10 MB), compile time within noise (under 1%).
The host needs only glibc 2.38 or later.

## Recommendation and risks

Switch the real build in two steps.
1. Keep LLVM and clang from this download, but pick the LLVM major deliberately (decide 18 or 21 or 23).
   CI today uses 18. One pinned download makes the workstation and CI equal, so 23.1.5 for both is the
   point of the change. The code has no version guards and was not compiled against 18 here.
2. Use `--config=hermetic_cc_sysroot` as the real config (done in this spike, step 8). The binary still loads glibc, libstdc++, libz and libzstd from the host at run time and needs glibc 2.38 or later.
   Mirror the 12 `.deb` URLs, because snapshot.ubuntu.com is a single point of failure.

Risks:
- 12 GB extracted and 8 minutes for the first fetch. CI needs a persistent repository cache.
- The `@llvm` rule still runs host `llvm-config` and enforces the version floor even under the hermetic config. This is a hard host dependency in an "hermetic" build.
- The 67-archive list is literal. A new LLVM API area (a new `LLVM*` component) needs a list edit. `codegen.c` initialises only native and WebAssembly.
- Static LLVM makes `goo` 62 MB (shared host build is far smaller).
- Clang warns where gcc did not (one case found). More may appear in code not yet built under bazel (sanitizer configs already use clang).
- `goo` links user programs with host `gcc` by default, so the toolchain does not cover the compile-and-link of Goo programs. `--linker=` exists (see `.bazelrc` notes).
- Behaviour comparison covers only golden, 16 unit tests and one probe. The full probe set needs a run before any switch.
