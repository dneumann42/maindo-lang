# Maindo

Maindo is a language with prefix calls, functions, compile-time commands,
and generic methods. Its compiler emits LLVM IR and uses Clang to build
native executables.

## Build and run

Build with `make` using a C++23 compiler. Put `clang++` on your PATH, or set
`MAINDO_CLANG` to its path. To run an example from the repository root, use
`bin/maindo --run --no-eval examples/todo.maindo`.

Use `-o path` to save an executable, `--emit-ir path` to save LLVM IR, and
`--ast` to inspect parsed source. `--run` can also pass program arguments
after `--`. Run `make test` for the compiler and command-line test suites.

## Documentation

- [The Maindo language](docs/tutorial.md)
- [How evaluation works](docs/eval.md)
- [Surface grammar](docs/maindo.ebnf)

Run `make docs` with Pandoc installed to generate the HTML articles. Open
[`.maindocache/docs/tutorial.html`](.maindocache/docs/tutorial.html) after the
build. Run `make docs-check` with Python 3 to build the articles and execute
their Maindo examples.

## C++ API

Include `src/evaluator.hpp` to compile or evaluate Maindo from C++.
`maindo::eval(std::string_view("(+ 20 22)"))` returns an `Object` holding
`Number{42}`. Link against the compiler and runtime objects in
`.maindocache/build` using `-rdynamic -ldl`.
Exclude `main.o` and `program_entry.o`, which each define an executable entry
point.
