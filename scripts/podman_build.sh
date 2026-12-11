#!/bin/bash
# Run a goolang build inside the pinned image.
#
# TWO MODES, because a gate and a person want different things.
#
#   gate <outdir>  Source is COPIED IN from `git archive HEAD`. No host writes,
#                  so rootless-podman file ownership and SELinux labelling never
#                  arise. `git archive` also excludes build/, bin/ and lib/,
#                  which matters: a recursive copy would carry stale artifacts in
#                  and make would treat them as up to date, so two "clean" builds
#                  would compare the same untouched files and pass forever.
#
#   dev [args...]  Source is MOUNTED. Iteration without a rebuild. `:z` is
#                  required on a Fedora host for SELinux; --userns=keep-id stops
#                  root-owned files landing in build/ and bin/.
#
# GATE MODE BUILDS WITH BAZEL, as the shipped build does. The image carries
# Bazel at the version of .bazelversion (Containerfile, pinned by sha256), and
# gate mode runs `make lexer`, the recipe that makes bin/goo and
# lib/libgoo_runtime.a. Dev mode only passes its arguments to make. It mounts
# no repository cache and writes no bazel.bazelrc, so a Bazel recipe in dev
# mode would download from the network. The legacy Make rules (`make lexer-legacy`) are no
# longer the subject of the image gates. See
# docs/superpowers/plans/2026-11-27-make-callers-audit.md.
#
# DEV MODE ONLY: THE IMAGE'S OWN LLVM, BY AN EXPLICIT LLVM_CONFIG. Since plan
# step 12a the Makefile's default LLVM_CONFIG is the Bazel LLVM download
# (build/hermetic/llvm-config), which a dev container does not fetch: without
# it the Makefile prints "LLVM not found" and the Make rules build with
# LLVM_AVAILABLE=0. Dev mode therefore passes the newest /usr/bin/llvm-config-*
# of the image, resolved INSIDE the container, and fails when there is none.
# Gate mode does not need it: `make lexer` is Bazel, which takes its LLVM from
# the repository cache below.
#
# WHAT EACH CONTAINER SHARES WITH THE HOST, and what it must not.
#   - The host's Bazel REPOSITORY cache is mounted READ-ONLY at
#     /bazel-repo-cache and named by an /etc/bazel.bazelrc line. Large
#     downloads then need no second fetch in each container. The mount is
#     read-only, so a container cannot write to the host cache.
#   - The host's DISK cache (~/.cache/goolang-bazel-disk, from --config=local)
#     is NOT mounted. A cache hit would make two builds identical for the wrong
#     reason, which is why ccache is banned from the image. Inside the
#     container that path is empty, and it is gone when the container exits.
#   - The OUTPUT BASE is the default one under the container's own $HOME. Each
#     container is new, so each starts with no output base and compiles
#     everything. The gate checks this with the `ls -A "$HOME/.cache/bazel"` test
#     in the gate payload below, and refuses a container that has an output base.
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${GOO_BUILD_IMAGE:-goolang-build:local}"
MODE="${1:-}"

# CCACHE= is passed on every make line. Makefile:7 is
# `CCACHE ?= $(shell command -v ccache)`, so a future image that gained ccache
# would silently start replaying cached objects.
MAKEVARS='CCACHE= CC=gcc-14'
# GOO_VERSION is computed on the HOST and forwarded with --env below, never
# derived inside the container: the gate builds `git archive HEAD`, which has
# no .git, so anything derived in there resolves differently from a host build
# and breaks byte identity. Same reasoning as SOURCE_DATE_EPOCH.
#
# It needs NO place on any make command line. make imports environment
# variables as variables, and the Makefile reads its default from
# src/compiler/version.bzl only when GOO_VERSION is undefined, so an --env
# value wins and an unset one leaves the default. Verified, because
# an earlier attempt put `$MAKEVARS` into the gate payload below -- which is
# SINGLE-QUOTED, as the comment there says, so it expanded to nothing inside
# the container, silently dropped CC=gcc-14, and the build failed.

