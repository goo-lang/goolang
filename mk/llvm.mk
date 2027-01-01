# This file holds the LLVM that a Make build uses.

# ---------------------------------------------------------------------------
# LLVM: THE SAME RELEASE AS THE SHIPPED bin/goo (plan step 12a).
#
# The default LLVM_CONFIG is the llvm-config of the LLVM download that Bazel
# uses (MODULE.bazel, llvm_version), reached through the link
# $(HERMETIC_LLVM_CONFIG). Every Make rule that compiles against LLVM uses it:
# `make lexer-legacy`, `make debug`, the coverage build and the unit tests.
# So tools/compiler_differential.sh compares two builds of ONE LLVM, and a
# Make unit test links the LLVM that ships.
#
# The links are made by tools/hermetic_llvm_config.sh, which asks Bazel where
# the download is (and fetches it on the first run: the 2 GB archive). This
# file runs it only when the link is missing, dangling, or reports a version
# that is not MODULE.bazel's llvm_version, and never for `make clean`. No
# bazel, or a failed fetch: the LLVM-not-found warning below.
#
# A different LLVM, for a comparison run only: `make LLVM_CONFIG=llvm-config ...`.
# A command-line LLVM_CONFIG disables the link logic entirely.
#
# The downloaded LLVM has STATIC libraries only (`llvm-config --shared-mode`
# prints "static"), and `--libs core` then names 7 archives, which do not
# link. The static branch below names the archives of LLVM_COMPONENTS, the
# list that third_party/llvm/llvm.bzl also reads, so both builds link the
# same 67 archives. LLVM_STATIC_SYSLIBS matches _SYSTEM_LIBS in llvm.bzl;
# the reason for each library is there.
# ---------------------------------------------------------------------------
# build/hermetic/clang is the compiler of the shipped build, for a Make build
# that must match it in the compiler as well: `make CC=build/hermetic/clang
# BUILDDIR=build/diffclang lexer-legacy`, in a directory with no gcc objects
# (tools/compiler_differential.sh).
HERMETIC_LLVM_DIR := $(MAKEFILE_DIR)build/hermetic
HERMETIC_LLVM_CONFIG := $(HERMETIC_LLVM_DIR)/llvm-config
HERMETIC_LLVM_VERSION := $(shell sed -n 's/^ *llvm_version = "\([^"]*\)",$$/\1/p' '$(MAKEFILE_DIR)MODULE.bazel' 2>/dev/null)
LLVM_COMPONENTS := $(shell sed -e 's/\#.*//' '$(MAKEFILE_DIR)third_party/llvm/components.txt' 2>/dev/null)
LLVM_STATIC_SYSLIBS = -lstdc++ -lrt -ldl -lm -lz -lzstd -lpthread

ifeq ($(origin LLVM_CONFIG),undefined)
LLVM_CONFIG := $(HERMETIC_LLVM_CONFIG)
ifneq ($(filter-out clean coverage-clean,$(or $(MAKECMDGOALS),all)),)
ifneq ($(shell '$(HERMETIC_LLVM_CONFIG)' --version 2>/dev/null),$(HERMETIC_LLVM_VERSION))
HERMETIC_LLVM_REFRESH := $(shell '$(MAKEFILE_DIR)tools/hermetic_llvm_config.sh' --link-dir '$(HERMETIC_LLVM_DIR)' 2>&1 >/dev/null)
$(if $(HERMETIC_LLVM_REFRESH),$(info $(HERMETIC_LLVM_REFRESH)))
endif
endif
endif

ifeq ($(shell test -x '$(LLVM_CONFIG)' && echo "exists"), exists)
    LLVM_CFLAGS = $(shell $(LLVM_CONFIG) --cflags) -DLLVM_AVAILABLE=1
    ifeq ($(shell $(LLVM_CONFIG) --shared-mode 2>/dev/null),static)
        LLVM_LDFLAGS = $(shell $(LLVM_CONFIG) --ldflags) $(shell $(LLVM_CONFIG) --link-static --libs $(LLVM_COMPONENTS)) $(LLVM_STATIC_SYSLIBS)
    else
        LLVM_LDFLAGS = $(shell $(LLVM_CONFIG) --ldflags --libs core)
        # Add WebAssembly target libraries if available
        LLVM_LDFLAGS += $(shell $(LLVM_CONFIG) --libs webassembly 2>/dev/null || echo "")
    endif
    $(info Using LLVM config: $(LLVM_CONFIG))
    $(info LLVM version: $(shell $(LLVM_CONFIG) --version))
else
    LLVM_CFLAGS = -DLLVM_AVAILABLE=0
    LLVM_LDFLAGS = 
    $(warning LLVM not found at $(LLVM_CONFIG) - building without LLVM support. The default is the Bazel LLVM download: run tools/hermetic_llvm_config.sh, or pass LLVM_CONFIG=<path>)
endif
