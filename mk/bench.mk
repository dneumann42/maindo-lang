# Compiler stage benchmarks: the owl-bench driver plus make shortcuts for
# timing, stage tables, traces, and perf.

BENCH := bin/owl-bench
BENCH_DIR := $(BUILD_DIR)/bench

# A corpus with distinct workloads: a large UI program, a TUI demo, a plain
# program, and the pattern-matching demo (heavy on commands).
BENCH_FILES := examples/gallery.owl examples/tui-demo.owl examples/todo.owl \
  src/tests/ui.owl examples/matching.owl
BENCH_RUNS := 5

$(BENCH): tools/bench.cpp $(CORE_OBJECTS) $(BUILD_FILES)
	@mkdir -p "$(@D)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(BUILD_CXXFLAGS) $(LDFLAGS) -o "$@" $< $(CORE_OBJECTS) $(TOOLCHAIN_LIBS) $(LDLIBS)

.PHONY: bench bench-stages bench-trace bench-perf

# Wall time per pipeline stage across the corpus.
bench: $(BENCH)
	@set -e; for mode in parse frontend object object-opt link jit; do \
	  ./$(BENCH) -n $(BENCH_RUNS) $$mode $(BENCH_FILES); echo; \
	done

# Compiler stage totals for the selected mode across the corpus.
bench-stages: $(BENCH)
	OWL_PROFILE=1 ./$(BENCH) -n $(BENCH_RUNS) -s $(MODE) $(BENCH_FILES)

# Chrome traces (open in https://ui.perfetto.dev) per mode for one file, or
# make bench-trace FILE=... MODE=... for a specific combination.
FILE ?= examples/gallery.owl
MODE ?= frontend
bench-trace: $(BENCH)
	@mkdir -p $(BENCH_DIR)
	OWL_PROFILE_JSON=$(BENCH_DIR)/$(MODE).trace.json ./$(BENCH) -n 3 $(MODE) $(FILE)
	@echo "trace: $(BENCH_DIR)/$(MODE).trace.json"

# CPU profile of the compiler process, including LLVM internals.
bench-perf: $(BENCH)
	@mkdir -p $(BENCH_DIR)
	perf record -g -o $(BENCH_DIR)/bench.perf.data -- ./$(BENCH) -n 3 $(MODE) $(FILE)
	@echo "inspect: perf report -i $(BENCH_DIR)/bench.perf.data"
	@echo "flame:   perf script -i $(BENCH_DIR)/bench.perf.data | inferno-flamegraph > $(BENCH_DIR)/bench.svg"
