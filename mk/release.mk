# This file holds the packages that a user installs.

# Install the SAME layout a released tarball carries -- <prefix>/bin/goo plus
# <prefix>/lib/{goostd,libgoo_runtime.a} -- so the installed compiler resolves
# through goo_gooroot_dir() tier 2 with no environment variable.
#
# This target used to be `cp $(COMPILER) /usr/local/bin/` and nothing else. It
# copied neither goostd/ nor the runtime archive, so /usr/local/lib/goostd never
# existed, both lookups fell through to their cwd fallbacks, and the installed
# compiler worked ONLY when invoked from the repository root. ADR 0006 records
# that as defect 1. It shares scripts/package_toolchain.sh with `dist`, so an
# installed tree and a released tarball cannot drift apart.
PREFIX ?= /usr/local
.PHONY: install
install: $(COMPILER) $(RUNTIME_LIB)
	@bash scripts/package_toolchain.sh --stage "$(PREFIX)"

# Build a distributable toolchain tarball into build/dist/.
.PHONY: dist
dist: $(COMPILER) $(RUNTIME_LIB)
	@bash scripts/package_toolchain.sh $(BUILDDIR)/dist

# Reproducible-build image. Digest-pinned in the Containerfile.
podman-image:
	podman build -t goolang-build:local -f Containerfile .
.PHONY: podman-image
