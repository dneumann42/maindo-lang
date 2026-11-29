# Maindo language tutorial

Maindo programs are sequences of calls, assignments, and definitions. Start
with a small command-line program, then learn how to use functions, write
commands that control evaluation, and compose modules. Each Maindo block is
a separate program unless the text names files that go together.

## Build and run your first program

Run `make` from the repository root. Save this as `hello.maindo`.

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
program IR, or `--ast` to inspect what the reader parsed. Add
`--no-eval` when the program needs no dynamic parsing or evaluation.

## Calls, values, and bindings

Write the command or function name first, followed by space-separated
arguments. A line normally ends the call. Parenthesize a call to use its
result as an argument. For a zero-argument call used as an expression, write
`(name)`. A bare name fetches the value stored under that name.

Numbers, double-quoted strings, `true`, `false`, and `nothing` are values.
Only `false` and `nothing` are false in conditions. A semicolon starts a
comment. A trailing backslash continues a line, and commas can separate
forms on the same line. Braces group forms into a block that returns its
last value.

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
items, string bytes, or the children of a syntax form. Use `::` to
associate record keys with values. The dot form takes a literal field name,
while the bracket form evaluates the index or key expression.

```maindo
numbers := list 20 21
assert (= numbers [20 21])
more := append numbers 22
assert (= (length more) 3)
assert (= more.[0] 20)
assert (= more.[2] 22)

person := record [name :: "Ada", age :: 42]
key := symbol "age"
assert (= person.name "Ada")
assert (= person.[key] 42)
```

Use `number` to parse finite numbers from strings. It returns `nothing`
if parsing fails. `symbol` makes a symbol from a string. `byte` makes a
single-byte string from an integer from 0 through 255. `join-text`
concatenates two strings. `interpolate` evaluates its arguments and
concatenates their text, and `\(form)` embeds an expression in a string.

`to-text` leaves a string's contents as-is. `to-source` adds the quotes
and escapes needed to represent it as Maindo source. Both can format values
such as numbers and lists. Live references and callables have no standalone
source representation.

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

## Control flow

`when condition { ... }` runs a block when its condition is true. `if`
evaluates only the selected branch and returns its value. If its condition
is false and the `else` branch is omitted, it returns `nothing`. `while`
checks its condition before each iteration.

`cond` checks the clauses in a block from top to bottom and returns the
body of the first truthy clause. If no clause matches, it returns `nothing`.
Use `true :: body` as a fallback.

```maindo
name := "Ada"
reply := cond {
    (= name "Ada") :: "Hello, Ada!"
    (= name "") :: "Who are you?"
    true :: "Hello!"
}
```

`and` stops at the first false value, and `or` stops at the first true
value. Each returns the value that caused it to stop, or the last value it
evaluated. With no arguments, `(and)` returns `true` and `(or)` returns
`false`. `assert` raises an error on a false value. `fail message`
raises an error with the given text.

`raise value` raises any Maindo value. `try` runs its first block and returns
its result if it completes normally. When a value is raised, the nearest
enclosing `catch` binds the original value and returns the handler's result.
`fail` raises its message as a string. A handler can use `raise` again to
pass a value to an outer handler. Use `error-details error` to get the
message, source window, and stack trace as a string. It returns `nothing`
for a value without a recorded error. The command-line runner prints the
same information for uncaught errors.

```maindo
result := try {
    raise ('value-error :: "Expected a name")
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

```maindo
fail "missing input"
```

## Functions and closures

Define a named function with `fun` at file scope. Its arguments are evaluated
once, from left to right. The body returns its last value or an explicit
`^ expression`, which is shorthand for `return expression`.

Write `(parameter = expression)` for a default. At the call site, positional
arguments bind the leading parameters and named arguments fill the remaining
slots in any order. A required parameter can be supplied by name. Omitted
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
parameters.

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
as one expression, and `eval` can execute syntax, source text, or a list of
code and values. Dynamic evaluation can read active bindings. It requires
the runtime compiler, which is included by default. Command argument
expansion also works with `--no-eval`.

Dynamic `eval` raises a `('syntax-error :: message)` tuple if the source
cannot be parsed and a `('runtime-error :: message)` tuple if the code
cannot be compiled or run. `read` also raises `'syntax-error` for invalid
source. Values raised explicitly by the evaluated code reach the handler
unchanged.

```maindo
base := 40
quoted := '(+ base 2)
explicit := quote (+ base 2)
assert (= quoted explicit)
assert (= (eval quoted) 42)
assert (= (eval (read "(+ base 2)")) 42)
assert (= (eval "(+ base 2)") 42)
assert (= (eval (list '+ base 2)) 42)
```

## Iterators and command-line arguments

An iterator is a zero-argument function that returns one item per call.
`nothing` ends iteration. `items` reads from a list and `range start end`
walks upward by one, excluding `end`. `for iterator action` calls the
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

For more ownership examples, see [memory.maindo](../examples/memory.maindo).

## Input and output

`print` writes its arguments without adding a separator or newline.
`echo` adds a newline. The lower-level `write` takes a single string.
`(clear-screen)` writes ANSI escape sequences to clear the terminal and
move the cursor home.

```maindo
write "start "
print "value=" 42
echo " done"                  ; start value=42 done
```

```maindo
(clear-screen)
echo "Ready"
```

`read-line "Name: "` displays a prompt and returns the input as a string
without its newline. Press Ctrl+C to cancel the read and return `nothing`.
`(read-line)` and `stream-read stdin` read without a prompt. All three
return `nothing` at end of input. `stream-write stdout text` writes a string
to standard output.

Save the next block as `input.maindo` and run
`printf 'first\nsecond\n' | bin/maindo --run input.maindo`.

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

A directory of Maindo files forms a library. A module's name comes from
its filename with the first letter capitalized. `export` selects
public definitions. Without an export list, all top-level definitions
and bindings are public.

Save these next two blocks in the same directory. In `numbers.maindo`,
define and export two functions.

```maindo
export [double twice-plus-two]
fun double value { * value 2 }
fun twice-plus-two value { + (double value) 2 }
```

In `main.maindo`, use qualified names, unqualified imports, and aliases.
Run `bin/maindo --run path/to/main.maindo`.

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
```

To share `numbers.maindo` across projects, place a copy under
`~/.local/maindo/tutorialTools/numbers.maindo`. In a separate project,
use `require` to load that library. Use `as` to give the library a shorter
name, or access the installed name directly.

```maindo
require tutorialTools as tools
require tutorialTools
use tools.Numbers import [double]
assert (= (double 21) 42)
assert (= (tutorialTools.Numbers.double 21) 42)
```

## Put it together

Save this as `sum.maindo`. It parses every command-line argument as a number,
uses a shared cell to accumulate the sum from inside a closure, and reports
invalid input with the original argument text.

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
