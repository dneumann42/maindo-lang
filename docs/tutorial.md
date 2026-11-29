---
title: The Maindo language
description: A practical guide to writing and running Maindo programs.
lang: en
---

Maindo uses prefix calls such as `+ 20 22` and groups statements with braces.
This guide introduces the language through runnable examples. Each Maindo
block is a separate program unless it names files that go together.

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

## Calls, values, and bindings

Write the command or function name first, followed by space-separated
arguments. A line normally ends the call. Parenthesize a call to use its
result as an argument. For a zero-argument call used as an expression, write
`(name)`. A bare name fetches a value. Bare function names can be passed as values.
For example, `callback := read-line` stores the function and `(callback)`
calls it.

Numbers, double-quoted strings, `true`, `false`, and `nothing` are values.
Only `false` and `nothing` are false in conditions. A semicolon starts a
comment. A backslash immediately before a newline continues the line. Commas can separate
forms on the same line. Braces group forms into a block that returns its
last value. An empty block returns `nothing`. Use `name := expression` to
bind a value or replace an existing binding. An assignment itself returns
`nothing`. A new local binding inside a block is visible within that block.

```maindo
total := + 40 1
total := + total 1            ; Change an existing binding.
echo "Total: " total          ; Total: 42
echo "Built from " \
    (+ 20 22)                 ; Built from 42

value := { first := 40, + first 2 }
assert (= value 42)
assert (= (do 1 2 42) 42)     ; do explicitly sequences expressions.
assert (= nothing nothing)
```

Use the arithmetic and comparison operators in prefix position. The
parenthesized postfix form of `=` also marks named arguments and defaults
in function signatures and calls. Use prefix equality when passing a
comparison as a function argument.

```maindo
assert (= (+ 20 22) 42)
assert (= (- 50 8) 42)
assert (= (* 6 7) 42)
assert (= (/ 84 2) 42)
assert (< 41 42)
assert (> 42 41)
assert (not false)
```

## Lists, records, and text

Square brackets and `list` both construct lists. Indices start at zero.
`append` returns a list with one extra item, and `length` counts list
items, string bytes, or the children of a syntax form. Out-of-range indices and missing record
keys raise errors. A record takes a list of entries. Each `key = value` is
a two-element tuple. A bare name on the left becomes a symbol key. To
compute a key from a binding, use an expression such as `(symbol name)`.
Unpaired entries use their zero-based position in the input list as the
key. If a key occurs more than once, the last entry wins.

The dot form uses a literal symbol key. The bracket form evaluates its
index or key expression. A string, a symbol with the same text, and quoted
syntax are distinct values.

```maindo
numbers := list 20 21
assert (= numbers [20 21])
more := append numbers 22
assert (= (length more) 3)
assert (= more.[0] 20)
assert (= more.[2] 22)

person := record [name = "Ada", age = 42]
key := symbol "age"
assert (= person.name "Ada")
assert (= person.[key] 42)
```

Numbers use double-precision floating point. Number literals accept an
optional sign and decimal fraction, as in `-3.5`. Use `number` to parse finite
numbers from strings, including scientific notation such as `"1e3"`. It returns `nothing`
if parsing fails. `symbol` makes a symbol from a string. `byte` makes a
single-byte string from an integer from 0 through 255. `join-text`
concatenates two strings. `interpolate` evaluates its arguments and
concatenates their text, and `\(form)` embeds an expression in a string.

`to-text` leaves a string's contents as-is. `to-source` adds the quotes
and escapes needed to represent it as Maindo source. Both can format values
such as numbers and lists. Formatting raises an error for values without a standalone source
representation, including live references, functions, classes, generics,
and structs. This also applies when one of these values occurs inside a
list or record being formatted.

