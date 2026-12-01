CACHE_DIR := .maindocache
BUILD_DIR := $(CACHE_DIR)/build
TARGET := bin/maindo
LLVM_CONFIG ?= llvm-config
LLVM_LIBS = $(shell $(LLVM_CONFIG) --ldflags --libs orcjit native passes --system-libs)
TOOLCHAIN_LIBS = $(LLVM_LIBS) -lclang-cpp -llldELF -llldCommon
CLI_DIR := $(BUILD_DIR)/cli
COMMANDS_DIR := $(BUILD_DIR)/commands

CXXFLAGS ?= -O2 -Wall -Wextra -Wpedantic

SOURCES := $(sort $(shell find src -type f -name '*.cpp'))
OBJECTS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SOURCES))
DEPS := $(OBJECTS:.o=.d)

DOCTEST_VERSION := 2.4.12
DOCTEST_DIR := $(BUILD_DIR)/deps/doctest-$(DOCTEST_VERSION)
DOCTEST_HEADER := $(DOCTEST_DIR)/doctest/doctest.h
DOCTEST_SHA256 := 94029a7d32da24a56249658147dbd2b33ff0b9ed665295cbbaf19aafff5b0ced
TEST_TARGET := $(BUILD_DIR)/tests/maindo-tests
TEST_OBJECTS := $(patsubst tests/%.cpp,$(BUILD_DIR)/tests/%.o,$(wildcard tests/*.cpp))
CORE_OBJECTS := $(filter-out $(BUILD_DIR)/main.o,$(OBJECTS))
TEST_LINK_OBJECTS := $(TEST_OBJECTS) $(CORE_OBJECTS)

export NAME

SOURCE_HASH := $(shell cat $(sort $(wildcard src/*.cpp src/*.hpp)) | sha256sum | cut -c1-16)

.PHONY: all clean run test format gen_test gen_test_suite

all: $(TARGET) $(COMMANDS_DIR)/.ready

$(COMMANDS_DIR)/.ready: $(TARGET)
	@mkdir -p "$(@D)"
	printf 'nothing\n' | MAINDO_PREPARE_COMMANDS=1 MAINDO_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" ./$(TARGET) --emit-ir "$(@D)/warm.ll" -
	rm -f "$(@D)/warm.ll"
	touch "$@"

$(TARGET): $(OBJECTS) $(CLI_DIR)/entry.o $(BUILD_DIR)/program_entry.o Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(OBJECTS) $(CLI_DIR)/entry.o -rdynamic -ldl $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/compile: tools/compile_cli.cpp $(CORE_OBJECTS) Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -std=c++23 -o "$@" $< $(CORE_OBJECTS) -rdynamic -ldl $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/entry.o: src/maindo/cli.maindo $(CLI_DIR)/compile
	MAINDO_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" $(CLI_DIR)/compile "$<" "$@.tmp"
	mv "$@.tmp" "$@"

$(BUILD_DIR)/native_build.o: CPPFLAGS += -I"$(shell $(LLVM_CONFIG) --includedir)"
$(BUILD_DIR)/native_build.o: CPPFLAGS += -DMAINDO_CLANG_DRIVER='"$(shell $(LLVM_CONFIG) --bindir)/clang++"'

$(BUILD_DIR)/native_jit.o: CPPFLAGS += -I"$(shell $(LLVM_CONFIG) --includedir)"

$(BUILD_DIR)/native_build.o: CPPFLAGS += -DMAINDO_LLVM_LIBRARY='"$(shell $(LLVM_CONFIG) --link-shared --libfiles orcjit native)"'
$(BUILD_DIR)/native_build.o: CPPFLAGS += -DMAINDO_BUILD_DIR='"$(abspath $(BUILD_DIR))"'

$(BUILD_DIR)/evaluator.o: CPPFLAGS += -DMAINDO_COMMAND_DIR='"$(abspath $(COMMANDS_DIR))"'
$(BUILD_DIR)/lowering.o: CPPFLAGS += -DMAINDO_JIT_OBJECT_ABI='"$(shell $(LLVM_CONFIG) --version)-$(shell $(LLVM_CONFIG) --host-target)"'
$(BUILD_DIR)/lowering.o: CPPFLAGS += -DMAINDO_SOURCE_HASH='"$(SOURCE_HASH)"'
$(BUILD_DIR)/lowering.o: $(sort $(wildcard src/*.cpp src/*.hpp))
$(BUILD_DIR)/libraries.o: CPPFLAGS += -I"$(abspath $(BUILD_DIR))"
$(BUILD_DIR)/libraries.o: $(BUILD_DIR)/builtin_modules.inc $(BUILD_DIR)/builtin_base.inc
$(BUILD_DIR)/reader.o: CPPFLAGS += -I"$(abspath $(BUILD_DIR))"
$(BUILD_DIR)/reader.o: $(BUILD_DIR)/builtin_base.inc

STD_MODULES := src/maindo/cligen.maindo src/maindo/term.maindo
BASE_MODULES := $(filter-out $(STD_MODULES) src/maindo/cli.maindo src/maindo/base.maindo,$(wildcard src/maindo/*.maindo))
LAYOUT_MODULES := $(wildcard src/maindo/layout/*.maindo)
UI_MODULES := $(wildcard src/maindo/ui/*.maindo)
REPL_MODULES := $(wildcard src/maindo/repl/*.maindo)

$(BUILD_DIR)/builtin_modules.inc: $(BASE_MODULES) $(STD_MODULES) $(LAYOUT_MODULES) $(UI_MODULES) $(REPL_MODULES) src/maindo src/maindo/layout src/maindo/ui src/maindo/repl Makefile
$(BUILD_DIR)/builtin_base.inc: src/maindo/base.maindo Makefile

$(BUILD_DIR)/builtin_modules.inc $(BUILD_DIR)/builtin_base.inc:
	@mkdir -p "$(@D)"
	@set -e; for file in $(filter %.maindo,$^); do \
	  case ' $(STD_MODULES) ' in *" $$file "*) library=std;; *) library=maindo;; esac; \
	  printf 'add_builtin("%s", "%s", {' "$$library" "$$file"; \
	  od -An -v -tu1 "$$file" | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i; print "" }'; \
	  printf '});\n'; \
	done > "$@"

$(BUILD_DIR)/program_entry.o: tools/program_entry.cpp src/diagnostics.hpp Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -c "$<" -o "$@"

$(BUILD_DIR)/%.o: src/%.cpp Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -MMD -MP -c "$<" -o "$@"

clean:
	$(RM) -r -- "$(BUILD_DIR)" "$(TARGET)" "$(DOCS_DIR)"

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

test: $(TEST_TARGET) $(TARGET) $(COMMANDS_DIR)/.ready
	./$(TEST_TARGET)
	sh tests/ir_cli_test.sh "$(abspath $(TARGET))"
	python3 tests/repl_reload_test.py "$(abspath $(TARGET))"
	./$(TARGET) -r tests/layout.maindo
	./$(TARGET) -r tests/ui.maindo

$(TEST_TARGET): $(TEST_LINK_OBJECTS) tests Makefile
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(TEST_LINK_OBJECTS) -rdynamic -ldl $(TOOLCHAIN_LIBS) $(LDLIBS)

$(BUILD_DIR)/tests/%.o: tests/%.cpp Makefile | $(DOCTEST_HEADER)
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -Isrc -I"$(DOCTEST_DIR)" -MMD -MP -c "$<" -o "$@"

$(DOCTEST_HEADER):
	@mkdir -p "$(@D)"
	@set -eu; tmp=$$(mktemp "$@.XXXXXX"); \
	trap 'rm -f "$$tmp"' EXIT; \
	curl --fail --silent --show-error --location --retry 2 \
	  "https://raw.githubusercontent.com/doctest/doctest/v$(DOCTEST_VERSION)/doctest/doctest.h" -o "$$tmp"; \
	printf '%s  %s\n' "$(DOCTEST_SHA256)" "$$tmp" | sha256sum --check --status; \
	mv "$$tmp" "$@"

gen_test:
	sh tests/generate.sh test "$${NAME:-example}"

gen_test_suite:
	sh tests/generate.sh suite "$${NAME:-example}"

-include $(DEPS) $(TEST_OBJECTS:.o=.d)

DOCS_DIR := $(dir $(TARGET))docs
DOCS_PAGE := $(DOCS_DIR)/index.html
DOCS_APP := $(sort $(wildcard docs/app/*.maindo docs/app/*.js))

.PHONY: docs docs-check

docs: $(DOCS_PAGE)

docs-check: docs
	python3 tools/check_docs.py "$(abspath $(TARGET))" "$(DOCS_PAGE)"

$(DOCS_PAGE): $(TARGET) $(DOCS_APP) Makefile
	@mkdir -p "$(@D)"
	@set -eu; tmp=$$(mktemp "$@.XXXXXX"); \
	trap 'rm -f "$$tmp"' EXIT; \
	./$(TARGET) --run --no-eval docs/app/main.maindo > "$$tmp"; \
	chmod 644 "$$tmp"; \
	mv "$$tmp" "$@"
