# Generated-code runtime

This directory implements the runtime services that LLVM-generated Maindo code calls. The C ABI functions named `md_…` let emitted code work with Maindo objects, module state, and native procedures. A program owns its module state, and active execution supplies the arena and bindings used by those calls.

| File | Responsibility |
| --- | --- |
| `state.hpp` | Defines program module state, including globals, declarations, initialized modules, eval caches, and retained code. Also defines the guards for installing and synchronizing active state. |
| `execution.cpp` | Runs compiled entries, installs thread-local program and arena pointers, and synchronizes callers that enter the same live program. |
| `boxes.hpp` | Defines boxed slots and the arena that gives live slots stable addresses and reuses released storage. |
| `values.cpp` | Packs immediate values, manages boxed values and slots, creates borrows, and decodes and caches compiled constants. |
| `arguments.cpp` | Builds argument and collection lists and binds positional, labelled, defaulted, and rest arguments for procedures. |
| `calls.cpp` | Creates native closures, restores their owning program when called, executes primitives, and invokes callables or selected methods. Resolution cells remember the method a generic call site selected for one scalar argument shape until the dispatch generation changes. |
| `fields.cpp` | Implements member access, record and struct field updates, and reads and writes through references. |
| `modules.cpp` | Manages module globals and initialization, runtime class and type declarations, integer fast-path state, and rollback of module reload bookkeeping. |
| `eval.cpp` | Bridges compiled code and code compiled at run time through imported slots, tracked environment bindings, and saved eval functions, commands, and type scopes. |
| `errors.cpp` | Raises Maindo values and translates exceptions and traces for generated catch handlers. |
| `process.cpp` | Spawns and waits for external processes and captures their output for the Maindo `exec` operation. |
| `streams.cpp` | Exposes synchronized read and write callables backed by files or in-memory streams. |
| `persist.cpp` | Encodes and decodes complete Maindo value graphs as binary documents: identity ids for shared structure and cycles, raw run and blob sections for efficient storage and querying, and functions saved as per-module code fragments that loading compiles once through eval. |
| `http_repl.cpp` | Manages per-listener credentials, serves loopback HTTP requests on a transport thread, and hands source to the program thread at evaluation checkpoints. Also sends input to another program's listener. |
| `terminal.cpp` | Provides terminal dimensions, input waits, byte and paste reading, prompt output, and signal handling for console input. |

Program entry installs state, then generated code creates and passes values through the ABI. Calls may consult the [method registry](../classes/README.md) or invoke [the compiler](../README.md) again via eval. I/O crosses into the host through the process, stream, and terminal files.
