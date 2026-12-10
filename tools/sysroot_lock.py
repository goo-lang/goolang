#!/usr/bin/env python3
"""Makes the package lock of the hermetic sysroot (third_party/llvm/sysroot_lock.bzl).

The trust chain that this tool checks BEFORE it writes any pin:

  committed keyring --gpgv--> InRelease --sha256--> Packages.xz --sha256--> .deb

1. gpgv verifies the OpenPGP signature of each suite's InRelease against the
   keyring in the repository (third_party/llvm/ubuntu-archive-keyring.gpg).
   Only the text that gpgv writes out (the signed text) is read afterwards,
   never the raw file, so unsigned lines beside a signature cannot be read.
2. The sha256 and the size of each Packages.xz must equal the entry in that
   signed text.
3. Only then are the .deb sha256 values taken from the Packages file.

THE KEYRING (third_party/llvm/ubuntu-archive-keyring.gpg) holds two keys, taken
from the Ubuntu `ubuntu-keyring` package file ubuntu-archive-keyring.gpg
(not from a keyserver) and exported alone, without the CD image key:
  790B C727 7767 219C 42C8 6F93 3B4F E6AC C0B2 1F32  Archive Signing Key (2012)
  F6EC B376 2474 EDA9 D21B 7022 8719 20D1 991B C93C  Archive Signing Key (2018)
The fingerprints equal the ones in "GPG Keys used by Ubuntu" at
https://wiki.ubuntu.com/SecurityTeam/FAQ (read 2026-11-28). The 2018 key signs
the InRelease files of snapshot 20261101T000000Z. To change the keyring, compare
the new fingerprints with that page first.

Any failure stops the tool with a non-zero status and writes nothing. A missing
gpgv is a failure too: the check is never skipped.

Usage (run as: LC_ALL=C python3 -I tools/sysroot_lock.py ...):
  sysroot_lock.py fetch TIMESTAMP DIR              download InRelease and Packages.xz
  sysroot_lock.py lock  TIMESTAMP KEYRING DIR      verify, then print the lock
  sysroot_lock.py --self-test FIXTURE_DIR          check the verification itself
DIR holds the archive layout: dists/SUITE/InRelease and
dists/SUITE/main/binary-amd64/Packages.xz. `lock` takes --suites (default:
noble noble-updates noble-security).
"""
import hashlib
import lzma
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request

SUITES = ["noble", "noble-updates", "noble-security"]
INDEX = "main/binary-amd64/Packages.xz"
BASE = "https://snapshot.ubuntu.com/ubuntu/"

# Resolved by hand, not by a dependency solver: the list is the review surface.
# libc6-dev: crt*.o, libc.so linker script, headers.  libgcc-13-dev: crtbegin,
# libgcc.a.  libstdc++-13-dev: C++ headers (noble has no -14-dev in main/updates)
# and libstdc++.a (the LLVM 23 static archives need GLIBCXX_3.4.29 and
# GLIBC_2.34).  zlib and zstd: LLVMSupport.
WANTED = [
    "gcc-13-base", "gcc-14-base", "libc6", "libc6-dev", "libgcc-13-dev", "libgcc-s1",
    "libstdc++-13-dev", "libstdc++6", "libzstd-dev", "libzstd1",
    "linux-libc-dev", "zlib1g", "zlib1g-dev",
]


class VerifyError(Exception):
    pass


def vkey(v):
    # Good enough to order two Ubuntu revisions of one upstream version.
    return [int(p) if p.isdigit() else p for p in re.split(r"(\d+)", v)]


def verified_text(inrelease, keyring):
    """The signed text of an InRelease file, or VerifyError."""
    gpgv = shutil.which("gpgv")
    if gpgv is None:
        raise VerifyError("gpgv is not installed; the signature check cannot run (no skip)")
    if not os.path.isfile(keyring):
        raise VerifyError("keyring not found: %s" % keyring)
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "signed.txt")
        # --homedir: an empty home, so no key of the machine is trusted.
        p = subprocess.run(
            [gpgv, "--homedir", tmp, "--keyring", os.path.abspath(keyring),
             "--status-fd", "1", "--output", out, inrelease],
            capture_output=True, text=True)
        if p.returncode != 0 or "[GNUPG:] GOODSIG" not in p.stdout or "[GNUPG:] VALIDSIG" not in p.stdout:
            raise VerifyError("bad signature on %s: %s" % (inrelease, (p.stderr or p.stdout).strip()))
        with open(out, encoding="utf-8") as f:
            return f.read()


