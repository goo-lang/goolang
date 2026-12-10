# Hermetic sandbox spike (Task 11)

Date: 2026-11-28. Bazel 9.2.0. Workstation: Fedora, gcc 16, 32 cores, shared with other sessions. Branch `spike/hermetic-sandbox`. Throwaway: nothing but this report is committed.

## Verdict

The hermetic sandbox WORKS on this workstation, and it CLOSES I2 (symlink escape). Step 4 (CI image) was NOT run: it needs a pushed draft PR, and this spike did not push. The controller runs Step 4 from the commands below.

## Confirmed flag names (`bazel help test --long`, 9.2.0)

- `--[no]experimental_use_hermetic_linux_sandbox` (default false). Help text: do not mount root, mount only what `--sandbox_add_mount_pair` provides. Input files are HARD-LINKED into the sandbox, not symlinked. If the inputs sit on a different filesystem from the sandbox, they are copied.
- `--sandbox_add_mount_pair=<path>` or `<source>:<target>`, repeatable. A bind mount. The TARGET must already exist in the sandbox root. Bazel stops with "Mount target '/libexec' does not exist" for a new top-level path, so `/usr/libexec:/libexec` is not possible.
- `--sandbox_default_allow_network`, `--sandbox_block_path`, `--sandbox_writable_path` exist. They were not needed.

## Failures, each with the fix

The unit tests (`//tests/unit/...`, 16 tests) were the first run.

| # | Symptom | Cause | Fix |
|---|---|---|---|
| 1 | Every test exits 1 in 0.0s, no log | `/bin/bash` (the test runner) absent. Fedora `/bin` is a symlink to `usr/bin`, and the sandbox root is empty | `--sandbox_add_mount_pair=/usr` and `=/bin` |
| 2 | `/usr` alone still fails | The `/bin` symlink does not exist in the sandbox root | add `/bin` (a mount of the symlink works) |
| 3 | Unit tests then PASS (16/16) | none | none |
| 4 | Probes: `gcc: '-fuse-linker-plugin', but liblto_plugin.so not found` and `/lib64/ld-linux` missing | `/lib64` absent. The ELF interpreter lives there | add `/lib64` |
| 5 | Probes: `collect2: cannot find 'ld'` | `/usr/bin/ld` is a symlink to `/etc/alternatives/ld` | add `/etc/alternatives` |
| 6 | Probes: `gcc: cannot execute 'cc1'` | The default test PATH is `/bin:/usr/bin:/usr/local/bin`. gcc found as `/bin/gcc` derives its prefix `/bin/../libexec`, and no `/libexec` exists in the sandbox root (and cannot be mounted, see flags) | `--test_env=PATH=/usr/bin:/usr/local/bin`, so gcc is `/usr/bin/gcc` and `../libexec` is `/usr/libexec` |

The plan listed `/lib`. It is NOT needed here: `/usr/lib` is reached through `/usr`.

## Final mount list and command

```
bazel test <targets> \
  --experimental_use_hermetic_linux_sandbox \
  --sandbox_add_mount_pair=/usr \
  --sandbox_add_mount_pair=/bin \
  --sandbox_add_mount_pair=/lib64 \
  --sandbox_add_mount_pair=/etc/alternatives \
  --test_env=PATH=/usr/bin:/usr/local/bin
```

Checked by removal: dropping `/lib64` fails all 10 probes (item 4). Dropping `/etc/alternatives` fails (item 5). Dropping `/lib` is harmless. The compile and link actions of the build also ran in the hermetic sandbox, after `bazel clean` and with `--disk_cache=` (no action cache hit): 205 sandboxed actions, 26 of 26 tests pass.

Note: a hermetic run without the mount pairs or the PATH override fails every test. The flag must travel with the mounts as one `--config`.

## Step 2: ten probe targets, default and hermetic

All ten PASS under both sandboxes (with the final flags above):

1. `//tests/probes:arc_reassign_probe` (valgrind gate)
2. `//tests/probes:ast_free_leak_probe` (valgrind gate)
3. `//tests/probes:arc_map_key_local_probe` (valgrind-family arc gate)
4. `//tests/probes:exit_code_probe` (compiles and runs Goo programs)
5. `//tests/probes:goo_test_probe` (compiles and runs Goo test packages)
6. `//tests/probes:file_io_probe` (compiles and runs a Goo program, file I/O)
7. `//tests/probes:chan_probe` (compiles and runs a Goo program, goroutines)
8. `//tests/probes:map_probe` (compiles and runs a Goo program)
9. `//tests/probes:link_flags_probe` (drives the linker through the compiler)
10. `//tests/probes:array_bounds_probe__arb_oob` (generated fixture probe, expected abort)

## Step 3: positive control (the main result)

Scratch test in an uncommitted package `zz_scratch` (removed after the run): a `sh_test` with NO `data`, whose script ran `cat "$(dirname "$(realpath "$0")")/../Makefile"`. The path uses one `..` because the scratch package is one level deep. The plan's two `..` fit a package two levels deep. A first attempt with two `..` failed in BOTH sandboxes for a path reason, so it was discarded and is not evidence.

| Sandbox | Result | Output |
|---|---|---|
| default | PASSED | `ESCAPED: read Makefile outside declared inputs` |
| hermetic (flags above) | FAILED | `cat: /execroot/_main/bazel-out/k8-fastbuild/bin/zz_scratch/escape.runfiles/_main/zz_scratch/../Makefile: No such file or directory` |

So the control can report both outcomes. The default sandbox lets `realpath` leave through the input symlink and read an undeclared file. The hermetic sandbox hard-links the inputs, so `realpath` stays inside the chroot, and the undeclared file does not exist. The flag CLOSES I2 on this machine. The same runs also show that declared files stay readable (the 10 probes and 16 unit tests pass).