```maindo
assert (= (number "42") 42)
assert (= (number "unknown") nothing)
assert (= (length "Ada") 3)
assert (= (byte 65) "A")
assert (= (join-text "Ma" "indo") "Maindo")
assert (= (interpolate "Answer: " 42) "Answer: 42")
assert (= "Answer: \(+ 20 22)" "Answer: 42")
assert (= (to-text "Ada") "Ada")
assert (= (to-source "Ada") "\"Ada\"")
```

## Types and inference

Maindo infers types from literals, bindings, procedure bodies, and calls.
For example, `- value 1` constrains `value` to a number. A procedure that
returns its argument can be called at different types. Inference also
tracks list elements and functions passed as arguments.

<!-- example: {"no_eval": true} -->
```maindo
fun identity value { value }
fun apply-one operation value { operation value }
fun decrement value { - value 1 }

assert (= (apply-one identity "Maindo") "Maindo")
assert (= (decrement (apply-one identity 43)) 42)
```

A type is written with a capitalized name. `Number` is a type value and
`List.[Number]` describes a list of numbers. Nest type applications as
in `List.[List.[Number]]`. Write a tag as a separate term right after a
binding or parameter name, as in `values List.[Number]`. A tag on the
first form of a procedure body constrains its return value, including
explicit returns. A tagged binding keeps its declared type across
assignments.

<!-- example: {"no_eval": true} -->
```maindo
fun first values List.[Number] { Number
    values.[0]
}
numbers List.[Number] := [42 43]
result Number := (first numbers)
assert (= result 42)
assert (= (to-text List.[Number]) "List.[Number]")
```

Because a capitalized name is a type, commands and functions always
start with a lowercase letter.

The compiler rejects known mismatches before emitting code. At dynamic
boundaries, explicit annotations are checked when the program runs.
`Any` accepts any value. `List` accepts lists without constraining
their elements. A class type uses the class's declared name, and a
derived class also satisfies its capability types.

## Structs, classes, and generic calls

Every value has a class. `class-of value` returns that class, and
`class-name class-value` returns its name as text. For example, the class of
`1` is named `number`. The reference classes are named `shared-reference`,
`unique-reference`, and `weak-reference`.

A struct combines a class with a record of fields. Read its fields with
dot access or an index, just as with a record. Struct equality compares
class identity and field contents. Two separately created classes are
distinct even if their names and methods match.

A generic is a function whose implementation is selected when you call
it. The first argument is the receiver. Maindo looks at its class to select
a function, called a method, and passes all the original arguments to it.

<!-- example: {"no_eval": true} -->
```maindo
magnitude := generic "magnitude" 1
measurable := class Measurable [] { amount }
quantity := class Quantity [measurable] {}

method magnitude measurable self { self.amount }
method + quantity self increment { + (magnitude self) increment }

value := struct quantity (record [amount = 40])

assert (= (class-of value) quantity)
assert (= (class-name (class-capabilities (class-of 1)).[0]) "algebraic")
assert (= (class-name (class-of value)) "Quantity")
assert (= value.amount 40)
assert (= value.[(symbol "amount")] 40)
assert (supports value magnitude)
assert (supports value +)
assert (not (supports 1 magnitude))
assert (= (magnitude value) 40)
assert (= (+ value 2) 42)
assert (= (+ 1 2) 3)
```

- `generic name arity` creates a callable generic with its own identity.
  Its arity is a positive integer and includes the receiver. Pass arguments
  by position. Two generics with the same name are separate operations.
- `class Name capabilities { field, ... }` declares a class and its
  fields. Write the class and field names as bare symbols — the class
  name is capitalized because it is a type. Separate fields with commas
  or newlines. Instances can also use fields declared by the class's
  capabilities. A field may carry a tag, such as `amount Number`.
- `method generic class receiver arguments... { ... }` defines a method
  outside the class. Pass the class value and name the receiver as the
  first parameter. A later definition for the same generic and class
  replaces its previous method.
- `make-class name capabilities methods` is the lower-level constructor
  for a class with an unrestricted set of fields. It takes a string name
  and two lists. Use `method-entry generic function` to build entries for
  its method list.