case "$MODE" in
  gate)
    OUT="${2:-}"
    if [ -z "$OUT" ]; then echo "usage: $0 gate <outdir>" >&2; exit 2; fi
    mkdir -p "$OUT"
    # Resolve to an absolute path BEFORE any podman call. A relative <outdir>
    # is a valid podman NAMED VOLUME name, so `--volume "$OUT:/out:z"` with a
    # relative $OUT silently creates (or reuses) a volume of that name instead
    # of bind-mounting the host directory. The run then still exits 0, the
    # host directory stays empty, and the artifacts land inside the volume
    # where nothing later looks for them.
    OUT="$(cd "$OUT" && pwd)"
    TAR="$(mktemp)"; trap 'rm -f "$TAR"' EXIT
    ( cd "$ROOT" && git archive HEAD ) > "$TAR"

    # A single `podman run`, with the tar piped straight to the container's
    # stdin. An earlier version of this script used `podman create` /
    # `podman cp` / `podman start` instead, on the belief that stdin was
    # needed for a piped setup script and so was unavailable for the tar
    # stream. That belief was wrong: the `sh -c` payload below is an
    # ARGUMENT, not something read from stdin, so stdin was free the whole
    # time and the four-command sequence bought nothing. `--rm` removes the
    # container on every exit path, including a SIGINT, so no separate
    # `podman rm` is needed either.
    #
    # $MAKEVARS is not used here even though it holds the same two tokens: it
    # is a shell variable, and this payload is single-quoted so it reaches the
    # container literally, unexpanded. Quoting it in a way that would expand
    # inside a single-quoted string hurts readability for a two-token literal,
    # so the flags are written out again below instead.
    # The source directory differs between the two builds of the probe
    # (GOO_GATE_SRC), so a path that leaks into an artifact makes the two
    # differ. Default /src.
    SRC="${GOO_GATE_SRC:-/src}"

    # The host repository cache. `bazel info` is the authority for its path.
    REPO_CACHE="${GOO_BAZEL_REPO_CACHE:-}"
    if [ -z "$REPO_CACHE" ]; then
        REPO_CACHE="$(cd "$ROOT" && bazel info repository_cache 2>/dev/null)" || REPO_CACHE=""
    fi
    if [ -z "$REPO_CACHE" ] || [ ! -d "$REPO_CACHE" ]; then
        echo "podman_build: no Bazel repository cache (got '$REPO_CACHE'); install bazel on the host or set GOO_BAZEL_REPO_CACHE" >&2
        exit 1
    fi

    # label=disable: a :z relabel of the user's whole cache would change the
    # SELinux labels of the host files, and :ro alone is refused under
    # enforcing SELinux. The mount stays read-only.
    # $SRC is expanded by the HOST shell into the payload (--env GOO_SRC), so
    # the payload below stays single-quoted.
    podman run --rm -i \
      --security-opt label=disable \
      --env SOURCE_DATE_EPOCH="$(cd "$ROOT" && git log -1 --format=%ct)" \
      --env GOO_SRC="$SRC" \
      ${GOO_VERSION:+--env GOO_VERSION="$GOO_VERSION"} \
      --volume "$OUT:/out:z" \
      --volume "$REPO_CACHE:/bazel-repo-cache:ro" \
      "$IMAGE" sh -c '
        mkdir -p "$GOO_SRC"
        tar -x -C "$GOO_SRC" || { echo "archive extraction FAILED" >&2; exit 1; }
        cd "$GOO_SRC" || { echo "cannot cd to $GOO_SRC" >&2; exit 1; }
        # Bazel 9 keeps its repo contents cache INSIDE the repository cache
        # and locks it for writing, so a read-only mount fails with "could not
        # acquire lock on repo contents cache". Move that one cache to the
        # container; the downloads are still read from the mount.
        printf "%s\n" "common --repository_cache=/bazel-repo-cache" \
          "common --repo_contents_cache=/tmp/goo-repo-contents" > /etc/bazel.bazelrc || { echo "cannot write /etc/bazel.bazelrc" >&2; exit 1; } # tmp-ok: fresh --rm container, so /tmp is private to this run
        # A new container has no output base. If one exists, this build would
        # not compile for itself, so refuse.
        if [ -n "$(ls -A "$HOME/.cache/bazel" 2>/dev/null)" ]; then
          echo "output base exists before the build; this container is not clean" >&2; exit 1
        fi
        make CCACHE= CC=gcc-14 lexer >/tmp/build.log 2>&1 || { # tmp-ok: fresh --rm container, so /tmp is private to this run
          echo "build FAILED"; tail -40 /tmp/build.log; exit 1; } # tmp-ok: same container-private /tmp
        # build.log first: when a later copy fails, the log is already out.
        cp /tmp/build.log /out/build.log || { echo "cannot copy build.log" >&2; exit 1; } # tmp-ok: same container-private /tmp
        cp bin/goo /out/goo || { echo "cannot copy bin/goo" >&2; exit 1; }
        cp lib/libgoo_runtime.a /out/libgoo_runtime.a || { echo "cannot copy lib/libgoo_runtime.a" >&2; exit 1; }' < "$TAR"
    rc=$?
    exit $rc
    ;;

  dev)
    shift
    # -i keeps stdin open; -t allocates a pty only when the caller has one, so
    # a non-interactive caller (a script, a CI step) does not trip podman's
    # "input device is not a TTY" warning.
    TTY_FLAG=""
    [ -t 0 ] && TTY_FLAG="-t"
    podman run --rm -i $TTY_FLAG \
      --volume "$ROOT:/src:z" \
      --userns=keep-id \
      --env SOURCE_DATE_EPOCH="$(cd "$ROOT" && git log -1 --format=%ct)" \
      ${GOO_VERSION:+--env GOO_VERSION="$GOO_VERSION"} \
      "$IMAGE" sh -c '
        cfg="$(ls /usr/bin/llvm-config-* 2>/dev/null | sort -V | tail -1)"
        [ -x "$cfg" ] || { echo "no /usr/bin/llvm-config-* in the image" >&2; exit 1; }
        exec make LLVM_CONFIG="$cfg" "$@"' make $MAKEVARS "$@"
    ;;

  *)
    echo "usage: $0 {gate <outdir>|dev [make-args...]}" >&2
    exit 2
    ;;
esac
