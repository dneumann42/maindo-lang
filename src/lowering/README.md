# Lowering Maindo to LLVM IR

Lowering takes a source library and turns it into an LLVM module. It owns program-level coordination because command expansion can introduce definitions, type checking needs the expanded program, and code generation needs both resolved names and inferred types.

| File | Responsibility |
| --- | --- |
| `compile.cpp` | Provides source, file, and syntax compilation entry points, plus the entry point for inspecting REPL module exports. |
| `lowering.hpp` | Defines the lowering state and its module, definition, scope, and code-generation interfaces. |
| `pipeline.cpp` | Orders module preparation, pre-expansion linking, command expansion, final linking, type checks, and IR emission. |
| `modules.cpp` | Builds the module and export tables, resolves directives and dependencies, and registers definitions for later passes. |
| `commands.cpp` | Finds and compiles commands, invokes their closures on syntax, expands the resulting forms, and prepares command-cache entries. |
| `types.cpp` | Builds the type checker's view of modules and imported bindings, records inferred types for lowering, and versions nominal identities for REPL code. |
| `eval.cpp` | Packs source context for runtime evaluation and stages declarations and type scopes that later eval inputs can refer to. |
| `program.cpp` | Emits program and module entry bodies and drains the worklists for reachable functions and initializers. |
| `bindings.cpp` | Resolves local, module, and eval-environment slots and emits module initialization, global access, and references to reachable definitions. |
| `procedures.cpp` | Lowers parameters, function bodies, and closure captures into callable native procedures. |
| `expressions.cpp` | Lowers literals, forms, references, member access, assignments, and calls, choosing direct or runtime operations where applicable. |
| `control_flow.cpp` | Emits block sequencing, branches, loops, exception paths, and cleanup for local values. |
| `dispatch.cpp` | Emits generic calls through resolution cells, which run the method a call site last selected directly, and records recognized numeric methods for integer and layout fast paths. |
| `integers.cpp` | Uses the native integer planner to emit integer functions and methods, and guarded fast paths with boxed fallback. A region's entry check selects the methods of the generics it calls, so its calls run them unboxed. |
| `ir.cpp` | Provides helpers for emitting runtime calls, constants, source annotations, and control transfers through the IR builder. |

The compiler links once to find commands and again after expansion to see the definitions they produce. The [type checker](../typecheck/README.md) analyzes that expanded view. Once the entry is lowered, reachable procedures and module initializers are emitted until the worklists are empty. The emitted calls rely on the [runtime ABI](../runtime/README.md).
