# Maindo build paths and common targets. The rules for compilation,
# installation, documentation, and tests are in mk/.

PREFIX ?= /usr/local
DESTDIR ?=

CACHE_DIR := .maindocache
BUILD_DIR := $(CACHE_DIR)/build
GENERATED_DIR := bin/generated
TARGET := bin/maindo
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

format: $(TARGET)
	find . \( -path ./.git -o -path ./$(CACHE_DIR) \) -prune -o -type f -name '*.maindo' \
	  -exec sh -eu -c 'for file do \
	    tmp=$$(mktemp "$$file.XXXXXX"); \
	    trap '\''rm -f -- "$$tmp"'\'' EXIT; \
	    ./$(TARGET) --format "$$file" > "$$tmp"; \
	    if ! cmp -s "$$file" "$$tmp"; then \
	      chmod --reference="$$file" "$$tmp"; \
	      mv -- "$$tmp" "$$file"; \
	    fi; \
	    rm -f -- "$$tmp"; \
	    trap - EXIT; \
	  done' sh {} +

-include $(DEPS) $(TEST_OBJECTS:.o=.d)
