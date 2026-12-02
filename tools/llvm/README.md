# The trimmed LLVM archive

The build downloads the upstream LLVM 23.1.5 archive (2,014 MB). The build
uses about 11 percent of it. This directory holds the tools that make a
smaller archive of the files that the build uses: 45 manifest entries, 667
archive members, about 223 MB.

The archive is an unmodified subset of the upstream release. `NOTICE.txt` goes
into the archive root. It names the upstream URL and sha256, the selection and
the licence (Apache License v2.0 with LLVM Exceptions).

| File | Use |
|---|---|
| `manifest.txt` | The selection, with the audit evidence named in its header. A change here changes the archive sha256. |
| `NOTICE.txt` | The notice and licence text that go into the archive root. |
| `upstream.txt` | The UPSTREAM pin (`url`, `sha256`, `strip_prefix`, `version`). `repack.sh` and the workflow read it. |
| `repack.sh` | Makes the archive from the upstream archive. `--gate` is the gate: `--self-test`, then `--check-pins`. |
| `expected.sha256` | The `tar_sha256` and `txz_sha256` that a correct run gives. |

## Make and verify the archive

Download is a separate step. `repack.sh` reads the sha256, the strip_prefix and
the version from `upstream.txt`, and it refuses a file with another sha256.

    tools/llvm/repack.sh --upstream LLVM-23.1.5-Linux-X64.tar.xz --out /some/empty/dir

It prints `tar_sha256` (the uncompressed tar) and `txz_sha256` (the file), and
it compares both with `expected.sha256`.

- A different `tar_sha256` means that the selection or the upstream file changed.
- The same `tar_sha256` and a different `txz_sha256` means that your xz version
  differs from the one in `expected.sha256`. The content is the same. The script
  prints one `NOTE` line with both values and the xz version, and it exits 0.

The `tar_sha256` is the identity of the archive, and only a difference there fails.
`MODULE.bazel` pins the `txz_sha256` of the published asset, which the workflow prints.

## Where each pin lives

| Pin | File | Value |
|---|---|---|
| Upstream URL, sha256, strip_prefix | `tools/llvm/upstream.txt` | The upstream archive that `repack.sh` trims. |
| Trimmed asset URL, sha256, strip_prefix | `MODULE.bazel` (`llvm_tc.toolchain`) | The release asset that the build downloads. |
| Expected `tar_sha256` and `txz_sha256` | `tools/llvm/expected.sha256` | What a correct `repack.sh` run gives. |

The gate `//tests/probes:llvm_repack_selftest` runs `repack.sh --gate`. Its
`--check-pins` step reads the real files and fails (exit 1) when:

- the sha256 of `MODULE.bazel` differs from `txz_sha256` in `expected.sha256`
- the URL of `MODULE.bazel` does not end with the release tag and asset name
  that `repack.sh` makes (`toolchain-llvm-<version>-goo1/<strip_prefix>-goo1.tar.xz`)
- the `strip_prefix` of `MODULE.bazel` differs from the one in `upstream.txt`
- the `llvm_version` of the `llvm_tc.toolchain` block differs from `version` in
  `upstream.txt` (another `llvm_version` line in `MODULE.bazel` is not read)

When you publish a new asset, change `expected.sha256` and `MODULE.bazel` in the
same commit, or the gate fails.

The tar is deterministic: sorted names, `--mtime=@0`, owner 0:0, GNU format.
xz runs with `-T4 -9`. A fixed thread count keeps the output the same on a
host with one core, where `-T0` would select a single-thread stream.

## Check without a download

Make the archive with `repack.sh` from the upstream file in the Bazel
repository cache. Put the result in a directory under its asset name. Run
`bazel build //src/compiler:goo --distdir=DIR --repository_disable_download`,
then `bazel test //:verify_core --config=hermetic --repository_disable_download`.

## Publish

The workflow `.github/workflows/llvm-repack.yml` (manual) downloads the
upstream archive from the URL in `upstream.txt`, runs `repack.sh` and keeps the
result as a workflow artifact. With the input `publish` set to true, it makes
the release `toolchain-llvm-23.1.5-goo1` and uploads the asset. It never
overwrites an asset: if the release exists, it compares the sha256 and fails on
a difference.

`MODULE.bazel` fetches that release asset. A new asset needs a new release tag
(change `RELEASE_SUFFIX` in `repack.sh`), a new `MODULE.bazel` pin and a new
`expected.sha256`.