A method can specialize on more than the receiver. Use tagged parameters
in a standalone `method` declaration. An untagged parameter in that form
is a wildcard for dispatch. The method whose signature is at least as
specific at every position and more specific at one position wins.
Incomparable best matches are ambiguous. An empty list satisfies
every element constraint, so unrelated list specializers can be ambiguous
on an empty list. A receiver-only method can serve as a fallback.

<!-- example: {"no_eval": true} -->
```maindo
choose := generic "choose" 2

method choose left Number right Number { + left right }
method choose left Number right String { right }
method choose left List.[Number] right Number { + left.[0] right }
method choose left Any right { nothing }

assert (= (choose 40 2) 42)
assert (= (choose 40 "text") "text")
assert (= (choose [40] 2) 42)
assert (= (choose true 2) nothing)
```

For receiver-only dispatch, Maindo checks the receiver's own class first. If the class has no method,
Maindo searches its capability classes. It checks each capability and
that capability's own capabilities before continuing to the next one.
The first matching method wins. `class-capabilities` lists a class's direct
capabilities.

`supports value generic` checks whether a method accepts the receiver.
Supply the remaining arguments in a generic call to resolve the method. A class can provide a generic directly without adopting a
specific capability class. A call with no matching method reports the
generic and receiver class names.

The `number` class gets `+` from its `algebraic` capability. The built-in
method adds two numbers. A custom method can accept other operands.
`-`, `*`, `/`, and `<` are numeric operations with fixed implementations.

A callable stored in a record or struct field is also callable with dot
notation. `value.action x` fetches the field and passes `value` as the first
argument. Generic calls such as `(magnitude value)` use class methods and
do not look up a field named `magnitude`.

## Control flow

`when condition { ... }` returns the block's value when the condition is
true and `nothing` otherwise. `if`
evaluates only the selected branch and returns its value. If its condition
is false and the `else` branch is omitted, it returns `nothing`. `while`
checks its condition before each iteration and returns `nothing` on normal
completion.

`cond` checks the clauses in a block from top to bottom and returns the
body of the first truthy clause. If no clause matches, it returns `nothing`.
Use `true = body` as a fallback.

```maindo
name := "Ada"
reply := cond {
    (= name "Ada") = "Hello, Ada!"
    (= name "") = "Who are you?"
    true = "Hello!"
}
```

`and` stops at the first false value, and `or` stops at the first true
value. Each returns the value that caused it to stop, or the last value it
evaluated. With no arguments, `(and)` returns `true` and `(or)` returns
`false`. `assert` raises an error on a false value. `fail message`
raises an error with the given text.

`raise value` raises any Maindo value. `try` evaluates an expression or
block and returns its result if it completes normally. When a value is raised, the nearest
enclosing `catch` binds the original value and returns the handler's result.
`fail` raises its message as a string. A handler can use `raise` again to
pass a value to an outer handler. Use `error-details error` to get the
message, source window, and stack trace as a string. It returns `nothing`
for a value without a recorded error. The command-line runner prints the
same information for uncaught errors. Direct runtime errors such as an
out-of-range index are reported by the runtime and propagate past `catch`.
Dynamic `eval` reports those errors as catchable values.

```maindo
result := try {
    raise ('value-error = "Expected a name")
} catch error {
    error.[1]
}
assert (= result "Expected a name")
```

```maindo
count := 0
while (< count 3) {
    count := + count 1
}
when (= count 3) { echo "Counted to three" }
assert (= (if (> count 2) "many" else "few") "many")
assert (= (if false "skipped") nothing)
assert (= (and true 42) 42)
assert (= (and false (fail "skipped")) false)
assert (= (or nothing "fallback") "fallback")
assert (= (or "found" (fail "skipped")) "found")
assert (and)
assert (not (or))
```

To see an intentional error, run this as a separate program. It exits with a
nonzero status and reports `maindo: missing input`.

