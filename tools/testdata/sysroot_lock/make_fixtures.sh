#!/bin/sh
# Regenerates the fixtures of `tools/sysroot_lock.py --self-test`. Needs gpg.
# The key is a throwaway made here, with no passphrase. It signs nothing real.
set -eu
out=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
export GNUPGHOME=$tmp/gh; mkdir -m700 "$GNUPGHOME"
gpg --batch --pinentry-mode loopback --passphrase '' \
  --quick-generate-key 'sysroot_lock self-test <selftest@invalid>' rsa2048 sign never 2>/dev/null
gpg --export > "$out/test-keyring.gpg"
mk() { # mk CASE : writes $out/CASE with a valid Packages.xz and a signed InRelease
  d=$out/$1/dists/noble; mkdir -p "$d/main/binary-amd64"
  : > "$tmp/P"
  for n in gcc-13-base gcc-14-base libc6 libc6-dev libgcc-13-dev libgcc-s1 libstdc++-13-dev \
           libstdc++6 libzstd-dev libzstd1 linux-libc-dev zlib1g zlib1g-dev; do
    printf 'Package: %s\nVersion: 1.0\nFilename: pool/%s_1.0_amd64.deb\nSHA256: %064d\n\n' "$n" "$n" 7 >> "$tmp/P"
  done
  xz -c "$tmp/P" > "$d/main/binary-amd64/Packages.xz"
  h=$(sha256sum "$d/main/binary-amd64/Packages.xz" | cut -d' ' -f1)
  s=$(wc -c < "$d/main/binary-amd64/Packages.xz" | tr -d ' ')
  printf 'Suite: noble\nCodename: noble\nSHA256:\n %s %s main/binary-amd64/Packages.xz\n' "$h" "$s" > "$tmp/R"
  gpg --clearsign --output "$d/InRelease" "$tmp/R" 2>/dev/null
}
mk good
mk hash_mismatch
mk bad_signature
# The Packages.xz differs from the file that InRelease signed.
printf 'Package: extra\n\n' | xz -c >> "$out/hash_mismatch/dists/noble/main/binary-amd64/Packages.xz"
# The signed text changes after signing, so the signature no longer matches.
sed -i 's/^Codename: noble/Codename: noblx/' "$out/bad_signature/dists/noble/InRelease"
