# Compiling code while a program runs

A running Maindo program can compile more code: `eval` input, REPL input, and the compile-time command libraries the compiler runs during expansion. Each piece goes through the same [lowering](../lowering/README.md) pipeline as a file, becomes LLVM IR, and is compiled to native code with ORC before it runs. Nothing is interpreted.

| File | Responsibility |
| --- | --- |
| `jit.hpp` | Declares the public entry points that compile sources and files, build executables, and evaluate syntax, text, or values. |
| `internal.hpp` | Defines the image cache, REPL sessions, and the helpers that the files in this directory share. |
| `native.cpp` | Initializes LLVM, emits native objects, and manages ORC code loading and image lifetimes. |
| `native.hpp` | Declares object emission and the JIT interface, including the handles that keep loaded code alive. |
| `images.cpp` | Compiles IR to images and runs them, reports compile errors as Maindo errors, and chooses where retained IR is kept. |
| `eval.cpp` | Compiles `eval` input against the caller's bindings and module, caches the images, and implements the C++ `eval` functions. |
| `session.cpp` | Runs REPL input: loads and versions project modules, handles `use`, `reload`, and `in-module`, and publishes definitions. |
| `commands.cpp` | Compiles and caches compile-time command libraries and initializes their closures in the active program. |
| `abi.cpp` | Implements the `md_` entry points that generated code calls for `eval`, `read`, and REPL input. |

A program built with evaluation enabled calls each project module's functions through a cell in its [module state](../runtime/README.md). A REPL session in that program shares the program's module values. Reloading a module, or evaluating definitions with `in-module`, compiles replacements and updates the cells. Calls, saved function values, and methods then use the new definitions.