<!-- example: {"error": "maindo: missing input"} -->
```maindo
fail "missing input"
```

## Functions and closures

Define a named function with `fun` at file scope. Its arguments are evaluated
once, from left to right. The body returns its last value or an explicit
`^ expression`, which is shorthand for `return expression`.

Write `(parameter = expression)` for a default. At the call site, positional
arguments bind the leading parameters and named arguments fill the remaining
parameter positions in any order. A required parameter can be supplied by name. Omitted
defaults are evaluated in parameter order and can use earlier parameters.

```maindo
fun price base (fee = 2) (total = (+ base fee)) {
    when (< base 0) { ^ nothing }
    return total
}

assert (= (price 40) 42)
assert (= (price 39 (total = 42) (fee = 3)) 42)
assert (= (price (base = 40)) 42)
assert (= (price -1) nothing)

fun make-adder amount {
    lambda value { + amount value }
}
add-two := make-adder 2
assert (= (add-two 40) 42)
```

`lambda` creates a callable and captures used local values by value. Capturing
a shared reference copies its handle, so the closure can observe later
updates to the same cell. Named functions receive local inputs through their
parameters and can also refer to file-level bindings. A lambda captures
enclosing local names used in its code. A local name appearing only inside a
string passed to `eval` does not cause a capture.

## Commands and syntax

A `command` receives syntax at expansion time. A command with one parameter
gets a list of all argument forms. With multiple parameters, it gets one
form per parameter. A zero-parameter command takes no arguments. Use `eval` to splice an argument into the expansion
using the caller's bindings. Evaluating the same form twice runs it twice.
Bind the result if you need to reuse it. `each-syntax` expands its body
once per form in a command syntax list or block.

```maindo
command unless condition action {
    when (not (eval condition)) { eval action }
}

command sum forms {
    result := 0
    each-syntax forms form {
        result := + result (eval form)
    }
    result
}

value := 40
unless false { echo (sum value 1 1) }  ; 42
```

Use `'form` or `quote form` to keep syntax as data. `read` parses a string
as a program and returns its syntax without running it. `eval` executes
syntax, source text, a symbol used as a name, or a list that can be
converted to a call. Other values pass through unchanged. Dynamic
evaluation can use the bindings available at the call. It requires the
runtime compiler, which is included by default. Command argument expansion
also works with `--no-eval`.

Dynamic `eval` raises a `('syntax-error = message)` tuple if the source
cannot be parsed and a `('runtime-error = message)` tuple if the code
cannot be compiled or run. Invalid input to `read` also raises a tuple whose
first element is `'syntax-error`. Values raised explicitly by the evaluated
code reach the handler unchanged.

```maindo
base := 40
quoted := '(+ base 2)
explicit := quote (+ base 2)
assert (= quoted explicit)
assert (= (eval quoted) 42)
assert (= (eval (read "(+ base 2)")) 42)
assert (= (eval "(+ base 2)") 42)
assert (= (eval (list '+ base 2)) 42)
callback := eval "lambda value { + value 2 }"
assert (= (callback 40) 42)
```

Evaluated code runs in the same process and can modify reachable state.
Functions, references, and structs returned by `eval` remain usable.
See [How evaluation works](eval.md) for details.

## Iterators and command-line arguments

An iterator is a zero-argument function that returns one item per call.
`nothing` ends iteration. `items` reads from a list. `range start end`
adds one at each step and excludes `end`. `for iterator action` calls the
action for each item. `into-list iterator` consumes the remaining items
and returns them in order.

```maindo
for (items ["first" "second"]) (lambda item { echo item })
next := range 0 4
assert (= (next) 0)
assert (= (into-list next) [1 2 3])
assert (= (into-list next) [])
assert (= (into-list (items [false 0 "" nothing 99])) [false 0 ""])
```

