# This file holds the special build settings of the runtime library, vendored NNG included.

# M2-B1: vendored NNG (far transport). Pinned tarball, static lib, merged
# into libgoo_runtime.a below so bin/goo-linked executables need no new
# link flags. cmake is a build dependency of this rule only.
NNG_VERSION := 1.12.0
NNG_TARBALL := third_party/nng-$(NNG_VERSION).tar.gz
NNG_SHA256  := 50b7264bd8f0901f7ebdf3ec7c48f4e23dd689bbe7b2917d9d8fad58ffd09e5c
NNG_BUILD   := build/nng
NNG_LIB     := $(NNG_BUILD)/lib/libnng.a

# Makefile itself is a prerequisite: the CMAKE_C_ARCHIVE_CREATE/APPEND/
# FINISH determinism flags below live in this recipe. Without listing it,
# editing those flags alone leaves a stale libnng.a on disk and a rebuild
# reuses it instead of picking up the corrected flags — the same reasoning
# as the $(RUNTIME_LIB) recipe's own Makefile prerequisite, below.
$(NNG_LIB): $(NNG_TARBALL) Makefile $(MK_PARTS)
	@echo "$(NNG_SHA256)  $(NNG_TARBALL)" | sha256sum -c - >/dev/null || { echo "NNG tarball sha256 MISMATCH — expected $(NNG_SHA256)"; sha256sum $(NNG_TARBALL); exit 1; }
	rm -rf build/nng-src $(NNG_BUILD)
	mkdir -p build/nng-src
	tar -xzf $(NNG_TARBALL) -C build/nng-src --strip-components=1
	# CMAKE_C_ARCHIVE_CREATE/APPEND/FINISH: zero member mtime/uid/gid in
	# libnng.a itself. Our own $(RUNTIME_LIB) recipe below pulls this archive
	# in with `addlib`, which copies each member's header VERBATIM from the
	# source archive rather than regenerating it — so `ar -D` on our own
	# invocation does not zero a member that arrived this way. Only
	# deterministic at the source stops the real timestamp from leaking
	# through addlib. All three rules are required, not just CREATE/FINISH:
	# CMake splits a long object list into one CREATE batch plus one or more
	# APPEND batches, and the default APPEND rule (`<CMAKE_AR> q ...`) carries
	# no `-D`. NNG happens to fit in a single CREATE call today, so leaving
	# APPEND at its default would close this hole by accident, not by design
	# — the next object NNG adds could split the batch and reopen it.
	cmake -S build/nng-src -B $(NNG_BUILD)/cm -DCMAKE_BUILD_TYPE=Release \
	  -DBUILD_SHARED_LIBS=OFF -DNNG_TESTS=OFF -DNNG_TOOLS=OFF -DNNG_ENABLE_NNGCAT=OFF \
	  -DCMAKE_INSTALL_PREFIX=$(abspath $(NNG_BUILD)) -DCMAKE_INSTALL_LIBDIR=lib \
	  -DCMAKE_C_ARCHIVE_CREATE='<CMAKE_AR> Dqc <TARGET> <LINK_FLAGS> <OBJECTS>' \
	  -DCMAKE_C_ARCHIVE_APPEND='<CMAKE_AR> Dq <TARGET> <LINK_FLAGS> <OBJECTS>' \
	  -DCMAKE_C_ARCHIVE_FINISH='<CMAKE_RANLIB> -D <TARGET>' >/dev/null
	cmake --build $(NNG_BUILD)/cm -j$(shell nproc) >/dev/null
	cmake --install $(NNG_BUILD)/cm >/dev/null

# RUNTIME_COPTS of tools/san/goo_san.bzl gives the same flags to the Bazel build, and
# flag-parity-probe compares the two. `make debug` keeps its -O0.
ifneq ($(GOO_DEBUG_BUILD),1)
$(BUILDDIR)/runtime/%.o $(BUILDDIR)/sim/%.o: CFLAGS += -O2 -fno-strict-aliasing
endif
$(BUILDDIR)/runtime/far_transport.o: CFLAGS += -I$(NNG_BUILD)/include
$(BUILDDIR)/runtime/far_transport.o: $(NNG_LIB)
