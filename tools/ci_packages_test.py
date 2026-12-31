#!/usr/bin/env python3
"""Unit test of tools/ci_packages.sh. Stubs stand in for sudo and apt-get, so nothing is installed."""
import os
import pathlib
import subprocess
import sys
import tempfile
import time

HERE = pathlib.Path(__file__).parent
SCRIPT = HERE / "ci_packages.sh"
LIST = HERE / "ci_packages.txt"
WORKFLOWS = HERE.parent / ".github"

# A package is one file in the archives. `slow` in the state directory names the server that never answers.
APT_GET = """#!/bin/bash
echo "$*" >> "$FAKE/calls"
command= download=yes install=yes packages=()
for a; do
    case "$a" in
        --no-download) download=no ;;
        --download-only) install=no ;;
        update|install) command=$a ;;
        -*|*=*) ;;
        *) packages+=("$a") ;;
    esac
done
server=$(head -n 1 "$GOO_CI_MIRRORS")
if [ "$download" = yes ] && grep -qxF "$server" "$FAKE/slow" 2>/dev/null; then sleep 60; fi
if [ "$command" = update ]; then echo "$server" > "$GOO_CI_LISTS/ubuntu_InRelease"; exit 0; fi
[ -e "$GOO_CI_LISTS/ubuntu_InRelease" ] || { echo "E: no lists"; exit 100; }
for p in "${packages[@]}"; do
    [ "$download" = no ] || echo "$p" > "$GOO_CI_ARCHIVES/${p}_1.deb"
    [ -e "$GOO_CI_ARCHIVES/${p}_1.deb" ] || { echo "E: Unable to fetch some archives"; exit 100; }
done
[ "$install" = no ] || printf '%s\\n' "${packages[@]}" >> "$FAKE/installed"
"""
SLOW, GOOD = "http://azure.archive.ubuntu.com/ubuntu/", "http://archive.ubuntu.com/ubuntu/"

failures = []


def check(what, good, detail=""):
    print(("  ok: " if good else "  FAIL: ") + what + ("" if good else f" -- {detail}"))
    if not good:
        failures.append(what)


class Runner:
    """A computer with stubs, and the directory that the GitHub cache gives back."""

    def __init__(self, directory):
        self.root = pathlib.Path(tempfile.mkdtemp(dir=directory))
        for name in ("bin", "lists/partial", "archives/partial", "sources"):
            (self.root / name).mkdir(parents=True)
        (self.root / "lists/lock").touch()
        (self.root / "mirrors").write_text(f"{SLOW}\n{GOOD}\n")
        self.program("apt-get", APT_GET)
        self.program("sudo", '#!/bin/bash\nexec "$@"\n')
        self.cache = self.root / "cache"

    def program(self, name, text):
        path = self.root / "bin" / name
        path.write_text(text)
        path.chmod(0o755)

    def run(self, *arguments):
        environment = {
            "PATH": f"{self.root}/bin:{os.environ['PATH']}", "FAKE": str(self.root), "GOO_CI_LIMIT": "2",
            "GOO_CI_LISTS": f"{self.root}/lists", "GOO_CI_ARCHIVES": f"{self.root}/archives",
            "GOO_CI_MIRRORS": f"{self.root}/mirrors", "GOO_CI_SOURCES": f"{self.root}/sources",
        }
        return subprocess.run(["bash", str(SCRIPT), *map(str, arguments)], env=environment, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)

    def lines(self, name):
        path = self.root / name
        return path.read_text().split("\n")[:-1] if path.exists() else []


def test_install(directory):
    a = Runner(directory)
    r = a.run("install", a.cache, "bison", "gcc-14")
    check("with no cache, the packages come from the server", r.returncode == 0 and a.lines("installed") == ["bison", "gcc-14"], r.stdout)

    r = a.run("save", a.cache)
    whole = [line for line in LIST.read_text().split("\n") if line and not line.startswith("#")]
    saved = sorted(p.name for p in (a.cache / "archives").iterdir())
    check("the cache gets each package of the list", r.returncode == 0 and saved == sorted(f"{p}_1.deb" for p in whole), r.stdout)
    check("the cache gets the package lists, and no lock", [p.name for p in (a.cache / "lists").iterdir()] == ["ubuntu_InRelease"])

    b = Runner(directory)
    (b.root / "slow").write_text(f"{SLOW}\n{GOOD}\n")
    r = b.run("install", a.cache, "bison", "valgrind")
    check("with the cache, no server is necessary", r.returncode == 0 and b.lines("installed") == ["bison", "valgrind"], r.stdout)

    c = Runner(directory)
    (a.cache / "archives/bison_1.deb").unlink()
    r = c.run("install", a.cache, "bison")
    check("a cache with a gap does not stop the job", r.returncode == 0 and c.lines("installed") == ["bison"], r.stdout)


def test_slow_server(directory):
    a = Runner(directory)
    (a.root / "slow").write_text(f"{SLOW}\n")
    start = time.monotonic()
    r = a.run("install", a.cache, "bison")
    check("a slow server is left after the time limit", r.returncode == 0 and time.monotonic() - start < 20, r.stdout)
    check("the second attempt uses another server", a.lines("mirrors") == [GOOD], a.lines("mirrors"))

    b = Runner(directory)
    (b.root / "slow").write_text(f"{SLOW}\n{GOOD}\n")
    r = b.run("install", b.cache, "bison")
    check("two slow servers fail the step", r.returncode == 1 and "2 attempts" in r.stdout, f"{r.returncode} {r.stdout}")
    check("and nothing is installed", b.lines("installed") == [])


STEP = "      - uses: ./.github/actions/install-packages\n        with:\n          packages: {}\n"


def test_workflows(directory):
    def verdict(text, name="other.yml"):
        root = pathlib.Path(tempfile.mkdtemp(dir=directory))
        (root / "workflows").mkdir()
        (root / "workflows/main.yml").write_text(STEP.format("bison") + "          save-packages: 'true'\n")
        with (root / "workflows" / name).open("a") as f:
            f.write(text)
        r = subprocess.run(["bash", str(SCRIPT), "check-workflows", str(root)], text=True, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, check=False)
        return r.returncode, r.stdout

    check("the workflows of the repository", subprocess.run(["bash", str(SCRIPT), "check-workflows", str(WORKFLOWS)], check=False).returncode == 0)
    code, text = verdict(STEP.format("bison make"))
    check("packages of the list are right", code == 0, text)
    code, text = verdict(STEP.format("bison no-such-package"))
    check("a package that the cache does not get", code == 1 and "no-such-package" in text, text)
    code, text = verdict(STEP.format("no-such-package") + "          cache: 'false'\n")
    check("a job with no cache can have other packages", code == 0, text)
    code, text = verdict(STEP.format("bison") + "          save-packages: 'true'\n")
    check("a second job that saves", code == 1 and "main.yml" in text, text)
    code, text = verdict(STEP.format(">-\n            no-such-package"))
    check("packages on other lines, which nothing compares", code == 1 and ">-" in text, text)
    code, text = verdict("        run: sudo apt-get install -y bison\n")
    check("a direct apt-get", code == 1 and "apt-get" in text, text)


def main():
    with tempfile.TemporaryDirectory() as directory:
        for test in (test_install, test_slow_server, test_workflows):
            print(test.__name__)
            test(directory)
    print(f"ci_packages_test: {'FAIL' if failures else 'PASS'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
