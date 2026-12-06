# Install the compiler, native program archives, and library sources.

.PHONY: install

runtime_archive := $(BUILD_DIR)/runtime.a
eval_archive := $(BUILD_DIR)/eval.a

$(runtime_archive): $(addprefix $(BUILD_DIR)/,$(NATIVE_RUNTIME)) $(BUILD_FILES)
	$(RM) "$@.tmp"
	$(AR) rcs "$@.tmp" $(addprefix $(BUILD_DIR)/,$(NATIVE_RUNTIME))
	mv "$@.tmp" "$@"

$(eval_archive): $(addprefix $(BUILD_DIR)/,$(NATIVE_EVAL)) $(BUILD_FILES)
	$(RM) "$@.tmp"
	$(AR) rcs "$@.tmp" $(addprefix $(BUILD_DIR)/,$(NATIVE_EVAL))
	mv "$@.tmp" "$@"

install: $(TARGET) $(runtime_archive) $(eval_archive)
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/lib/maindo/llvm"
	install -m 644 "$(runtime_archive)" "$(eval_archive)" "$(DESTDIR)$(PREFIX)/lib/maindo/"
	install -m 644 $(PROGRAM_LLVM_LIBRARIES) "$(DESTDIR)$(PREFIX)/lib/maindo/llvm"
	@set -e; for source in src/maindo/base.maindo $(BASE_MODULES) $(NESTED_MODULES); do \
	  install -D -m 644 "$$source" "$(DESTDIR)$(PREFIX)/lib/maindo/stdlib/$${source#src/maindo/}"; \
	done
	install -D -m 644 src/value_abi.hpp "$(DESTDIR)$(PREFIX)/include/maindo/value_abi.hpp"
	install -D -m 644 README.md "$(DESTDIR)$(PREFIX)/share/maindo/README.md"
	install -d "$(DESTDIR)$(PREFIX)/share/maindo/fonts/inter"
	install -m 644 assets/fonts/inter/* "$(DESTDIR)$(PREFIX)/share/maindo/fonts/inter/"
	install -m 755 "$(TARGET)" "$(DESTDIR)$(PREFIX)/bin/maindo"
