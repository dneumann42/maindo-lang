## Declare a command line

The bundled `std.Cligen` module builds a parser from `flag`, `option`, and
`operand` declarations inside a `command-line` block. Flags take no value,
options consume the following argument, and operands are filled in order.
Each declaration names a field in the result's `values` record. Unset
fields contain `nothing`. The `rest` list contains arguments after `--`.

```maindo
require std
import std.Cligen

parser := command-line {
    flag "verbose" ["--verbose" "-v"] "Print progress"
    option "output" ["--output" "-o"] "FILE" "Save results to FILE"
    operand "source" "PATH" "Input file"
}

result := parse-args parser ["-v" "-o" "result.txt" "input.txt" "--" "--extra"]
assert result.values.verbose
assert (= result.values.output "result.txt")
assert (= result.values.source "input.txt")
assert (= result.rest ["--extra"])
assert (parse-args parser ["-h"]).values.help
```

Pass the parser and a synopsis to `usage` to generate help text from the
same declarations. Cligen adds `--help` and `-h` to every parser and sets
`result.values.help` when either flag is present.

### Parsing a live command line

Use `into-list (args)` to feed the application arguments to the parser.
A help request can print usage without requiring operands. Validate any
required values yourself. Cligen raises errors for unknown options,
missing option values, and surplus operands before `--`.

<!-- example: {"args": ["-n", "Ada", "world", "--", "extra"], "stdout": "Ada greets world with [\"extra\"]"} -->
```maindo
require std
import std.Cligen

parser := command-line {
    option "name" ["--name" "-n"] "NAME" "Name of the speaker"
    operand "target" "TARGET" "Who receives the greeting"
}
fun greet arguments {
    parsed := parse-args parser arguments
    when parsed.values.help {
        print (usage parser "greet [OPTIONS] TARGET")
        ^ nothing
    }
    target := or parsed.values.target (fail "TARGET is required")
    echo (or parsed.values.name "Someone") " greets " target " with " parsed.rest
}
greet (into-list (args))
```
