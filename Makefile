CACHE_DIR := .maindocache
BUILD_DIR := $(CACHE_DIR)/build
TARGET := bin/maindo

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
TEST_LINK_OBJECTS := $(TEST_OBJECTS) $(filter-out $(BUILD_DIR)/main.o,$(OBJECTS))

export NAME

.PHONY: all clean run test gen_test gen_test_suite

all: $(TARGET)

$(TARGET): $(OBJECTS) $(BUILD_DIR)/program_entry.o Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(OBJECTS) -rdynamic -ldl $(LDLIBS)

$(BUILD_DIR)/evaluator.o: CPPFLAGS += -DMAINDO_BUILD_DIR='"$(abspath $(BUILD_DIR))"'

$(BUILD_DIR)/lowering.o: CPPFLAGS += -I"$(abspath $(BUILD_DIR))"
$(BUILD_DIR)/lowering.o: $(BUILD_DIR)/base.inc

$(BUILD_DIR)/base.inc: src/base.maindo Makefile
	@mkdir -p "$(@D)"
	@od -An -v -tu1 "$<" | awk '{ for (i = 1; i <= NF; i++) printf "%s,", $$i; print "" }' > "$@"

$(BUILD_DIR)/program_entry.o: tools/program_entry.cpp src/diagnostics.hpp Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -c "$<" -o "$@"

$(BUILD_DIR)/%.o: src/%.cpp Makefile
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++23 -MMD -MP -c "$<" -o "$@"

clean:
	$(RM) -r -- "$(BUILD_DIR)" "$(TARGET)"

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
DOCS_DIR := $(CACHE_DIR)/docs
DOCS_ARTICLES := $(addprefix $(DOCS_DIR)/,tutorial.html eval.html)
DOCS_STYLE := docs/article.html docs/article.css docs/article.lua

.PHONY: docs docs-check

docs: $(DOCS_ARTICLES) $(DOCS_DIR)/maindo.ebnf

docs-check: docs $(TARGET)
	python3 tools/check_docs.py "$(abspath $(TARGET))" docs/tutorial.md docs/eval.md

$(DOCS_DIR)/%.html: docs/%.md $(DOCS_STYLE) Makefile
	@mkdir -p "$(@D)"
	$(PANDOC) --standalone --to=html5 --toc --toc-depth=2 --section-divs \
		--template=docs/article.html --css=docs/article.css --embed-resources \
		--lua-filter=docs/article.lua -o "$@" "$<"

$(DOCS_DIR)/maindo.ebnf: docs/maindo.ebnf
	@mkdir -p "$(@D)"
	cp "$<" "$@"
