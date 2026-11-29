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
assert (= reply "Hello, Ada!")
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

