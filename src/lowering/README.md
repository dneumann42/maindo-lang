# Lowering Maindo to LLVM IR

Lowering takes a source library and turns it into an LLVM module. It owns program-level coordination because command expansion can introduce definitions, type checking needs the expanded program, and code generation needs both resolved names and inferred types.

| File | Responsibility |
| --- | --- |
| `compile.cpp` | Provides source, file, and syntax compilation entry points, plus the entry point for inspecting REPL module exports. |
| `lowering.hpp` | Defines the lowering state and its module, definition, scope, and code-generation interfaces. |
| `pipeline.cpp` | Orders module preparation, pre-expansion linking, command expansion, final linking, type checking, AST optimization, and IR emission. |
| `modules.cpp` | Builds the module and export tables, resolves directives and dependencies, and registers definitions for later passes. |
| `commands.cpp` | Finds and compiles commands, invokes their closures on syntax, expands the resulting forms, and prepares command-cache entries. |
| `types.cpp` | Builds the type checker's view of modules and imported bindings, records inferred types for lowering, and versions nominal identities for REPL code. |
| `eval.cpp` | Packs source context for runtime evaluation and stages declarations and type scopes that later eval inputs can refer to. |
| `ast_optimization.cpp` | Records executable AST edits while retaining source nodes for diagnostics and eval. |
| `program.cpp` | Emits program and module entry bodies and drains the worklists for reachable functions and initializers. |
| `bindings.cpp` | Resolves local, module, and eval-environment slots and emits module initialization, global access, and references to reachable definitions. |
| `procedures.cpp` | Lowers parameters, function bodies, and closure captures into callable native procedures. |
| `expressions.cpp` | Lowers literals, forms, references, member access, assignments, and calls, choosing direct or runtime operations where applicable. |
| `control_flow.cpp` | Emits block sequencing, branches, loops, exception paths, and cleanup for local values. |
| `dispatch.cpp` | Uses checker candidates for guarded calls to named methods and uses resolution cells for runtime selection. Records recognized numeric methods for integer and layout fast paths. |
| `integers.cpp` | Uses the native integer planner to emit integer functions and methods, and guarded fast paths with boxed fallback. A region's entry check selects the methods of the generics it calls, so its calls run them unboxed. |
| `ir.cpp` | Provides helpers for emitting runtime calls, constants, source annotations, and control transfers through the IR builder. |

The compiler links once to find commands and again after expansion to see the definitions they produce. The [type checker](../typecheck/README.md) analyzes that expanded view. Once the entry is lowered, reachable procedures and module initializers are emitted until the worklists are empty. The emitted calls rely on the [runtime ABI](../runtime/README.md).

Run `make bench` for compiler wall times and `make bench-stages MODE=link` for
the stage table through native linking. `make bench-trace MODE=jit` records a
timeline through LLVM ORC materialization. The benchmark driver also accepts
`eval FILE`, `repl FILE` for a repeatable REPL input, and `reload FILE` for
a project module. The first-run and repeated-run trace spans allow cache
effects to be measured separately.

Build the gallery with `bin/maindo -o bin/gallery examples/gallery.maindo` and
run `python3 tools/benchmark_gallery.py bin/gallery`. Add `--sdl` for the SDL
workload on Linux/glibc with SDL3 headers installed. SDL uses the dummy video
driver by default. Use `--video-driver` to select an available display driver.
`--trace-directory DIR` captures view construction, input dispatch, layout,
and draw-queue timings. `--json FILE` saves the startup, CPU, and input samples
for each run. Use `--sdl --duck` with a prebuilt Duck executable to time a burst
of editor motion followed by File hover and click. Add `--duck-lines 200`
to insert a multi-line document before timing the transition.
