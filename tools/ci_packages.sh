#!/usr/bin/env bash
# ci_packages.sh: the Ubuntu packages of a CI job, from the GitHub cache or from the Ubuntu server.
#
#   ci_packages.sh install DIR PACKAGE...   installs the packages. DIR is the restored cache, or it is absent.
#   ci_packages.sh save DIR                 fills DIR with all packages of ci_packages.txt, after `install`.
#   ci_packages.sh check-workflows [DIR]    compares the workflows in DIR (.github) with ci_packages.txt.
#
# The cache holds the .deb files AND the package lists of apt, so a job with the cache needs no server.
# On 2026-12-30 one server sent 23 MB in 19 minutes, and a job used its full hour before it compiled
# anything (#803). So each attempt has a time limit, and the second one leaves out the server of Azure.
set -euo pipefail

SELF=ci_packages
LIST="$(dirname "$0")/ci_packages.txt"
# The seconds for the lists, and again for the packages, in one attempt.
LIMIT="${GOO_CI_LIMIT:-300}"
LISTS="${GOO_CI_LISTS:-/var/lib/apt/lists}"
ARCHIVES="${GOO_CI_ARCHIVES:-/var/cache/apt/archives}"
MIRRORS="${GOO_CI_MIRRORS:-/etc/apt/apt-mirrors.txt}"
SOURCES="${GOO_CI_SOURCES:-/etc/apt/sources.list.d}"

die() { echo "::error::$SELF: $*"; exit 1; }

all_packages() { grep -vE '^(#|$)' "$LIST"; }

# apt keeps a file that it downloaded in part, so a second attempt goes on from there.
download() { sudo timeout --kill-after=10 "$LIMIT" apt-get install -y --no-install-recommends --download-only "$@"; }

# No time limit here: a stop in the middle can leave a package half installed.
install_downloaded() {
	sudo apt-get install -y --no-install-recommends --no-download -o APT::Keep-Downloaded-Packages=true "$@"
}

from_cache() {
	[ -d "$1/archives" ] && [ -d "$1/lists" ] || { echo "$SELF: there is no cache"; return 1; }
	sudo cp -t "$LISTS" "$1"/lists/* && sudo cp -t "$ARCHIVES" "$1"/archives/* && install_downloaded "${@:2}"
}

from_server() {
	sudo timeout --kill-after=10 "$LIMIT" apt-get update && download "$@" && install_downloaded "$@"
}

install_packages() {
	[ $# -ge 2 ] || die "install needs a directory and a package"
	# A repository of Microsoft in the runner image fails often, and no job needs it.
	{ sudo grep -l -r 'packages.microsoft.com' "$SOURCES" || true; } | xargs -r sudo rm -f -v
	if from_cache "$@"; then
		echo "$SELF: installed from the cache"
		return
	fi
	if from_server "${@:2}"; then return; fi
	echo "::warning::$SELF: attempt 1 failed or took more than $LIMIT seconds"
	[ ! -e "$MIRRORS" ] || sudo sed -i '/azure/d' "$MIRRORS"
	from_server "${@:2}" || die "2 attempts did not install: ${*:2}"
}

save_packages() {
	[ $# = 1 ] || die "save needs a directory"
	local packages
	mapfile -t packages < <(all_packages)
	download "${packages[@]}"
	mkdir -p "$1/lists" "$1/archives"
	sudo find "$LISTS" -maxdepth 1 -type f ! -name lock -exec cp -t "$1/lists" {} +
	sudo find "$ARCHIVES" -maxdepth 1 -name '*.deb' -exec cp -t "$1/archives" {} +
	sudo chown -R "$(id -u):$(id -g)" "$1"
	echo "$SELF: $(find "$1/archives" -name '*.deb' | wc -l) files, $(du -sm "$1" | cut -f1) MB"
}

check_workflows() {
	local dir="${1:-.github}" bad=0
	ls "$dir"/workflows/*.yml >/dev/null || die "no workflow in $dir"
	# llvm-repack.yml is manual and its container has no cache.
	if grep -nE '^[^#]*apt-get (install|update)' "$dir"/workflows/*.yml | grep -v '/llvm-repack\.yml:'; then
		echo "$SELF: use ./.github/actions/install-packages, not apt-get"
		bad=1
	fi
	local file cache save packages package steps=0
	# One line for each step: FILE CACHE SAVE PACKAGE...
	while read -r file cache save packages; do
		steps=$((steps + 1))
		if [ "$save" != false ] && [ "$(basename "$file")" != main.yml ]; then
			echo "$SELF: $file: only main.yml can save the cache"
			bad=1
		fi
		[ -n "$packages" ] || { echo "$SELF: $file: a step with no packages"; bad=1; }
		[ "$cache" = true ] || continue
		for package in $packages; do
			all_packages | grep -xF -- "$package" >/dev/null || { echo "$SELF: $file: $package is not in ci_packages.txt"; bad=1; }
		done
	done < <(awk '
		function put() { if (on) print file, cache, save, packages; on = 0 }
		{ line = $0; sub(/^[ \t]*/, "", line); sub(/[ \t]+#.*$/, "", line) }
		line ~ /^#/ { next }
		FNR == 1 || line ~ /^- / || line == "" { put() }
		line ~ /^(- )?uses: *\.\/\.github\/actions\/install-packages *$/ { on = 1; file = FILENAME; cache = "true"; save = "false"; packages = ""; next }
		!on { next }
		{ key = line; sub(/:.*/, "", key); sub(/^[a-z-]+: */, "", line); gsub(/\047|"/, "", line) }
		key == "packages" { packages = line }
		key == "cache" { cache = line }
		key == "save-packages" { save = line }
		END { put() }
	' "$dir"/workflows/*.yml)
	[ "$steps" -gt 0 ] || { echo "$SELF: no workflow uses install-packages (zero is not a pass)"; bad=1; }
	[ "$bad" = 0 ] && echo "$SELF: $steps install steps agree with ci_packages.txt"
	return "$bad"
}

case "${1:-}" in
	install) install_packages "${@:2}" ;;
	save) save_packages "${@:2}" ;;
	check-workflows) check_workflows "${@:2}" ;;
	*) die "unknown command '${1:-}'" ;;
esac
