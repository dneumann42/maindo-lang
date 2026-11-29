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

### Rewriting caller syntax

A command can replace the head of a caller form using
`syntax-with-head 'operator form count`. The count includes the old
operator and any leading operands to drop. The remaining operands still
resolve names where the caller wrote them. Maindo's `method` command
uses this operation to turn a receiver method's arguments into a lambda.

<!-- example: {"no_eval": true} -->
```maindo
command add-instead forms {
    eval (syntax-with-head '+ forms.[0] 1)
}
value := 40
assert (= (add-instead (- value 2)) 42)
```

### Postfix commands

Declare a `postfix-command` at file scope to put its name after the
first operand. The remaining terms form a single right-hand expression,
so `40 plus-by + 1 1` passes `40` and `(+ 1 1)` to the command.
The postfix spelling is available throughout the declaring file.

```maindo
postfix-command plus-by left right { + (eval left) (eval right) }
assert (= (40 plus-by + 1 1) 42)

total := 40
total += 2
assert (= total 42)
```

The base module provides `+=`, `*=`, `/=`, and `-=` for updating
bindings and record fields.
