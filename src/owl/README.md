# Bundled owl source

This directory contains the language-level libraries that ship with owl. The build embeds most of them as source modules, so the reader, command expander, and compiler process them like project code. `base.owl` supplies the implicit prelude. The build compiles `cli.owl` into the compiler executable's entry point. `cligen.owl` and `term.owl` are available as `owl.Cligen` and `owl.Term`.

| File | Responsibility |
| --- | --- |
| `base.owl` | Collects the implicit prelude and introduces the core binding and assignment spellings. |
| `cli.owl` | Defines the compiler command line, routes formatter and REPL modes, and returns build requests to the C++ host. |
| `cligen.owl` | Defines the command-line specification DSL and builds argument parsers and usage text. |
| `control.owl` | Expands conditional, loop, and reference commands into forms handled by the compiler. |
| `core.owl` | Defines core generic operations and numeric methods, along with the commands that declare generics, classes, structs, and methods. |
| `css.owl` | Expands stylesheet rules and media queries into code that renders CSS using values evaluated at runtime. |
| `errors.owl` | Exposes raising and exception handling through the `raise` function and `try` command. |
| `format.owl` | Formats source from the reader's lossless source parts with formatting rules for indentation, grouping, and line breaks. |
| `html.owl` | Expands declarative elements and fragments and renders escaped HTML markup. |
| `io.owl` | Exposes interpolation, console I/O, external commands, and streams through functions and compile-time commands. |
| `iterators.owl` | Defines iterator helpers, ranges, collection operations, and commands such as `for` and `into-list`. |
| `matching.owl` | Expands the `match` command into tests and bindings for literals, classes, unions, lists, pairs, records, structs, guards, alternations, and aliases. |
| `term.owl` | Provides terminal escape sequences, styles, raw-mode and key handling, and screen buffers. |
| `text.owl` | Implements Unicode-aware text operations such as joining, slicing, splitting, and searching on top of character primitives. |
| `tostring.owl` | Defines string conversion capabilities and renders built-in and compound values. |
| `sdl3.owl` | Uses FFI to run the UI in an SDL3 window. Its `native-library "SDL3"` declaration adds the SDL3 link dependency to programs that import it. |
| `tui.owl` | Implements the terminal driver for UI, connecting text measurement, raster output, and terminal input to the widget loop. |
| `types.owl` | Defines shared type vocabulary such as `Text`, `Scalar`, and the reference categories. |

A module that loads a shared library through FFI can declare `native-library
"SDL3"` at file scope to add `-lSDL3` when a program reaches that module. owl
carries the declaration through emitted LLVM IR, so `--link-ir` applies the
same dependency. Programs that use `owl.Sdl3` need the linker-visible SDL3
library at build time. The compiler's `--gui` mode loads the shared library at
runtime.

## Subsystems

| Directory | Responsibility |
| --- | --- |
| `layout/` | Defines layout nodes and a portable layout engine that produces rectangles. [Guide](layout/README.md) |
| `ui/` | Defines widgets, events, input routing, scene assembly, and reusable controls. [Guide](ui/README.md) |
| `repl/` | Presents run-time compilation as a line-oriented, terminal, or SDL3 REPL. [Guide](repl/README.md) |

Commands in these modules run during expansion. Their generated forms then go through the same checking and lowering as the surrounding program. Ordinary library functions run as compiled code and call C++ primitives when they need host services. See the [compiler and runtime guide](../README.md).

Commands that accept a block can call `checked-block-forms block message` to
validate its `do` head and get the body as a list of syntax nodes. Use
`syntax-terms form` to match a plain form against list patterns such as
`['check label condition]`. It returns `nothing` for atoms, pairs, and postfix
syntax. `fail-at node message` reports an error at the node's source location
when available. See the [checklist example](../../examples/checklist.owl) for
all three in use.
