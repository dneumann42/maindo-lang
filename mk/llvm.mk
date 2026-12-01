# LLVM, Clang and LLD are a pinned dependency. The first build downloads the
# official release into the cache and links its static libraries, so the
# build is the same on every Linux system. LLVM_CONFIG can name another
# LLVM $(LLVM_VERSION) installation that has static libraries.

LLVM_VERSION := 23.1.6
LLVM_ARCH := $(if $(filter aarch64 arm64,$(shell uname -m)),ARM64,X64)
LLVM_SHA256_X64 := 59e14234f145927f982b50627e8bafaf2fca50151b7d973d6a0b40796ddcfe9a
LLVM_SHA256_ARM64 := be9ce7840a8f5273cb22305cc6227f737f05735d84df889dad0e123660902698
LLVM_PACKAGE := LLVM-$(LLVM_VERSION)-Linux-$(LLVM_ARCH)
LLVM_DIR := $(CACHE_DIR)/deps/$(LLVM_PACKAGE)
LLVM_BUNDLED := $(LLVM_DIR)/bin/llvm-config
LLVM_CONFIG ?= $(LLVM_BUNDLED)
LLVM_DEPENDENCY := $(filter $(LLVM_BUNDLED),$(LLVM_CONFIG))
# The release names a distribution's static zstd and libxml2. Maindo needs
# neither libxml2 nor development packages, only the runtime libraries.
LLVM_SYSTEM_LIBS := -l:libzstd.so.1 -l:libz.so.1 -lrt -ldl -lm -lpthread
# The compiler drives Clang and LLD in-process, and LLD's LTO initializes every
# target. A static link takes only the objects these libraries need, so the
# group names every Clang and LLVM library and leaves the choice to the linker.
CLANG_LIBS = $(wildcard $(shell $(LLVM_CONFIG) --libdir)/libclang[A-Z]*.a)
LLVM_LIBS = $(shell $(LLVM_CONFIG) --link-static --ldflags --libs all) $(LLVM_SYSTEM_LIBS)
TOOLCHAIN_LIBS = -rdynamic -Wl,--start-group $(CLANG_LIBS) -llldELF -llldCommon \
  $(LLVM_LIBS) -Wl,--end-group
# A program that evaluates code links the LLVM libraries its JIT needs.
PROGRAM_LLVM_LIBRARIES = $(shell $(LLVM_CONFIG) --link-static --libfiles orcjit native)

$(LLVM_BUNDLED):
	@mkdir -p "$(CACHE_DIR)/deps"
	@case "$$(uname -s)" in Linux) ;; *) echo "The LLVM dependency is available for Linux only; set LLVM_CONFIG" >&2; exit 1;; esac
	@set -eu; archive="$(LLVM_DIR).tar.zst.part"; staging="$(LLVM_DIR).part"; \
	trap 'rm -rf "$$archive" "$$staging"' EXIT; \
	echo "Downloading $(LLVM_PACKAGE) (about 1.2 GB, once)"; \
	curl --fail --location --retry 2 --progress-bar \
	  "https://github.com/llvm/llvm-project/releases/download/llvmorg-$(LLVM_VERSION)/$(LLVM_PACKAGE).tar.zst" \
	  -o "$$archive"; \
	printf '%s  %s\n' "$(LLVM_SHA256_$(LLVM_ARCH))" "$$archive" | sha256sum --check --status; \
	rm -rf "$$staging" "$(LLVM_DIR)"; mkdir -p "$$staging"; \
	zstd --decompress --stdout --long=31 "$$archive" | \
	  tar -x -C "$$staging" --strip-components=1 --wildcards \
	    '*/bin/llvm-config' '*/include/*' '*/lib/*.a'; \
	mv "$$staging" "$(LLVM_DIR)"; \
	touch "$@"
