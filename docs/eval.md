---
title: How evaluation works
description: Command expansion, runtime evaluation, and how to choose between them.
lang: en
---

Maindo uses `eval` in two situations. A command can ask the compiler to
insert an argument's code where it is needed. A running program can also
parse or execute code that becomes available at runtime.

## Evaluating a command argument

A command receives argument syntax during compilation. With one
parameter, it receives a list of all arguments. In this example,
`arguments.[0]` is the syntax for `+ base 2`. The compiler inserts that
expression at the `eval` call and resolves `base` at the original call site.

<!-- example: {"no_eval": true} -->
```maindo
command evaluate-first arguments {
    eval arguments.[0]
}
base := 40
assert (= (evaluate-first (+ base 2)) 42)
```

The expression still runs at runtime. You can compile this program with
`--no-eval` because the compiler already has the argument syntax.
If a command evaluates the same argument twice, its effects can happen
twice. Assign the result to a local name when you need it more than once.
The command's own local names do not change how the caller's names resolve.

## Evaluating code at runtime

Outside command expansion, `eval` accepts several forms of input.

| Input | What happens |
| --- | --- |
| Source string | The reader parses it as a program. |
| Syntax from quoting or `read` | The compiler uses the parsed syntax. |
| Symbol | The compiler treats it as a name. |
| List | The compiler converts it to a syntax form. Its elements must be convertible to syntax. |
| Other value | `eval` returns it unchanged. |

`read` accepts a string and returns parsed program syntax without running
it. A string can contain multiple statements. When `eval` runs a program,
its result is the last value unless the code returns earlier. Output
written by the code still goes to standard output.

<!-- example: {"stdout": "first"} -->
```maindo
code := read "echo \"first\"\n+ 20 22"
assert (= (eval code) 42)
```

Evaluated code can access local bindings available at the call and
definitions from the active module. It can also update an existing local
binding. A new binding defined inside the evaluated program is local to
that evaluation.

```maindo
fun update value {
    eval "value := + value 2"
    value
}

assert (= (update 40) 42)
```

The code runs in the same process, with access to Maindo's usual
operations, including file access and process execution.

## Environments

`eval` accepts an optional second argument: an environment holding extra
name bindings. Create one with `make-environment`, add entries with
`environment-define`, and list the names with `environment-names`. The
environment's bindings are generated at the top of the compiled program,
so evaluated code can read and assign them like any other name.

```maindo
environment := (make-environment)
environment-define environment "base" 40
assert (= (eval "+ base 2" environment) 42)
```

Definitions and assignments at the top level of evaluated code are
written back to the environment, so a series of evaluations can build on
each other. This is how the repl keeps your definitions between lines.

```maindo
environment := (make-environment)
eval "counter := 40" environment
assert (= (eval "+ counter 2" environment) 42)
```

Local names at the call shadow same-named environment entries, and
environment names shadow module definitions. `environment-define` and
the write-back of evaluated code store copies, so unique references stay
out of the environment. `environment-names` returns the current keys.

```maindo
environment := (make-environment)
environment-define environment "value" 40
value := 22
assert (= (eval "value" environment) 40)
fun shadow value { eval "value" environment }
assert (= (shadow 22) 22)
assert (= (environment-names environment) [(symbol "value")])
```

## Values and errors

The result is returned directly to the caller. It can contain a live
function, reference, class, generic, or struct. Returning a shared
reference preserves its connection to the same mutable value.

```maindo
cell := shared 40
alias := eval "cell"
callback := eval "lambda value { + value 2 }"
write-ref alias (callback (@ cell))
assert (= (@ cell) 42)
```

If source cannot be parsed, dynamic `eval` raises a two-element tuple
beginning with `'syntax-error`. If the parsed program cannot be compiled or
a native runtime error occurs, it raises a tuple beginning with
`'runtime-error`. The second item is the message. An explicit `raise` or
`fail` in evaluated code reaches `catch` with its original value.

```maindo
result := try { eval "missing-name" } catch error { error }
assert (= result.[0] 'runtime-error)
assert (= result.[1] "unknown name: missing-name")
```

## Compiler and troubleshooting

Dynamic evaluation compiles a new LLVM IR module, asks `clang++` to build a
shared library, and loads that library in the running process. Set
`MAINDO_CLANG` to choose the Clang driver. Use a function or a command
when the same code is known before execution, since repeated dynamic
evaluation repeats the compilation.

Use `bin/maindo --ast file.maindo` to inspect the parser's result. Use
`--emit-ir path` to save the program's LLVM IR and `--keep-ir` to retain
temporary IR, including dynamically generated IR, under `.maindocache`.
`error-details` returns the source location and trace for a caught value
with attached diagnostics.

## Checking compiler compatibility

Build the compiler with `make`, then run the compatibility suite from the
repository root. Pass the rebuilt compiler's executable in place of
`bin/maindo` to compare it with the frozen reference.

```sh
python3 tests/compatibility_tests/run.py bin/maindo
```

The runner reports progress as cases finish and compares stdout, stderr, and
exit status. Selected cases also check generated IR, output files, and cache
cleanup. The snapshots cover the recorded cases. Use `make test` for the C++
API and compiler tests, and `make docs-check` to run the examples in these
articles.

## Inspecting caught diagnostics

`catch` binds the original value from `raise`. The lower-level staged
`catch-raised` form takes caller syntax for the body, binding, and handler.
The prelude uses it to implement `try`. Re-raising the caught value
preserves its original source window. To catch a native error such as an
invalid index as a value, execute the failing code through dynamic `eval`.

```maindo
fun origin { raise 42 }
caught := try { (origin) } catch value { value }
report := error-details caught
later := try { raise caught } catch value { error-details value }
assert (= caught 42)
assert (= report later)
assert (starts-with report "raised 42")

bad-index := try { eval "[].[1]" } catch value { value }
assert (= bad-index.[0] 'runtime-error)
assert (error-details bad-index)
```

## Embedding Maindo in C++

Include `evaluator.hpp` to evaluate source, a parsed `Node`, or an
`Object`. Include `reader.hpp` for `Read`, which accepts source text or
a `Reader`. A custom `Reader` can supply a postfix-command registry and
collect source parts. Link the objects in `.maindocache/build` with
`-rdynamic -ldl`, excluding `main.o` and `program_entry.o`.

```cpp
#include "evaluator.hpp"
#include "reader.hpp"

#include <iostream>

int main()
{
    const auto syntax = Read("+ 20 22", "<embedded>");
    const auto result = maindo::eval(syntax);
    if (const auto *number = result.get_if<Number>())
        std::cout << number->value << '\n';
}
```

Use `compile_ir` to emit IR from a parsed node, `compile_source` to
compile a string with a diagnostic filename, or `compile_file` to
compile a file with module loading. Each accepts an evaluation flag.
`finish_build` handles IR export, linking, and optional execution.
