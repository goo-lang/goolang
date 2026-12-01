# Build image for reproducible goolang builds.
#
# PINNED BY DIGEST, NOT TAG. A tag is a moving pointer, so `ubuntu:24.04` today
# and in six months are different images and would produce different binaries.
#
# The package list matches .github/workflows/tests.yml, plus two packages for
# the Bazel download (curl and ca-certificates), so this image
# reproduces the environment CI already validates rather than adding a fourth
# toolchain to reason about.
FROM docker.io/library/ubuntu@sha256:1e0a86e57d247923571b75e0aaf48a1449cf8c543d51fb3e07a4a7d7bfa79316

# ccache is deliberately ABSENT. See scripts/podman_image_probe.sh for why.
RUN apt-get update && apt-get install -y --no-install-recommends \
        make gcc-14 bison llvm-dev clang libblocksruntime-dev \
        valgrind cmake python3 \
        libjson-c-dev libcurl4-openssl-dev zlib1g-dev \
        curl ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# Bazel, pinned by sha256. The version equals .bazelversion; the digest comes
# from the release's own bazel-9.2.0-linux-x86_64.sha256 asset. `sha256sum -c`
# fails the image build on a mismatch. NOT bazelisk: bazelisk downloads Bazel
# a second time at the first run, and that second download has no pin.
# curl and ca-certificates exist for this step only; they are the two packages
# that the list above has beyond .github/workflows/tests.yml.
ARG BAZEL_VERSION=9.2.0
RUN curl -fsSL -o /usr/local/bin/bazel \
        "https://github.com/bazelbuild/bazel/releases/download/${BAZEL_VERSION}/bazel-${BAZEL_VERSION}-linux-x86_64" \
    && echo "7668a95db1250f12c40407251e4e203b4ec8bf39bc495d2f485b2d8c99048694  /usr/local/bin/bazel" | sha256sum -c - \
    && chmod 0755 /usr/local/bin/bazel

# Record what actually resolved. A build that cannot say what produced it is
# hard to audit later.
#
# record_toolchain.sh runs under `set -euo pipefail` and checks each command's
# own exit status, so a broken tool fails THIS BUILD, not just the file it
# writes. An inline `RUN { cmd1; cmd2; } > file` group has no `set -e` of its
# own — one broken command inside it used to write nothing for that line, and
# the build still succeeded with a shorter, plausible-looking file.
COPY scripts/record_toolchain.sh /usr/local/bin/record_toolchain.sh
RUN chmod +x /usr/local/bin/record_toolchain.sh \
    && /usr/local/bin/record_toolchain.sh \
    && rm -f /usr/local/bin/record_toolchain.sh

WORKDIR /src
