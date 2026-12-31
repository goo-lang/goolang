#!/usr/bin/env python3
"""Unit test of cache_prune.py: it names only old disk caches of main, and an empty list is an error."""
import json
import os
import subprocess
import sys
import unittest

TOOL = os.path.join(os.path.dirname(os.path.realpath(__file__)), "cache_prune.py")
PINS = "setup-bazel-1-" + "a" * 64 + "-linux-x64-"
MAIN = "refs/heads/main"


def cache(number, key, day, ref=MAIN):
    return {"id": number, "ref": ref, "key": key, "created_at": f"2026-12-{day:02}T00:00:00Z",
            "size_in_bytes": 1048576}


def disk(number, day, prefix=PINS, ref=MAIN, name="bazel"):
    return cache(number, f"{prefix}disk-{name}-{number:064x}", day, ref)


def prune(caches, *options):
    text = "".join(json.dumps(c) + "\n" for c in caches)
    return subprocess.run([sys.executable, "-I", TOOL, "--name", "bazel", *options], input=text,
                          capture_output=True, text=True, check=False)


class CachePrune(unittest.TestCase):
    def ids(self, caches, *options):
        done = prune(caches, *options)
        self.assertEqual(done.returncode, 0, done.stderr)
        return sorted(int(line.split("\t")[0]) for line in done.stdout.splitlines())

    def test_keeps_the_newest_and_not_the_first_of_the_list(self):
        self.assertEqual(self.ids([disk(1, 5), disk(2, 9), disk(3, 1), disk(4, 7)], "--keep", "2"), [1, 3])

    def test_nothing_to_remove_is_not_an_error(self):
        self.assertEqual(self.ids([disk(1, 5), disk(2, 9)], "--keep", "2"), [])

    def test_leaves_each_other_kind_of_cache(self):
        others = [cache(10, PINS + "repository-" + "b" * 64, 1), cache(11, PINS + "bazelisk-" + "b" * 64, 1),
                  cache(12, "codeql-trap-1-2.27.7-cpp-" + "c" * 40, 1),
                  cache(13, "packages-ubuntu24-20261129.29.1-" + "d" * 64, 1), disk(14, 1, name="bazel-other"),
                  disk(15, 1, name="tests")]
        self.assertEqual(self.ids([*others, disk(1, 8), disk(2, 9)], "--keep", "1"), [1])

    def test_leaves_the_caches_of_a_pull_request(self):
        self.assertEqual(self.ids([disk(1, 1, ref="refs/pull/7/merge"), disk(2, 8), disk(3, 9)], "--keep", "1"), [2])

    def test_keeps_the_newest_of_each_set_of_pins(self):
        old_pins = PINS.replace("a" * 64, "e" * 64)
        caches = [disk(1, 1, old_pins), disk(2, 2, old_pins), disk(3, 8), disk(4, 9)]
        self.assertEqual(self.ids(caches, "--keep", "1"), [1, 3])

    def test_a_cache_on_two_pages_counts_one_time(self):
        self.assertEqual(self.ids([disk(1, 9), disk(1, 9), disk(2, 5)], "--keep", "2"), [])

    def test_no_disk_cache_at_all_is_an_error(self):
        done = prune([cache(10, PINS + "repository-" + "b" * 64, 1)], "--keep", "2")
        self.assertEqual((done.returncode, done.stdout), (1, ""))
        self.assertIn("no disk cache with the name 'bazel'", done.stderr)

    def test_a_missing_field_is_an_error(self):
        broken = disk(1, 5)
        del broken["created_at"]
        done = prune([broken, disk(2, 9)], "--keep", "1")
        self.assertEqual((done.returncode, done.stdout), (1, ""))
        self.assertIn("created_at", done.stderr)

    def test_keep_zero_is_refused(self):
        done = prune([disk(1, 5)], "--keep", "0")
        self.assertEqual((done.returncode, done.stdout), (2, ""))
        self.assertIn("at least 1", done.stderr)


if __name__ == "__main__":
    unittest.main()
