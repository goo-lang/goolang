#!/usr/bin/env python3
"""Name the old disk caches of Bazel that a push to main can remove from GitHub.

  gh api --paginate repos/OWNER/REPO/actions/caches --jq '.actions_caches[]' |
      cache_prune.py --name NAME --keep N

Each line of the output is ID<TAB>KEY of one cache to remove. The tool removes nothing itself.

Each merge changes the key of the disk cache, so main.yml saves a new one each time. A job
restores only the newest one. The others stay until nobody reads them for 7 days, or until all
caches together have 10 GB and GitHub removes the one that was not read for the longest time.

Only a disk cache with this name that main saved is in the output. The repository cache and the
bazelisk cache have one entry for each set of pins, and `bazel tests` fails without the first.
The newest N stay for each set of pins, because a pull request can still have the old pins.
"""
import argparse
import json
import re
import sys

MAIN = "refs/heads/main"


class PruneError(Exception):
    """The list of caches is not what this tool expects."""


def at_least_one(text):
    number = int(text)
    if number < 1:
        raise argparse.ArgumentTypeError("must be at least 1")
    return number


def old_disk_caches(lines, name, keep):
    # setup-bazel: setup-bazel-<cache-version>-<system>-<processor>-disk-<name>-<hash of the sources>
    disk_key = re.compile(rf"(setup-bazel-.+-disk-{re.escape(name)})-[0-9a-f]{{64}}")
    groups = {}
    for number, line in enumerate(lines, 1):
        try:
            cache = json.loads(line)
            key, ref, entry = cache["key"], cache["ref"], (cache["created_at"], cache["id"])
        except (ValueError, KeyError, TypeError) as e:
            raise PruneError(f"line {number} is not a cache of the GitHub API: {e!r}") from e
        match = disk_key.fullmatch(key)
        if match and ref == MAIN:
            # A cache that is on two pages of the API has one entry here.
            groups.setdefault(match.group(1), {})[entry] = key
    if not groups:
        raise PruneError(f"no disk cache with the name '{name}' on {MAIN}: did the name or the form of the key change?")
    return [(cache_id, caches[created, cache_id]) for caches in groups.values()
            for created, cache_id in sorted(caches, reverse=True)[keep:]]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--name", required=True, help="the disk-cache name of setup-bazel")
    parser.add_argument("--keep", required=True, type=at_least_one, help="how many stay for each set of pins")
    args = parser.parse_args()
    try:
        old = old_disk_caches(sys.stdin, args.name, args.keep)
    except PruneError as e:
        print(f"cache_prune: {e}", file=sys.stderr)
        return 1
    for cache_id, key in old:
        print(f"{cache_id}\t{key}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