`(args)` creates a fresh iterator over the program arguments as strings,
excluding the executable name. Save this block as `arguments.maindo`.
The underlying `(program-arguments)` primitive returns the same arguments
as a list.

<!-- example: {"args": ["--flag", "two words", ""], "stdout": "[\"--flag\" \"two words\" \"\"]"} -->
```maindo
arguments := into-list (args)
assert (= arguments (program-arguments))
echo arguments
```

```sh
bin/maindo --run arguments.maindo -- --flag "two words" ""
# ["--flag" "two words" ""]
```

## Shared and unique references

Use `shared value` to create a mutable cell with copyable owners. `@ ref`
or `read-ref ref` reads a copy of its contents. `@= ref value` or
`write-ref ref value` replaces the contents. All shared owners see the
same updates.

`weak` observes a shared cell without owning it. `lock` returns a strong
reference if the cell is alive, or `nothing` after its last strong owner
is dropped.

```maindo
counter := shared 40
alias := counter
observer := weak counter
@= alias (+ (@ counter) 2)
assert (= (read-ref counter) 42)
counter := nothing
assert (= (@ (lock observer)) 42)
alias := nothing
assert (= (lock observer) nothing)
```

Use `unique value` when a cell has one owner. Maindo rejects a copy of a
live unique reference at runtime. Use `move` on a binding to transfer
ownership and leave `nothing` in the old binding. Scope exit and replacement
release owned values. Shared reference counting cannot reclaim a strong
cycle, so use weak references for links that should not own their target.

```maindo
fun update cell {
    write-ref cell (+ (@ cell) 2)
    move cell
}

original := unique 40
result := update (move original)
assert (= original nothing)
assert (= (@ result) 42)
result := nothing
```

## Input and output

`print` writes its arguments without adding a separator or newline.
`echo` adds a newline. The lower-level `write` takes a single string.

```maindo
write "start "
print "value=" 42
echo " done"                  ; start value=42 done
```

The standard library's `Term` module writes ANSI escape sequences.
`(clear-screen)` clears the screen and moves the cursor home.

```maindo
require std
use std.Term import [clear-screen]
(clear-screen)
echo "Ready"
```

`Term.move-cursor row column` uses one-based coordinates. The module also
provides `clear-line`, `hide-cursor`, `show-cursor`, and `reset-style`.
`Term.ansi sequence` returns a string prefixed with the ANSI control
sequence introducer.

`read-line "Name: "` displays a prompt and returns the input as a string
without its newline. Press Ctrl+C to cancel the read and return `nothing`.
`(read-line)` and `stream-read stdin` read without a prompt. All three
return `nothing` at end of input. `stream-write stdout text` writes a string
to standard output.

Save the next block as `input.maindo` and run
`printf 'first\nsecond\n' | bin/maindo --run input.maindo`.

<!-- example: {"stdin": "first\nsecond\n", "stdout": "first / second"} -->
```maindo
first := (read-line)
second := stream-read stdin
stream-write stdout "\(first) / \(second)\n"   ; first / second
assert (= (read-line) nothing)
```

`open-string-stream` reads from a string and appends writes to it.
`open-file-stream path mode` opens a file for reading (`"r"`), truncating
writes (`"w"`), or appending (`"a"`). The stream keeps its file open while
owners remain. Both `stream-write output text` and `output.write text`
send text to a stream. Run the file examples in a scratch directory. They
create or truncate the named output files there.

```maindo
buffer := open-string-stream "first\n"
stream-write buffer "second\n"
assert (= (stream-read buffer) "first")
assert (= (stream-read buffer) "second")
assert (= (stream-read buffer) nothing)

output := open-file-stream "tutorial-output.txt" "w"
output.write "first\n"
output := nothing
output := open-file-stream "tutorial-output.txt" "a"
stream-write output "second\n"
output := nothing
input := open-file-stream "tutorial-output.txt" "r"
assert (= (stream-read input) "first")
assert (= (stream-read input) "second")
```