Limit: only the `realpath` form was exercised. The `readlink -f`, `pwd -P` and `cd "$(dirname "${BASH_SOURCE[0]}")/.."` forms resolve through the same mechanism, but were not each run. Hard links fall back to copies across filesystems, which also keeps them inside the chroot.

## Time overhead (one sitting, `--nocache_test_results` on every run)

Targets: the 10 probes plus `//tests/unit/...` (26 tests). The machine was loaded by other sessions. `uptime` load average: 9.8 to 10.2 before the warm runs, 16.5 to 25 before the cold runs.

Warm (compile actions cached, tests re-run):

| Run | default | hermetic |
|---|---|---|
| 1 | 1.41 s | 1.60 s |
| 2 | 2.83 s | 2.24 s |
| 3 | 2.82 s | 1.54 s |

No measurable overhead; the noise (1.4 to 2.8 s) is larger than any difference.

Cold (`bazel clean` first, `--disk_cache=` empty, so every compile and link runs):

| Run | default | hermetic |
|---|---|---|
| 1 | 3.80 s | 8.29 s |
| 2 | 3.92 s | 5.40 s |

Hermetic costs about 1.4x to 2.2x on a cold build (+1.5 to +4.5 s on a 332-action graph). The cause is hard-linking or copying every input into each action. The load rose during these runs (16 to 25), so treat the cold figure as an upper bound. Two runs are too few for a tight number. The absolute cost is small because this graph is small. Cold cost grows with inputs for each action (the whole `include/` tree and `goostd/` for each probe).

## Step 4 for the controller (CI image, NOT run)

On a draft PR, add a step to `.github/workflows/bazel.yml` after `bazel test //...`. The runner is ubuntu-24.04. `/bin`, `/lib` and `/lib64` are symlinks there too. gcc-14 is invoked as `/usr/bin/gcc-14` through `--repo_env=CC`, but the probes' link step runs plain `gcc` (gcc-13 on that image) from the test PATH. That is the same as the existing non-hermetic job. Proposed step:

```
      - name: Hermetic sandbox spike (probes)
        run: |
          bazel test //tests/unit/... \
            //tests/probes:arc_reassign_probe //tests/probes:ast_free_leak_probe \
            //tests/probes:arc_map_key_local_probe //tests/probes:exit_code_probe \
            //tests/probes:goo_test_probe //tests/probes:file_io_probe \
            //tests/probes:chan_probe //tests/probes:map_probe \
            //tests/probes:link_flags_probe //tests/probes:array_bounds_probe__arb_oob \
            --repo_env=CC=/usr/bin/gcc-14 \
            --repo_env=GOO_LLVM_CONFIG=${{ steps.tc.outputs.llvm_config }} \
            --experimental_use_hermetic_linux_sandbox \
            --sandbox_add_mount_pair=/usr \
            --sandbox_add_mount_pair=/bin \
            --sandbox_add_mount_pair=/lib64 \
            --sandbox_add_mount_pair=/etc/alternatives \
            --test_env=PATH=/usr/bin:/usr/local/bin \
            --nocache_test_results --test_output=errors
```

Expected differences to check on that image:

- `llvm-config` and the LLVM libraries live under `/usr/lib/llvm-*`: inside `/usr`, so covered.
- The GitHub runner's `$HOME` and `/home/runner/.cache` are not mounted. If a gate needs the bazelisk or disk cache path, a failure names it.
- Ubuntu may need `/etc/alternatives` only for `ld` or `cc`. If the step passes without it, drop it.
- Run the positive control there too: add the uncommitted `zz_scratch` package (script above, no `data`) and expect PASS without the flags and FAIL with them.
- If the runner kernel forbids user namespaces for the sandbox, Bazel reports it at the first action. Record that, because it would make the flag unusable in CI.

## Recommendation for the family plan

1. Run the migrated gate families under the hermetic sandbox, as a named config. Proposed `.bazelrc` lines (not applied by this spike):
   ```
   build:hermetic --experimental_use_hermetic_linux_sandbox
   build:hermetic --sandbox_add_mount_pair=/usr
   build:hermetic --sandbox_add_mount_pair=/bin
   build:hermetic --sandbox_add_mount_pair=/lib64
   build:hermetic --sandbox_add_mount_pair=/etc/alternatives
   test:hermetic --test_env=PATH=/usr/bin:/usr/local/bin
   ```
   It closes I2 by mechanism, so the realpath lint becomes a second layer, not the only layer.
2. Cost: negligible when warm (inside noise), about 1.4x to 2.2x on a cold build, a few seconds on this graph. This is acceptable for the gate that decides a cached PASS.
3. Make the config the default for `//:verify_core` only after Step 4 passes on the CI image. Until then keep the lint and the nightly uncached comparison as the I2 defence.
4. A gate that needs a host path outside the four mounts (podman, network tools, `/tmp/goo_proof_cache`, `.git`, `/proc`) will fail under this config. Such a gate is `no-cache` or `no-sandbox` already (I5, I6, I9), so it keeps the default sandbox. Do not widen the mounts to make one gate pass: each added mount re-opens a host input, and I3 (the host fingerprint) must then cover it.
5. Keep the positive control as a permanent teeth gate: a `sh_test` that reads an undeclared file and must FAIL under `--config=hermetic` and PASS without it. A hermetic config without that test can silently stop closing I2 (for example if a mount of `/` is added).
6. Mounts expose the whole of `/usr`, so I3 stays open for host tools. The hermetic sandbox does NOT replace the host fingerprint.
