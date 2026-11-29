## Build and run your first program

Build with `make` from the repository root. The build needs a C++23 compiler
and Make. Running a Maindo program through the compiler also needs `clang++`.
Save the following example as `hello.maindo`.

<!-- example: {"stdout": "Hello, Ada!"} -->
```maindo
name := "Ada"
echo "Hello, " name "!"
```

```sh
bin/maindo --run hello.maindo
# Hello, Ada!
```

Maindo emits LLVM IR and uses Clang to build the executable. `--run` builds
and launches it. Add `--keep-ir` to retain the generated IR in `.maindocache`.
Use `-o hello` to export the executable, `--emit-ir hello.ll` to export the
program IR, or `--ast` to print the parsed program. Add `--no-eval` to build without the
compiler components used by dynamic `read` and `eval`. With no `--run`, `-o`, or
`--emit-ir`, the CLI writes LLVM IR to standard output. Use `-` as the input
filename to read source from standard input.