Use `stream` directly to adapt a zero-argument read operation and a
one-argument write operation. The lower-level `string-stream-operations`
and `file-stream-operations` each return a list with the read callable at
index zero and the write callable at index one.

```maindo
custom := stream (lambda { "ready" }) (lambda text { print text })
assert (= (stream-read custom) "ready")
stream-write custom "custom\n"

string-ops := string-stream-operations "hello\n"
read-string := string-ops.[0]
assert (= (read-string) "hello")

file-ops := file-stream-operations "tutorial-raw.txt" "w"
write-file := file-ops.[1]
write-file "raw operations\n"
```

## Modules and libraries

When compiling a file, Maindo reads the `.maindo` files in the same
directory as modules of the current library. A module's name comes from
its filename stem. An initial lowercase ASCII letter is capitalized. `export` selects
public definitions. Without an export list, all top-level definitions
and bindings are public. `include module` makes a sibling module's public
names available in the including module and re-exports them. An explicit
export list can select among local and included names.

Maindo automatically loads `maindo.Base`. Its exports, including
`if`, `echo`, and `range`, are available by name or through `maindo.Base`.
The bundled standard library is available with `require std`.

Each imported module's top-level statements run once per program. Functions
and commands can refer to later definitions. A top-level value must be
initialized before another expression reads it. A module used as a value
produces a record of its current exports. Calling a function through that
module record passes only the arguments given in the call.

Save these next two blocks in the same directory. In `numbers.maindo`,
define and export two functions.

<!-- example: {"fixture": "numbers.maindo"} -->
```maindo
export [double twice-plus-two]
fun double value { * value 2 }
fun twice-plus-two value { + (double value) 2 }
```

In `main.maindo`, use qualified names, unqualified imports, and aliases.
Run `bin/maindo --run path/to/main.maindo`.

<!-- example: {"files": ["numbers.maindo"]} -->
```maindo
use numbers
import numbers
import numbers as n
use numbers as math
use numbers import [twice-plus-two]

assert (= (numbers.double 21) 42)
assert (= (double 21) 42)
assert (= (n.double 21) 42)
assert (= (math.double 21) 42)
assert (= (twice-plus-two 20) 42)
assert (= (Numbers.double 21) 42)

module-value := eval "numbers"
assert (= (module-value.double 21) 42)
```

To share `numbers.maindo` across projects, install it as
`~/.local/maindo/tutorialTools/numbers.maindo`. In another project,
`require tutorialTools as tools` loads the library under the name
`tools`. Then `use tools.Numbers import [double]` makes `double` available
without qualification. A library can also be a single installed file named
`~/.local/maindo/tutorialTools.maindo`.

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

## Run another program

`exec` runs one command from a block. Bare words and string literals become
arguments directly. Parenthesized Maindo expressions can supply strings.
The child process inherits standard input and the environment. Maindo
captures standard output and standard error. A successful command returns
its standard output as a string. Any nonempty standard error is raised as a
string, even if the process exits successfully. With empty standard error,
a nonzero exit status raises a message that includes the status.

```maindo
name := "Ada"
result := exec { printf "%s" (join-text "Hello, " name) }
assert (= result "Hello, Ada")
```

The command runs directly. Shell syntax is interpreted only when a shell
is the program being run.

## Put it together

Save this as `sum.maindo`. It parses every command-line argument as a number,
uses a shared cell to accumulate the sum from inside a closure, and reports
invalid input with the original argument text.

<!-- example: {"args": ["10", "20", "12"], "stdout": "Sum: 42", "no_eval": true} -->
```maindo
total := shared 0
for (args) (lambda text {
    value := number text
    when (= value nothing) { fail "expected a number, got \(text)" }
    @= total (+ (@ total) value)
})
echo "Sum: \(@ total)"
```

```sh
bin/maindo --run --no-eval sum.maindo -- 10 20 12
# Sum: 42
```
