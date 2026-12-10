# The C++ unit tests and the end-to-end checks of the CLI and REPL.

DOCTEST_VERSION := 2.4.12
DOCTEST_DIR := $(BUILD_DIR)/deps/doctest-$(DOCTEST_VERSION)
DOCTEST_HEADER := $(DOCTEST_DIR)/doctest/doctest.h
DOCTEST_SHA256 := 94029a7d32da24a56249658147dbd2b33ff0b9ed665295cbbaf19aafff5b0ced
TEST_TARGET := $(BUILD_DIR)/tests/maindo-tests
TEST_OBJECTS := $(patsubst tests/%.cpp,$(BUILD_DIR)/tests/%.o,$(wildcard tests/*.cpp))
TEST_LINK_OBJECTS := $(TEST_OBJECTS) $(CORE_OBJECTS)

.PHONY: test gen_test gen_test_suite

test: $(TEST_TARGET) $(TARGET) $(COMMANDS_DIR)/.ready
	./$(TEST_TARGET)
	sh tests/ir_cli_test.sh "$(abspath $(TARGET))"
	sh tests/cache_cli_test.sh "$(abspath $(TARGET))"
	sh tests/runtime_memory_cli_test.sh "$(abspath $(TARGET))"
	sh tests/ffi_cli_test.sh "$(abspath $(TARGET))"
	python3 tests/repl_reload_test.py "$(abspath $(TARGET))"
	./$(TARGET) -r tests/layout.maindo
	./$(TARGET) -r tests/ui.maindo
	./$(TARGET) -r tests/pickle_save.maindo
	./$(TARGET) -r tests/pickle_load.maindo

$(TEST_TARGET): $(TEST_LINK_OBJECTS) tests $(BUILD_FILES)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(TEST_LINK_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

$(BUILD_DIR)/tests/%.o: tests/%.cpp $(BUILD_FILES) | $(DOCTEST_HEADER)
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(BUILD_CXXFLAGS) -Isrc -I"$(DOCTEST_DIR)" -MMD -MP -c "$<" -o "$@"

$(TEST_OBJECTS): | $(LLVM_DEPENDENCY)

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
