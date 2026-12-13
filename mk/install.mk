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
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/lib/owl/llvm"
	install -m 644 "$(runtime_archive)" "$(eval_archive)" "$(DESTDIR)$(PREFIX)/lib/owl/"
	install -m 644 $(PROGRAM_LLVM_LIBRARIES) "$(DESTDIR)$(PREFIX)/lib/owl/llvm"
	@set -e; for source in src/owl/base.owl $(BASE_MODULES) $(NESTED_MODULES); do \
	  install -D -m 644 "$$source" "$(DESTDIR)$(PREFIX)/lib/owl/stdlib/$${source#src/owl/}"; \
	done
	install -D -m 644 src/value_abi.hpp "$(DESTDIR)$(PREFIX)/include/owl/value_abi.hpp"
	install -D -m 644 README.org "$(DESTDIR)$(PREFIX)/share/owl/README.org"
	install -d "$(DESTDIR)$(PREFIX)/share/owl/fonts/inter"
	install -m 644 assets/fonts/inter/* "$(DESTDIR)$(PREFIX)/share/owl/fonts/inter/"
	install -m 755 "$(TARGET)" "$(DESTDIR)$(PREFIX)/bin/owl"
