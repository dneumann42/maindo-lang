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