def sha256_entry(signed, path):
    """(sha256, size) of PATH in the SHA256 section of the signed text."""
    found = []
    in_section = False
    for line in signed.split("\n"):
        if line.startswith("SHA256:"):
            in_section = True
            continue
        if in_section and not line.startswith(" "):
            in_section = False
        if in_section:
            parts = line.split()
            if len(parts) == 3 and parts[2] == path:
                found.append((parts[0], int(parts[1])))
    if len(found) != 1:
        raise VerifyError("%s: %d SHA256 entries in the signed text, need 1" % (path, len(found)))
    return found[0]


def verified_packages(root, suite, keyring):
    """The text of one suite's Packages.xz, after the whole chain is checked."""
    signed = verified_text(os.path.join(root, "dists", suite, "InRelease"), keyring)
    want_hash, want_size = sha256_entry(signed, INDEX)
    with open(os.path.join(root, "dists", suite, INDEX), "rb") as f:
        raw = f.read()
    if len(raw) != want_size or hashlib.sha256(raw).hexdigest() != want_hash:
        raise VerifyError("%s/%s does not match the signed InRelease (sha256 or size)" % (suite, INDEX))
    return lzma.decompress(raw).decode("utf-8")


def make_lock(ts, keyring, root, suites):
    # Verify every suite first: nothing is read from an unverified file.
    texts = [verified_packages(root, s, keyring) for s in suites]
    best = {}
    for text in texts:
        for stanza in text.split("\n\n"):
            d = {}
            for line in stanza.split("\n"):
                if ": " in line and not line.startswith(" "):
                    k, v = line.split(": ", 1)
                    d[k] = v
            n = d.get("Package")
            if n in WANTED:
                if n not in best or vkey(d["Version"]) > vkey(best[n]["Version"]):
                    best[n] = d
    missing = [n for n in WANTED if n not in best]
    if missing:
        raise VerifyError("missing: %s" % missing)
    out = ["# Generated by tools/sysroot_lock.py from snapshot %s. Do not edit." % ts,
           'SNAPSHOT = "%s%s/"' % (BASE, ts),
           "PACKAGES = {"]
    for n in sorted(best):
        d = best[n]
        out.append('    "%s": struct(version = "%s", path = "%s", sha256 = "%s"),' %
                   (n, d["Version"], d["Filename"], d["SHA256"]))
    out.append("}")
    return "\n".join(out) + "\n"


def fetch(ts, root):
    for s in SUITES:
        for rel in ("InRelease", INDEX):
            dest = os.path.join(root, "dists", s, rel)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with urllib.request.urlopen("%s%s/dists/%s/%s" % (BASE, ts, s, rel), timeout=300) as r, \
                    open(dest, "wb") as f:
                f.write(r.read())


def self_test(fix):
    """Good fixture passes; a hash mismatch and a bad signature fail.

    PATH is scrubbed to one directory that holds only gpgv, so the result does
    not depend on what else the machine has. A control with an empty PATH must
    fail too: it proves the check cannot be skipped when gpgv is missing.
    """
    gpgv = shutil.which("gpgv")
    if gpgv is None:
        sys.exit("self-test: gpgv is not installed")
    keyring = os.path.join(fix, "test-keyring.gpg")
    me = os.path.abspath(__file__)
    with tempfile.TemporaryDirectory() as bindir:
        os.symlink(gpgv, os.path.join(bindir, "gpgv"))

        def run(case, path, expect_ok, expect_text):
            p = subprocess.run(
                [sys.executable, "-I", me, "lock", "20260101T000000Z", keyring,
                 os.path.join(fix, case), "--suites", "noble"],
                env={"PATH": path, "LC_ALL": "C"}, capture_output=True, text=True)
            ok = p.returncode == 0
            text_ok = expect_text in (p.stdout + p.stderr)
            verdict = "PASS" if ok == expect_ok and text_ok else "FAIL"
            print("%s  %-22s exit=%d (expected %s)" % (
                verdict, case + ("/nopath" if path == "" else ""), p.returncode,
                "0" if expect_ok else "non-zero"))
            return verdict == "PASS"

        results = [
            run("good", bindir, True, 'SNAPSHOT = "'),
            run("hash_mismatch", bindir, False, "does not match the signed InRelease"),
            run("bad_signature", bindir, False, "bad signature"),
            run("good", "", False, "gpgv is not installed"),
        ]
    if not all(results):
        sys.exit(1)
    print("self-test: all %d cases passed" % len(results))


def main(argv):
    try:
        if argv[:1] == ["--self-test"]:
            return self_test(argv[1])
        if argv[:1] == ["fetch"]:
            return fetch(argv[1], argv[2])
        if argv[:1] == ["lock"]:
            suites = SUITES
            args = argv[1:]
            if "--suites" in args:
                i = args.index("--suites")
                suites, args = args[i + 1:], args[:i]
            sys.stdout.write(make_lock(args[0], args[1], args[2], suites))
            return None
    except VerifyError as e:
        sys.exit("sysroot_lock: %s" % e)
    sys.exit(__doc__)


main(sys.argv[1:])
