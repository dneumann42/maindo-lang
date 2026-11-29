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
assert (<= 42 42)
assert (>= 42 41)
assert (!= 41 42)
assert (= (% 17 5) 2)
assert (= (// -7 2) -4)
assert (= (** 2 5) 32)
assert (not false)
```

`%` returns the remainder with the sign of the dividend. `//` rounds the
quotient down, and `**` raises the first number to the power of the second.
These three operators and `<=`, `>=`, and `!=` are generics. Add a
`method` to define their behavior for your own types.

