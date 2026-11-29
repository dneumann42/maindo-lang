# Maindo

Maindo is a language with prefix calls, functions, compile-time commands,
and generic methods. Its compiler emits LLVM IR and uses Clang to build
native executables.

## Build and run

Build with `make` using a C++23 compiler and `clang++`. Set `CLANGXX` for
a different build-time Clang and `MAINDO_CLANG` to select Clang at runtime.

- `bin/maindo` opens the REPL. You can also use `--repl` (`-i`). Enter
  `quit` or press Ctrl+D to exit. Each line is evaluated independently.
  Use `bin/maindo -` to compile source from stdin.
- `bin/maindo --run examples/todo.maindo` (`-r`) compiles and runs a program.
- `bin/maindo --build examples/todo.maindo` (`-b`) builds an executable.
  The default output is `a.out`.
- `bin/maindo --help` (`-h`) lists the available options.

The CLI and the `std.Cligen` parser it uses are written in Maindo. Their
sources live in `src/maindo/` alongside the other bundled modules.

Use `-o path` to save an executable, `--emit-ir path` to save LLVM IR, and
`--ast` to inspect parsed source. `--run` can also pass program arguments
after `--`. Run `make test` for the compiler and command-line test suites.
To compare a rebuilt compiler with the original CLI, run
`python3 tests/compatibility_tests/run.py /path/to/rebuilt/maindo`.

## Formatting

Run `bin/maindo --format path.maindo` to print formatted source, or
`bin/maindo --format -` to read from stdin. The formatter uses four-space
indentation, `\` continuations, and commas for short forms. Consecutive
`:=` and `=` forms in the same scope align at the operator. Lines target
79 columns. An indivisible token, literal, or comment can exceed that width.

The layout policy lives in [`src/maindo/format.maindo`](src/maindo/format.maindo).
Maindo callers can pass a rule record to `maindo.Format.format-source-with`
to change the widths, alignment and compaction rules, or parenthesis removal.

The bundled Emacs mode formats Maindo buffers on save and exposes
`M-x maindo-format-buffer`. Set `maindo-executable` to select a CLI or
`maindo-format-on-save` to disable the save hook. Customize
`maindo-type-face` to change the color or size of type names and operators.

## Documentation

- [The Maindo language](docs/tutorial/)
- [How evaluation works](docs/eval.md)
- [Types, classes, and generics](docs/oops.md)
- [Surface grammar](docs/maindo.ebnf)

Run `make docs` with Pandoc installed to generate the HTML articles and copy
the grammar into `bin/`. Open [`bin/tutorial.html`](bin/tutorial.html) after
the build. The language guide is assembled in order from the numbered
Markdown files in `docs/tutorial/`. Run `make docs-check` with Python 3 to
build the articles and execute their Maindo examples.

## C++ API

Include `src/evaluator.hpp` to compile or evaluate Maindo from C++.
`maindo::eval(std::string_view("(+ 20 22)"))` returns an `Object` holding
`Number{42}`. Link against the compiler and runtime objects in
`.maindocache/build` using `-rdynamic -ldl`.
Exclude `main.o` and `program_entry.o`, which each define an executable entry
point.
