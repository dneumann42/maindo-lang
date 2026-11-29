# Maindo

Start with the [Maindo language tutorial](docs/tutorial.md) for runnable examples.

Build with `make`. The compiler is written to `bin/maindo`, and
objects, test binaries, and build dependencies go in `.maindocache/build`.
Maindo generates textual LLVM IR. Use Clang to compile the
IR and link the C++ object runtime.

```sh
bin/maindo --no-eval --emit-ir /tmp/todo.ll examples/todo.maindo
clang++ -Wno-override-module /tmp/todo.ll .maindocache/build/{program_entry,runtime,reader,diagnostics,primitives,serialization}.o -o /tmp/todo
/tmp/todo
```

The example is a terminal todo list with add, toggle, and delete actions.
`bin/maindo --no-eval examples/todo.maindo -o /tmp/todo` runs the link step for
you and writes the executable to `/tmp/todo`.

Use `--run` to compile to a temporary binary and launch it in the same
terminal.

```sh
bin/maindo --run --no-eval examples/todo.maindo
```

Maindo writes LLVM IR, executables, and compiler intermediates to per-build
directories under `.maindocache` and cleans them up after use. For a source
file, Maindo uses its nearest Git root. Outside Git it uses the current
directory for files under it and the source directory for other files.
Builds from stdin start from the current directory. Dynamic eval under
`--run` uses the same cache as the program build.

Pass `--keep-ir` to retain `program.ll` and any runtime-generated `eval.ll`
files in the cache. Use `-o path` or `--emit-ir path` to export a copy of the
executable or program IR to a specific path.

Maindo errors show the original source line, a caret, and the Maindo stack
trace. Generated executables embed source text so diagnostics still work
after the source files move. Use `error-details value` in a `catch` block
to print or inspect the report.

`to-source` formats a value as Maindo source, including quotes around strings.
`echo` writes strings directly and uses source formatting for other values.
Values without a standalone source representation, such as live references
and callables, raise an error when formatted.

## Commands and functions

[`base.maindo`](src/base.maindo) is the default prelude. It defines `if`,
`and`, `or`, `not`, `assert`, `>`, `interpolate`, `print`, `echo`, and
`clear-screen` in Maindo. The build embeds the file in the compiler so it is
also available to dynamic eval from other working directories. A program can
override a prelude definition by declaring the same name.

Declare commands and named functions at program scope. A command with one
parameter receives a list of unevaluated arguments. With multiple parameters,
each parameter receives one unevaluated argument. `eval` of a command argument
inlines its syntax with the caller's bindings. Names introduced by the command
have their own bindings. An argument is evaluated each time the command
expands an `eval` of that argument, so bind its result to a local to evaluate
it once. The prelude defines `if` using `when` and early returns. Its
variadic commands use `each-syntax` to expand over the unevaluated arguments
at compile time.

A `fun` evaluates its arguments once, from left to right, and then calls the
compiled function. `lambda` builds a callable value and captures used local
values by value. `^` returns from the enclosing function or command. Named
functions take inputs through parameters.

## Streams

Streams are records with callable `read` and `write` fields.
`stream-read input` reads one line without its newline and returns `nothing`
at EOF. `stream-write output text` writes text as given and returns `nothing`.
You can also write with the method call `output.write text`.

```maindo
input := open-string-stream "first\nsecond\n"
stream-write stdout (join-text (stream-read input) "\n")
output := open-file-stream "result.txt" "w"
output.write "hello\n"
```

String streams read from the start and append writes to the end. File modes
`"r"`, `"w"`, and `"a"` open files for reading, truncating writes, and
appending writes, respectively. File handles close when their last reference
is released. The global `stdin` and `stdout` streams are read-only and
write-only, respectively.

## Libraries and modules

A directory of Maindo files is a named library. Each file is a module named
after its filename with the first letter capitalized. For example,
`helloWorld.maindo` defines `HelloWorld`. Functions and commands can refer
to definitions that appear later or are in another module.

```maindo
use a                         ; a.factorial
import a                      ; factorial
import a as b                 ; b.factorial
use a import [factorial]      ; a.factorial and factorial
```

`use` and `import` work on your own module too. The capitalized module name
also works for qualified access within the same library. `export [name ...]`
selects the public fields. With no export list, all top-level definitions and
bindings are public. Using a module as a value creates a record of its current
exports. Qualified commands
are expanded by the compiler, and functions in module records receive their
declared arguments without an implicit receiver.

Installed libraries live under `~/.local/maindo/`. For example,
`~/.local/maindo/mathTools/numbers.maindo` provides
`mathTools.Numbers` after `require mathTools`. Use
`require mathTools as math` to give the library another name, and
`use math.Numbers import [double]` to import a specific export.
Imports initialize their modules once per program. Cycles can share functions
and commands, while top-level values can only be read after initialization.

## Iterators

An iterator is a zero-argument function that returns the next value or
`nothing` at the end. `items values` iterates through a list in order.
`range start end` increments by one from `start` up to but excluding `end`.
`(args)` iterates over the program's command-line arguments as strings,
excluding the executable name. Each call to `items`, `range`, or `args`
creates an independent iterator. With `maindo --run`, put the program
arguments after `--`, for example
`bin/maindo --run program.maindo -- --flag "two words"`.

```maindo
for (items ["first" "second"]) (lambda value { echo value })
for (range 0 3) (lambda index { echo index })
arguments := into-list (args)
```

`for iterator action` calls the action once per item and returns `nothing`.
`into-list iterator` consumes the remaining items into a list in order.
An item of `nothing` ends iteration. Values such as `false`, `0`, and
the empty string are passed through.

## References and eval

`shared` and `unique` allocate an object. Copying a shared reference shares
ownership. Use `move` on a binding to transfer a unique reference and leave
`nothing` behind. `weak` observes a shared reference without owning it.
`lock` returns a shared reference while the object lives and `nothing` when
it expires. Use `@ ref` to read an owning reference and `@= ref value` to
replace its contents. The same operations are available as `read-ref` and
`write-ref`.

Quote with `'form` to retain syntax as an `Object`. `read` parses text into
syntax. `eval` also accepts code text or lists built from syntax and data.
Dynamic eval uses the active lexical bindings and top-level command and function
definitions. It compiles another LLVM IR module with Clang, loads the shared
object, runs the entry point, and prints its result into a private stream that
is decoded back to an `Object`. Program output still goes to stdout. References
and callables cannot cross that result stream.

Dynamic eval is enabled by default. Generated binaries carry the compiler and
reader and require `clang++` on PATH for dynamic compilation, or a driver path
in `MAINDO_CLANG`. Use `--no-eval` to omit the runtime compiler. Dynamic
`eval` and `read` become compile errors. Inlined command arguments still work.

C++ hosts can include `evaluator.hpp` and call
`maindo::eval(std::string_view("(+ 20 22)"))`, which returns an `Object` holding
`Number{42}`. Link the host with `compiler.o`, `lowering.o`, `evaluator.o`,
`reader.o`, `libraries.o`, `diagnostics.o`, `primitives.o`, `serialization.o`, and `runtime.o` from `.maindocache/build`, using `-rdynamic -ldl` so
dynamically compiled modules can resolve the runtime functions.
