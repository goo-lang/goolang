#!/usr/bin/env bash
# The Make gate host-fingerprint-selftest runs two scripts in turn. One Bazel
# target must run both, so a green target means what the green Make gate means.
# Each script locates its sibling files itself, so run them from where they are.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
"$here/host_fingerprint.sh" --self-test || exit 1
"$here/bazel_local_test.sh" || exit 1
