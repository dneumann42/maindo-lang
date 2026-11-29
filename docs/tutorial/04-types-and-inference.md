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
`(List Number)` describes a list of numbers. Nest type applications as
in `(List (List Number))`. Write a tag as a separate term right after a
binding or parameter name, as in `values (List Number)`. Write
`-> Type` before a block's opening brace to constrain its return value,
including explicit returns. A tagged binding keeps its declared type across
assignments.

<!-- example: {"no_eval": true} -->
```maindo
fun first values (List Number) -> Number {
    values.[0]
}
numbers (List Number) := [42 43]
result Number := (first numbers)
assert (= result 42)
assert (= (to-text (List Number)) "(List Number)")
```

Because a capitalized name is a type, commands and functions always
start with a lowercase letter.

The compiler rejects known mismatches before emitting code. At dynamic
boundaries, explicit annotations are checked when the program runs.
`Any` accepts any value. `List` accepts lists without constraining
their elements. A class type uses the class's declared name, and a
derived class also satisfies its capability types.

### Using capability types

Capability types describe operations that a value supports. `Sized` supports
`size`, `Ordered` supports `less-than`, and `Stringable` supports
`tostring`. Use them in signatures to accept different value types
through the same interface. Use `is value Type` to test membership and
`is Actual Expected` to test subtyping.

<!-- example: {"no_eval": true} -->
```maindo
fun count value Sized -> Number {
    size value
}
assert (= (count "Ada") 3)
assert (= (count [10 20]) 2)
assert (less-than 40 42)
assert (= (tostring [40 42]) "[40 42]")
assert (is String Sized)
assert (is 42 (Number | Nothing))
assert (is true Bool)
```

Other built-in types include `Nothing`, `Symbol`, `Syntax`, `Tuple`,
`SharedRef`, `UniqueRef`, `WeakRef`, `Callable`, `Type`, `Environment`,
`Class`, and `Generic`. Generic and function values can be used wherever
a plain `Callable` is expected.
