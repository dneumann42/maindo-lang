# Compiler and runtime source guide

Maindo is a native compiler with a C++ host and libraries written in Maindo. Compile-time commands transform syntax before type checking. The compiler emits LLVM IR, and the runtime supplies the value, module, and dispatch operations that generated code calls. The same compiler can compile standalone programs or compile new input inside a running program.

## How a program runs

1. The CLI parses options and hands a build or execution request to the C++ host. The reader parses literals, forms, and postfix commands into syntax trees. The library loader discovers project and bundled modules and determines which postfix commands are available when reading each module.
2. Lowering links module names and executes compile-time commands to expand the program. After expansion it resolves the resulting definitions and invokes the type checker. Lowering uses the resulting type information to choose runtime checks and native fast paths. See [lowering](lowering/README.md) and [typecheck](typecheck/README.md).
3. Lowering emits LLVM IR through the C++ IR builder. It emits direct calls where the target is known and calls runtime helpers for operations such as dynamic dispatch, globals, and boxed values. LLVM emits native objects for the standalone build, and LLD links them with the runtime. ORC loads native code for `eval`, compile-time commands, and the REPL.
4. Generated code runs inside a program state. That state holds module globals, runtime type declarations, and retained code. The runtime calls the class and generic-method machinery when it needs a value's type or a method implementation. The evaluator can feed syntax and live bindings back into the compiler. See [runtime](runtime/README.md) and [classes](classes/README.md).

## Source directories

| Directory | Responsibility |
| --- | --- |
| `classes/` | Runtime class identities, subtype and value checks, and generic-method registration and selection. The static checker also uses the shared subtype rules. [Guide](classes/README.md) |
| `lowering/` | Coordinates linking, command expansion, type checking, and generation of LLVM IR. [Guide](lowering/README.md) |
| `typecheck/` | Infers and validates types in the expanded program, tracking control flow, bindings, calls, and specializations. [Guide](typecheck/README.md) |
| `runtime/` | Implements the generated-code ABI and manages execution state, native calls, values, and host I/O. [Guide](runtime/README.md) |
| `maindo/` | Bundled language definitions and libraries, including the CLI, layout, UI, and REPL. [Guide](maindo/README.md) |
| `ui/` | Native layout and widget-tree acceleration behind the Maindo UI and layout libraries. [Guide](ui/README.md) |

## Files in this directory

| File | Responsibility |
| --- | --- |
| `ast.hpp` | Defines `Node` and `Type`, source offsets, and syntax and type helpers shared by the reader, checker, and lowering. |
| `build_cache.hpp` | Chooses project cache locations, creates private build directories, and manages temporary build artifacts and retained IR. |
| `cli_request.cpp` | Decodes the request produced by the Maindo CLI, reads input, and routes syntax inspection, compilation, and execution. |
| `cli_request.hpp` | Declares the host entry point for handling the CLI's request. |
| `compiler.cpp` | Implements LLVM IR construction and serialization, including instructions, basic blocks, functions, and the module that contains them. |
| `compiler.hpp` | Defines the typed C++ IR-building interface used by lowering and native integer generation. |
| `diagnostics.cpp` | Formats source excerpts and traces, tracks runtime frames, and implements the trace hooks called by emitted code. |
| `diagnostics.hpp` | Defines source documents and diagnostic types and declares source-position and trace functions. |
| `envs.cpp` | Compilation unit for the environment header. The environment implementation is defined in that header. |
| `envs.hpp` | Defines synchronized environment bindings, parent lookup, and declaration snapshots for `eval` and REPL scopes. |
| `eval_internal.hpp` | Defines internal interfaces shared by the evaluator, lowering, and runtime for imported bindings, saved declarations, native emission, and program scopes. |
| `evaluator.cpp` | Compiles and runs `eval` input and compile-time command libraries. Manages compiled images, captured bindings, and REPL module reload and publication. |
| `evaluator.hpp` | Declares the C++ compile, evaluation, and native build entry points. |
| `libraries.cpp` | Discovers project dependencies, loads bundled modules, resolves postfix command visibility, and packs module context for later evaluation. |
| `libraries.hpp` | Defines source-library, module, declaration, and snapshot data and exposes the loading and packing interfaces. |
| `main.cpp` | Runs the compiled Maindo CLI, hands its request to the host, and reports top-level diagnostics. |
| `native_build.cpp` | Emits a standalone object, uses Clang to plan the linker invocation, links with LLD, and optionally runs the result. |
| `native_int.cpp` | Recognizes eligible integer expressions and procedures and emits unboxed integer operations for guarded fast paths. |
| `native_int.hpp` | Defines integer operator metadata and the interface for planning and emitting native integer code. |
| `native_jit.cpp` | Initializes LLVM, emits native objects, and manages ORC code loading and image lifetimes. |
| `native_jit.hpp` | Declares object emission and the JIT interface, including the handles that keep loaded code alive. |
| `objects.hpp` | Defines the runtime value representation, including records, lists, callables, classes, and reference ownership. |
| `primitives.cpp` | Registers primitive names, arities, and signatures and implements the host operations behind them. |
| `primitives.hpp` | Declares primitive lookup, signature metadata, and execution by opcode. |
| `reader.cpp` | Parses Maindo syntax and can also produce lossless source parts for the formatter. |
| `reader.hpp` | Declares reader state, source parts, and parsing entry points. |
| `runtime.hpp` | Declares shared runtime services and supplies helpers for value conversion, references, types, and invocation. |
| `serialization.cpp` | Encodes and decodes objects, types, and syntax for emitted constants and saved source context. |
| `utf8.hpp` | Implements UTF-8 scalar validation, decoding, encoding, and traversal used by the reader and runtime. |
| `value_abi.hpp` | Defines tagged immediate values and argument encoding shared by lowering and the runtime. |
