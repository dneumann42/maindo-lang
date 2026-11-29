## Compiler tools and REPL

Run `bin/maindo` without arguments to start the REPL. `--repl` and `-i`
also start it. Enter one expression or definition per line. The REPL prints
each result, keeps bindings between lines, and lets you continue after an
error. Enter `q`, `quit`, or end of input to leave.

```text
>> total := 40
nothing
>> + total 2
42
>> quit
```

| Task | Command |
| --- | --- |
| List options | `bin/maindo --help` or `bin/maindo -h` |
| Run a program | `bin/maindo --run main.maindo -- one "two words"` |
| Save a native executable | `bin/maindo --build main.maindo -o app` |
| Build to the default executable name | `bin/maindo -b main.maindo` creates `a.out` |
| Read source from stdin | `printf 'echo 42\n' \| bin/maindo -r -` |
| Print the parsed syntax | `bin/maindo --ast main.maindo` |
| Write LLVM IR to a file | `bin/maindo --emit-ir main.ll main.maindo` |
| Write LLVM IR to stdout | `bin/maindo --emit-ir - main.maindo` |
| Retain build intermediates | `bin/maindo -r --keep-ir main.maindo` |
| Omit runtime evaluation support | `bin/maindo -b --no-eval main.maindo` |

`-r` is short for `--run`. Use a source file if the program also needs stdin.
`-o` can save the executable while running it, and `--emit-ir FILE` can
export IR during the same invocation. Use distinct paths for the binary
and IR. The compiler normally cleans up temporary build products.
`--keep-ir` leaves the program IR and any generated evaluation IR in the
project's `.maindocache`. Set `MAINDO_CLANG` to choose the runtime Clang driver.

### Formatting Maindo source

Use `bin/maindo --format main.maindo` to print formatted source. Omit the
path or give `-` to read from stdin. The formatter retains comments,
targets 79 columns, indents by four spaces, and aligns runs of `:=` and
`=` forms. It uses commas for compact forms and backslash continuations
when breaking long forms. If a literal, token, or comment is too wide
to split, its line can exceed the target width.

The formatter is itself a Maindo module. `format-source-with` accepts a
record of rules. The `compact` callback decides which forms can share a
line, and the `align` callback returns an operator's column or `nothing`.
`compact-width` and `align-width` limit those layouts. The formatter
checks that its output parses to the same syntax as the input.

```maindo
use maindo.Format import [format-source format-source-with]

raw := "fun greet who {\necho \"Hello, \" who\n}\n"
rules := record [
    width = 26
    indent = 2
    compact-width = 0
    compact = (lambda part { false })
    align-width = 0
    align = (lambda part { nothing })
    remove-parens = false
]
custom := format-source-with raw "<example>" rules
assert (= custom "fun greet who {\n  echo \"Hello, \" who\n}\n")
assert (same-source-syntax raw custom)
assert (same-source-syntax raw (format-source raw "<example>"))
print custom
```

The bundled Emacs mode highlights and indents Maindo source and formats
buffers on save. Use `M-x maindo-format-buffer` to format explicitly,
`maindo-executable` to select the formatter binary, and
`maindo-format-on-save` to control formatting on save. Customize
`maindo-indent-offset` and `maindo-type-face` for editor appearance.
