# Installing the executable with the objects and LLVM libraries that
# standalone programs link.

.PHONY: install

install: $(TARGET) $(RUNTIME_OBJECTS)
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/libexec/maindo/llvm"
	install -m 755 "$(TARGET)" "$(DESTDIR)$(PREFIX)/bin/maindo"
	@set -e; for object in $(NATIVE_OBJECTS); do \
	  install -D -m 644 "$(BUILD_DIR)/$$object" "$(DESTDIR)$(PREFIX)/libexec/maindo/$$object"; \
	done
	install -m 644 $(PROGRAM_LLVM_LIBRARIES) "$(DESTDIR)$(PREFIX)/libexec/maindo/llvm"
