# Compiling and linking the maindo executable and the objects that
# standalone programs link.

CLI_DIR := $(BUILD_DIR)/cli
COMMANDS_DIR := $(BUILD_DIR)/commands

SOURCES := $(sort $(shell find src -type f -name '*.cpp'))
BUILTIN_OBJECTS := $(addprefix $(BUILD_DIR)/,builtin_base.o builtin_modules.o)
OBJECTS := $(patsubst src/%.cpp,$(BUILD_DIR)/%.o,$(SOURCES)) $(BUILTIN_OBJECTS)
CLI_DRIVER_OBJECTS := $(addprefix $(BUILD_DIR)/,main.o cli_request.o)
CORE_OBJECTS := $(filter-out $(CLI_DRIVER_OBJECTS),$(OBJECTS))
PROGRAM_ENTRY := $(BUILD_DIR)/program_entry.o
# Keep the native link and install lists in sync.
NATIVE_RUNTIME := program_entry.o reader.o builtin_base.o diagnostics.o primitives.o serialization.o \
  $(patsubst src/%.cpp,%.o,$(filter src/classes/% src/runtime/% src/typecheck/% src/ui/%,$(SOURCES)))
NATIVE_EVAL := compiler.o native_int.o libraries.o builtin_modules.o \
  $(patsubst src/%.cpp,%.o,$(filter src/jit/% src/lowering/%,$(SOURCES)))
NATIVE_OBJECTS := $(NATIVE_RUNTIME) $(NATIVE_EVAL)
RUNTIME_OBJECTS := $(addprefix $(BUILD_DIR)/,$(NATIVE_OBJECTS))
CLI_OBJECTS := $(OBJECTS) $(CLI_DIR)/entry.o
DEPS := $(OBJECTS:.o=.d) $(PROGRAM_ENTRY:.o=.d)

SOURCE_FILES := $(sort $(shell find src -type f \( -name '*.cpp' -o -name '*.hpp' \)))
SOURCE_HASH := $(shell cat $(SOURCE_FILES) | sha256sum | cut -c1-16)

$(COMMANDS_DIR)/.ready: $(TARGET)
	@mkdir -p "$(@D)"
	printf 'nothing\n' | MAINDO_PREPARE_COMMANDS=1 MAINDO_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" ./$(TARGET) --emit-ir "$(@D)/warm.ll" -
	rm -f "$(@D)/warm.ll"
	touch "$@"

$(TARGET): $(CLI_OBJECTS) $(PROGRAM_ENTRY) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -o "$@" $(CLI_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/compile: tools/compile_cli.cpp $(CORE_OBJECTS) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(BUILD_CXXFLAGS) $(LDFLAGS) -o "$@" $< $(CORE_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

$(CLI_DIR)/entry.o: src/maindo/cli.maindo $(CLI_DIR)/compile
	MAINDO_COMMAND_CACHE="$(abspath $(COMMANDS_DIR))" $(CLI_DIR)/compile "$<" "$@.tmp"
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
  -DMAINDO_CLANG_DRIVER='"$(shell $(LLVM_CONFIG) --bindir)/clang++"' \
  -DMAINDO_LLVM_DIR='"$(shell $(LLVM_CONFIG) --libdir)"' \
  -DMAINDO_LLVM_LIBRARIES='$(foreach library,$(notdir $(PROGRAM_LLVM_LIBRARIES)),"$(library)",)' \
  -DMAINDO_LLVM_SYSTEM_LIBRARIES='$(foreach library,$(LLVM_SYSTEM_LIBS),"$(library)",)' \
  -DMAINDO_RUNTIME_OBJECTS='$(foreach object,$(NATIVE_RUNTIME),"$(object)",)' \
  -DMAINDO_EVAL_OBJECTS='$(foreach object,$(NATIVE_EVAL),"$(object)",)' \
  -DMAINDO_BUILD_DIR='"$(abspath $(BUILD_DIR))"'

$(BUILD_DIR)/jit/commands.o: CPPFLAGS += -DMAINDO_COMMAND_DIR='"$(abspath $(COMMANDS_DIR))"'
$(BUILD_DIR)/lowering/commands.o: CPPFLAGS += -DMAINDO_JIT_OBJECT_ABI='"$(shell $(LLVM_CONFIG) --version)-$(shell $(LLVM_CONFIG) --host-target)"'
$(BUILD_DIR)/lowering/commands.o: CPPFLAGS += -DMAINDO_SOURCE_HASH='"$(SOURCE_HASH)"'
$(BUILD_DIR)/lowering/commands.o: $(SOURCE_FILES)

STD_MODULES := src/maindo/cligen.maindo src/maindo/term.maindo
BASE_MODULES := $(filter-out $(STD_MODULES) src/maindo/cli.maindo src/maindo/base.maindo,$(wildcard src/maindo/*.maindo))
MODULE_DIRS := $(addprefix src/maindo/,layout ui repl)
NESTED_MODULES := $(wildcard $(addsuffix /*.maindo,$(MODULE_DIRS)))

$(GENERATED_DIR)/builtin_modules.cpp: $(BASE_MODULES) $(STD_MODULES) $(NESTED_MODULES) src/maindo $(MODULE_DIRS) $(BUILD_FILES)
$(GENERATED_DIR)/builtin_base.cpp: src/maindo/base.maindo $(BUILD_FILES)

# Translate the on-disk bytes into C++ string literals, retaining embedded NULs.
$(GENERATED_DIR)/builtin_modules.cpp $(GENERATED_DIR)/builtin_base.cpp:
	@mkdir -p "$(@D)"
	@set -e; { \
	  printf '%s\n' '#include "builtin_sources.hpp"' 'namespace maindo {' 'using namespace std::string_view_literals;'; \
	  case '$(@F)' in \
	    builtin_base.cpp) printf '%s\n' 'const BuiltinSource &builtin_base_source() {' 'static constexpr BuiltinSource sources[] = {';; \
	    *) printf '%s\n' 'std::span<const BuiltinSource> builtin_module_sources() {' 'static constexpr BuiltinSource sources[] = {';; \
	  esac; \
	  for file in $(filter %.maindo,$^); do \
	    case ' $(STD_MODULES) ' in *" $$file "*) library=std;; *) library=maindo;; esac; \
	    printf '{"%s", "%s",\n""\n' "$$library" "$$file"; \
	    od -An -v -to1 "$$file" | awk '{ printf "\""; for (i = 1; i <= NF; i++) printf "\\%s", $$i; print "\"" }'; \
	    printf '""sv},\n'; \
	  done; \
	  printf '};\n'; \
	  case '$(@F)' in builtin_base.cpp) printf 'return sources[0];\n';; *) printf 'return sources;\n';; esac; \
	  printf '}\n}\n'; \
	} > "$@.tmp"; mv "$@.tmp" "$@"
