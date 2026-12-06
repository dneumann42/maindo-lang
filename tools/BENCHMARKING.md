# Benchmarking and profiling the compiler

The compiler is benchmarkable and profilable at every stage. Three layers:

1. **`bin/maindo-bench`** (`tools/bench.cpp`) — links the compiler as a library
   and times each pipeline stage in isolation, repeated runs, no CLI process or
   project-cache layers around it. Built by `make` (target `bin/maindo-bench`).
2. **In-compiler stage profiler** (`src/profile.cpp`) — `Lowering::compile`,
   the reader, the type checker, LLVM object emission, the JIT, and the eval
   path record wall time per stage. Enabled by environment only, negligible
   overhead when off.
3. **OS profiling** — `perf` (or `valgrind --tool=callgrind`) around either of
   the above to see inside LLVM and the C++ compiler itself.

## Make shortcuts

    make bench                    # full matrix over the corpus, all modes
    make bench-stages             # compiler's own per-stage table, one run each
    make bench-trace FILE=... MODE=...   # Chrome trace -> open in https://ui.perfetto.dev
    make bench-perf FILE=... MODE=...    # perf record; hints for perf report / flamegraph printed

Corpus: `BENCH_FILES` in `mk/bench.mk` (gallery, tui-demo, todo, tests/ui, cli).
Tune with `make bench BENCH_RUNS=9` or `make bench BENCH_FILES=examples/gallery.maindo`.

## maindo-bench

    bin/maindo-bench [options] mode FILE...
    modes: parse frontend object object-opt jit

Each mode includes the previous one, so subtracting adjacent medians isolates
the increment:

| mode         | what runs                                                        |
|--------------|------------------------------------------------------------------|
| `parse`      | `Read()`: source text to AST                                     |
| `frontend`   | `compile_file()`: load library, lower, typecheck, render IR text  |
| `object`     | + `emit_native_object()` at -O0 (LLVM parse, verify, codegen)     |
| `object-opt` | + `emit_native_object()` with `default<O1>`                       |
| `jit`        | + `NativeJit`: parse, verify, add module, lookup entry            |

Options: `-n N` runs per file (default 5, first doubles as warm-up — cold runs
include first-touch of the command cache), `-e` compile with eval enabled like
`maindo --run`, `-o FILE` append JSON lines for regression tracking,
`-s` quiet.

## Stage profiler

    MAINDO_PROFILE=1 bin/maindo-bench -n 1 frontend examples/gallery.maindo
    MAINDO_PROFILE_JSON=trace.json bin/maindo-bench -n 1 frontend examples/gallery.maindo

Works in any binary that links the compiler: `bin/maindo` itself, the REPL, and
compiled programs (eval / `--run` paths). Both variables can be set together.

- `MAINDO_PROFILE=1` prints a table on stderr at exit: per stage count, total
  ms (including nested stages), self ms (excluding them), max ms. Sorted by
  self time.
- `MAINDO_PROFILE_JSON=path` writes Chrome trace events; Perfetto shows the
  nesting (e.g. `eval: compile` inside `expand overlay`, one
  `compile frontend` per compile-time command).

Stages currently instrumented:

    read, read: parse, read: declaration scan, load library, read entry module
    compile frontend
      prepare modules, link modules (before/after expansion), expand modules,
      expand overlay, version nominal types, warm command cache,
      typecheck > check types > index modules / collect methods / passes,
      lower > lower procedure, render IR text
    eval, eval: cache key, eval: compile, eval: run
    jit: initialize LLJIT, llvm: parse IR, llvm: verify, llvm: isolate + global dce,
    jit: add IR module, jit: add object file, jit: lookup entry
    build: object code, build: link executable, finish build

Add more with two lines anywhere:

    #include "profile.hpp"          // or "../profile.hpp"
    maindo::profile::Stage stage("my stage");

Nesting is automatic. Names are string literals, so the aggregation key is the
pointer; keep them static.

## perf

    perf record -g -- bin/maindo-bench object-opt examples/gallery.maindo
    perf report
    perf script | inferno-flamegraph > bench.svg   # or: stackcollapse-perf.pl | flamegraph.pl

`make bench-perf` wraps this. On systems with `kernel.perf_event_paranoid >= 1`
users cannot sample CPU events at all; enable once with
`sudo sysctl kernel.perf_event_paranoid=0` (perf still exits 0 when blocked —
the gallery script probe verifies a real recording).

## Profiling the gallery (UI runtime)

    tools/profile_gallery.sh                 # build + scripted pty workload under perf
    tools/profile_gallery.sh --live          # hover/scroll yourself; quit ctrl-q; perf captures
    tools/profile_gallery.sh --rebuild       # force a fresh bin/gallery
    # --runs N, --keys $'+\x1b...', --no-perf, --report

`--live` is what answers "why is editor hover slow": stage trace
(`.maindocache/gallery-profile/trace.json`) shows whether the stall coincides
with compile/eval stages (expected: it does not — the program's own profile
only shows cheap `read` stages), while `perf.data` shows the real hotspots in
the compiled view/layout/paint code. The gallery script also prints a compile
stage table when it builds: for gallery.maindo typecheck is ~97% of the
17.9 s frontend (`check: top-level expressions` and `check: declared
functions` dominate), and `llvm: emit object` plus `llvm: optimize O1`
dominate object emission.


## Regression tracking

`bin/maindo-bench -o results.jsonl ...` appends one JSON line per run
(`mode`, `file`, `run`, `ms`). Diff medians across commits; expect the first
run of each process to be slower (lazy caches, page faults), so compare medians
over `-n >= 5`.

## Notes for interpreting IR-gen cost

- `render IR text` measures building the `.ll` string; `llvm: parse IR` then
  measures reparsing it. That parse cost is an artifact of the text interface
  between the lowering and LLVM — if it dominates, a direct
  IRBuilder/module-builder seam is the optimization target.
- `llvm: verify` runs on every object emission and every JIT image.
- The `object-opt` minus `object` delta is pure `default<O1>` pass time.
- `jit: add IR module` + `jit: lookup entry` are where ORC lazily compiles;
  for eval-sized inputs most codegen surfaces in the lookup.
