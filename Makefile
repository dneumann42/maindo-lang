# owl build paths and common targets. The rules for compilation,
# installation, documentation, and tests are in mk/.

PREFIX ?= /usr/local
DESTDIR ?=

CACHE_DIR := .owlcache
BUILD_DIR := $(CACHE_DIR)/build
GENERATED_DIR := bin/generated
TARGET := bin/owl
CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic
# Standalone programs link these objects as a position-independent executable,
# whatever the host compiler's default.
BUILD_CXXFLAGS := -std=c++23 -fPIE

# Objects and generated files are rebuilt when the build files change.
BUILD_FILES := Makefile $(wildcard mk/*.mk)

export NAME

.DEFAULT_GOAL := all
.PHONY: all run clean format

include mk/llvm.mk
include mk/compiler.mk
include mk/install.mk
include mk/test.mk
include mk/bench.mk
include mk/docs.mk

all: $(TARGET) $(COMMANDS_DIR)/.ready

clean:
	$(RM) -r -- "$(BUILD_DIR)" "$(GENERATED_DIR)" "$(TARGET)" "$(DOCS_DIR)"

run: all
	./$(TARGET)

# Raw parser and formatter inputs use .owl.in so this pass leaves them intact.
format: $(TARGET)
	find . \( -name .git -o -path ./$(CACHE_DIR) -o -path ./$(GENERATED_DIR) \) -prune \
	  -o -type f -name '*.owl' -exec sh -eu -c '\
	  formatter=$$1; shift; \
	  for file do \
	    tmp=$$(mktemp "$$file.XXXXXX"); \
	    trap '\''rm -f -- "$$tmp"'\'' EXIT; \
	    "$$formatter" --format "$$file" > "$$tmp"; \
	    if cmp -s "$$file" "$$tmp"; then \
	      rm -f -- "$$tmp"; \
	    else \
	      chmod --reference="$$file" "$$tmp"; \
	      mv -- "$$tmp" "$$file"; \
	    fi; \
	    trap - EXIT; \
	  done' sh ./$(TARGET) {} +

-include $(DEPS) $(TEST_OBJECTS:.o=.d)
