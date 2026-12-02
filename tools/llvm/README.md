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
| `repack.sh` | Makes the archive from the upstream archive. `--self-test` is the gate. |
| `expected.sha256` | The `tar_sha256` and `txz_sha256` that a correct run gives. |

## Make and verify the archive

Download is a separate step. `repack.sh` reads the URL, the sha256 and the
strip_prefix from `MODULE.bazel`, and it refuses a file with another sha256.

    tools/llvm/repack.sh --upstream LLVM-23.1.5-Linux-X64.tar.xz --out /some/empty/dir

It prints `tar_sha256` (the uncompressed tar) and `txz_sha256` (the file), and
it compares both with `expected.sha256`.

- A different `tar_sha256` means that the selection or the upstream file changed.
- The same `tar_sha256` and a different `txz_sha256` means that your xz version
  differs from the one in `expected.sha256`. The content is the same. The script
  prints one `NOTE` line with both values and the xz version, and it exits 0.

The `tar_sha256` is the identity of the archive, and only a difference there fails.
`MODULE.bazel` pins the `txz_sha256` of the published asset, which the workflow prints.

The tar is deterministic: sorted names, `--mtime=@0`, owner 0:0, GNU format.
xz runs with `-T4 -9`. A fixed thread count keeps the output the same on a
host with one core, where `-T0` would select a single-thread stream.

## Check without a download

Use `--distdir` with `--repository_disable_download`, and a scratch copy of the
repository whose `MODULE.bazel` points at the new archive. Run
`bazel build //src/compiler:goo` and `bazel test //:verify_core --config=hermetic`.

## Publish

The workflow `.github/workflows/llvm-repack.yml` (manual) downloads the
upstream archive, runs `repack.sh` and keeps the result as a workflow artifact.
With the input `publish` set to true, it makes the release
`toolchain-llvm-23.1.5-goo1` and uploads the asset. It never overwrites an
asset: if the release exists, it compares the sha256 and fails on a difference.

A later change switches `MODULE.bazel` to the release URL and the new sha256.
This change does not touch `MODULE.bazel`.
