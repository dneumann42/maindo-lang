# Compiling and linking the owl executable and the objects that
# standalone programs link.

CLI_DIR := $(BUILD_DIR)/cli
COMMANDS_DIR := $(BUILD_DIR)/commands

SOURCES := $(sort $(shell find src -path src/tests -prune -o -type f -name '*.cpp' -print))
BUILTIN_OBJECTS := $(addprefix $(BUILD_DIR)/,builtin_base.o builtin_modules.o)
OBJECTS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SOURCES)) $(BUILTIN_OBJECTS)
CLI_DRIVER_OBJECTS := $(addprefix $(BUILD_DIR)/,main.o cli_request.o)
CORE_OBJECTS := $(filter-out $(CLI_DRIVER_OBJECTS),$(OBJECTS))
PROGRAM_ENTRY := $(BUILD_DIR)/program_entry.o
# Keep the native link and install lists in sync.
NATIVE_RUNTIME := program_entry.o reader.o profile.o builtin_base.o diagnostics.o primitives.o serialization.o \
  $(patsubst src/%.cpp,%.o,$(filter src/classes/% src/runtime/% src/typecheck/% src/ui/%,$(SOURCES)))
NATIVE_EVAL := compiler.o native_int.o libraries.o builtin_modules.o \
  $(patsubst src/%.cpp,%.o,$(filter src/jit/% src/lowering/%,$(SOURCES)))
CLI_OBJECTS := $(OBJECTS) $(CLI_DIR)/entry.o
DEPS := $(OBJECTS:.o=.d) $(PROGRAM_ENTRY:.o=.d)

SOURCE_FILES := $(sort $(shell find src -path src/tests -prune -o -type f \( -name '*.cpp' -o -name '*.hpp' \) -print))
SOURCE_HASH := $(shell cat $(SOURCE_FILES) | sha256sum | cut -c1-16)

$(COMMANDS_DIR)/.ready: $(TARGET)
	@mkdir -p "$(@D)"
	printf 'nothing\n' | OWL_PREPARE_COMMANDS=1 OWL_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" ./$(TARGET) --emit-ir "$(@D)/warm.ll" -
	rm -f "$(@D)/warm.ll"
	touch "$@"

$(TARGET): $(CLI_OBJECTS) $(PROGRAM_ENTRY) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(CLI_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/compile: tools/compile_cli.cpp $(CORE_OBJECTS) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(BUILD_CXXFLAGS) $(LDFLAGS) -o "$@" $< $(CORE_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/entry.o: src/owl/cli.owl $(CLI_DIR)/compile
	OWL_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" $(CLI_DIR)/compile "$<" "$@.tmp"
	mv "$@.tmp" "$@"

$(PROGRAM_ENTRY): tools/program_entry.cpp $(BUILD_FILES)
$(filter-out $(BUILTIN_OBJECTS),$(OBJECTS)): $(BUILD_DIR)/%.o: src/%.cpp $(BUILD_FILES)
$(BUILTIN_OBJECTS): $(BUILD_DIR)/%.o: $(GENERATED_DIR)/%.cpp $(BUILD_FILES)
$(BUILTIN_OBJECTS): CPPFLAGS += -Isrc

$(PROGRAM_ENTRY) $(OBJECTS): | $(LLVM_DEPENDENCY)

$(PROGRAM_ENTRY) $(OBJECTS):
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(BUILD_CXXFLAGS) -MMD -MP -c "$<" -o "$@"

$(BUILD_DIR)/native_build.o $(BUILD_DIR)/jit/native.o: CPPFLAGS += -isystem "$(shell $(LLVM_CONFIG) --includedir)"
$(BUILD_DIR)/native_build.o $(BUILD_DIR)/lowering/commands.o: src/classes src/jit src/lowering src/runtime src/typecheck src/ui
$(BUILD_DIR)/native_build.o: CPPFLAGS += \
  -DOWL_CLANG_DRIVER='"$(shell $(LLVM_CONFIG) --bindir)/clang++"' \
  -DOWL_LLVM_DIR='"$(shell $(LLVM_CONFIG) --libdir)"' \
  -DOWL_LLVM_LIBRARIES='$(foreach library,$(notdir $(PROGRAM_LLVM_LIBRARIES)),"$(library)",)' \
  -DOWL_LLVM_SYSTEM_LIBRARIES='$(foreach library,$(LLVM_SYSTEM_LIBS),"$(library)",)' \
  -DOWL_RUNTIME_OBJECTS='$(foreach object,$(NATIVE_RUNTIME),"$(object)",)' \
  -DOWL_EVAL_OBJECTS='$(foreach object,$(NATIVE_EVAL),"$(object)",)' \
  -DOWL_BUILD_DIR='"$(abspath $(BUILD_DIR))"'

$(BUILD_DIR)/jit/commands.o: CPPFLAGS += -DOWL_COMMAND_DIR='"$(abspath $(COMMANDS_DIR))"'
$(BUILD_DIR)/lowering/commands.o: CPPFLAGS += -DOWL_JIT_OBJECT_ABI='"$(shell $(LLVM_CONFIG) --version)-$(shell $(LLVM_CONFIG) --host-target)"'
$(BUILD_DIR)/lowering/commands.o: CPPFLAGS += -DOWL_SOURCE_HASH='"$(SOURCE_HASH)"'
$(BUILD_DIR)/lowering/commands.o: $(SOURCE_FILES)

BASE_MODULES := $(filter-out src/owl/cli.owl src/owl/base.owl,$(wildcard src/owl/*.owl))
MODULE_DIRS := $(addprefix src/owl/,layout ui repl repl/ui)
NESTED_MODULES := $(wildcard $(addsuffix /*.owl,$(MODULE_DIRS)))

$(GENERATED_DIR)/builtin_modules.cpp: $(BASE_MODULES) $(NESTED_MODULES) src/owl $(MODULE_DIRS) $(BUILD_FILES)
$(GENERATED_DIR)/builtin_base.cpp: src/owl/base.owl $(BUILD_FILES)

# Translate the on-disk bytes into C++ string literals, retaining embedded NULs.
$(GENERATED_DIR)/builtin_modules.cpp $(GENERATED_DIR)/builtin_base.cpp:
	@mkdir -p "$(@D)"
	@set -e; { \
	  printf '%s\n' '#include "builtin_sources.hpp"' 'namespace owl {' 'using namespace std::string_view_literals;'; \
	  case '$(@F)' in \
	    builtin_base.cpp) printf '%s\n' 'const BuiltinSource &builtin_base_source() {' 'static constexpr BuiltinSource sources[] = {';; \
	    *) printf '%s\n' 'std::span<const BuiltinSource> builtin_module_sources() {' 'static constexpr BuiltinSource sources[] = {';; \
	  esac; \
	  for file in $(filter %.owl,$^); do \
	    printf '{"owl", "%s",\n""\n' "$$file"; \
	    od -An -v -to1 "$$file" | awk '{ printf "\""; for (i = 1; i <= NF; i++) printf "\\%s", $$i; print "\"" }'; \
	    printf '""sv},\n'; \
	  done; \
	  printf '};\n'; \
	  case '$(@F)' in builtin_base.cpp) printf 'return sources[0];\n';; *) printf 'return sources;\n';; esac; \
	  printf '}\n}\n'; \
	} > "$@.tmp"; mv "$@.tmp" "$@"
