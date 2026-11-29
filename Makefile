CACHE_DIR := .maindocache
BUILD_DIR := $(CACHE_DIR)/build
TARGET := bin/maindo
CLANGXX ?= clang++
CLI_DIR := $(BUILD_DIR)/cli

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

.PHONY: all clean run test gen_test gen_test_suite

all: $(TARGET)

$(TARGET): $(OBJECTS) $(CLI_DIR)/entry.o $(BUILD_DIR)/program_entry.o Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(OBJECTS) $(CLI_DIR)/entry.o -rdynamic -ldl $(LDLIBS)

$(CLI_DIR)/compile: tools/compile_cli.cpp $(CORE_OBJECTS) Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -std=c++23 -o "$@" $< $(CORE_OBJECTS) -rdynamic -ldl $(LDLIBS)

$(CLI_DIR)/entry.ll: src/maindo/cli.maindo $(CLI_DIR)/compile
	$(CLI_DIR)/compile "$<" > "$@.tmp"
	mv "$@.tmp" "$@"

$(CLI_DIR)/entry.o: $(CLI_DIR)/entry.ll
	$(CLANGXX) -Wno-override-module -c "$<" -o "$@"

$(BUILD_DIR)/evaluator.o: CPPFLAGS += -DMAINDO_BUILD_DIR='"$(abspath $(BUILD_DIR))"'

$(BUILD_DIR)/lowering.o: CPPFLAGS += -I"$(abspath $(BUILD_DIR))"
$(BUILD_DIR)/lowering.o: $(BUILD_DIR)/builtin_modules.inc $(BUILD_DIR)/builtin_base.inc
$(BUILD_DIR)/reader.o: CPPFLAGS += -I"$(abspath $(BUILD_DIR))"
$(BUILD_DIR)/reader.o: $(BUILD_DIR)/builtin_base.inc

STD_MODULES := src/maindo/cligen.maindo src/maindo/term.maindo
BASE_MODULES := $(filter-out $(STD_MODULES) src/maindo/cli.maindo src/maindo/base.maindo,$(wildcard src/maindo/*.maindo))

$(BUILD_DIR)/builtin_modules.inc: $(BASE_MODULES) $(STD_MODULES) src/maindo Makefile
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
	$(RM) -r -- "$(BUILD_DIR)" "$(TARGET)" $(DOCS_ARTICLES) "$(DOCS_DIR)/maindo.ebnf"

run: all
	./$(TARGET)

test: $(TEST_TARGET) $(TARGET)
	./$(TEST_TARGET)
	sh tests/ir_cli_test.sh "$(abspath $(TARGET))"

$(TEST_TARGET): $(TEST_LINK_OBJECTS) tests Makefile
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(TEST_LINK_OBJECTS) -rdynamic -ldl $(LDLIBS)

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

PANDOC ?= pandoc
DOCS_DIR := $(patsubst %/,%,$(dir $(TARGET)))
DOCS_ARTICLES := $(addprefix $(DOCS_DIR)/,tutorial.html eval.html oops.html)
DOCS_STYLE := docs/article.html docs/article.css docs/article.lua
TUTORIAL_SECTIONS := $(sort $(wildcard docs/tutorial/*.md))
TUTORIAL_SOURCE := $(CACHE_DIR)/docs/tutorial.md

.PHONY: docs docs-check

docs: $(DOCS_ARTICLES) $(DOCS_DIR)/maindo.ebnf

docs-check: docs $(TARGET)
	python3 tools/check_docs.py "$(abspath $(TARGET))" "$(TUTORIAL_SOURCE)" docs/eval.md docs/oops.md

$(TUTORIAL_SOURCE): $(TUTORIAL_SECTIONS) docs/tutorial
	@mkdir -p "$(@D)"
	cat $(TUTORIAL_SECTIONS) > "$@"

$(DOCS_DIR)/tutorial.html: $(TUTORIAL_SOURCE)
$(DOCS_DIR)/eval.html $(DOCS_DIR)/oops.html: $(DOCS_DIR)/%.html: docs/%.md
$(DOCS_ARTICLES): $(DOCS_STYLE) Makefile
	@mkdir -p "$(@D)"
	$(PANDOC) --standalone --to=html5 --toc --toc-depth=2 --section-divs \
		--template=docs/article.html --css=docs/article.css --embed-resources \
		--lua-filter=docs/article.lua -o "$@" "$(filter %.md,$^)"

$(DOCS_DIR)/maindo.ebnf: docs/maindo.ebnf
	@mkdir -p "$(@D)"
	cp "$<" "$@"
