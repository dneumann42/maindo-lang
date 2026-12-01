# The searchable handbook, written in Maindo under docs/app/.

DOCS_DIR := $(dir $(TARGET))docs
DOCS_PAGE := $(DOCS_DIR)/index.html
DOCS_APP := $(sort $(wildcard docs/app/*.maindo docs/app/*.js))

.PHONY: docs docs-check

docs: $(DOCS_PAGE)

docs-check: docs
	python3 tools/check_docs.py "$(abspath $(TARGET))" "$(DOCS_PAGE)"

$(DOCS_PAGE): $(TARGET) $(DOCS_APP) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	@set -eu; tmp=$$(mktemp "$@.XXXXXX"); \
	trap 'rm -f "$$tmp"' EXIT; \
	./$(TARGET) --run --no-eval docs/app/main.maindo > "$$tmp"; \
	chmod 644 "$$tmp"; \
	mv "$$tmp" "$@"
