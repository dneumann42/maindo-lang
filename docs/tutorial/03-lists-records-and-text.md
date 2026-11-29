## Lists, records, and text

Square brackets and `list` both construct lists. Indices start at zero.
`append` returns a list with one extra item, and `length` counts list
items, Unicode scalar values in a string, or the children of a syntax form. Out-of-range indices and missing record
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

Whole-number literals such as `-3` are signed 64-bit `Int` values. Literals
with a decimal point, including `3.0`, are double-precision `Real` values.
Both belong to the `Number` class. Addition, subtraction, multiplication,
remainder, and floor division preserve `Int` when both operands are `Int`.
Division always returns `Real`. Powers preserve `Int` for two `Int` operands
with a nonnegative exponent. Mixed arithmetic returns `Real`, and integer
overflow raises an error. Use `number` to parse finite numbers from strings.
Scientific notation such as `"1e3"` produces a `Real`. Parse failures return
`nothing`. `symbol` makes a symbol from a string. `byte` makes a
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

A tuple can also be built with `pair` and indexed at zero and one.
`starts-with text prefix` tests a string prefix. Division can produce
infinities or NaN even though `number` accepts only finite results.
The serializer represents those values as division expressions.

```maindo
entry := pair (symbol "name") "Ada"
mixed := record [entry, "second", ("name" = "string key")]
assert (= entry.[1] "Ada")
assert (= mixed.name "Ada")
assert (= mixed.[1] "second")
assert (= mixed.["name"] "string key")
assert (starts-with mixed.name "Ad")
assert (= (number "1e3") 1000)
echo (to-source [(/ 0 0) (/ 1 0) (/ -1 0)])
```

A `Char` holds one Unicode scalar value. Write it with `#"…"` or construct
it with `char` from a code point or a one-scalar string. String indices start
at zero and return a `Char`. Use `codepoint` to get its integer value and
`tostring` to get its UTF-8 text.

```maindo
text := "café🙂"
initial := text.[0]
assert (is initial Char)
assert (= text.[3] #"é")
assert (= (length text) 5)
assert (= (char 128578) text.[4])
assert (= (codepoint text.[4]) 128578)
assert (= (tostring text.[4]) "🙂")
```

Combining marks count as separate scalars. String equality and prefix matching
preserve the original Unicode spelling. Raw bytes from `byte` and streams
are preserved. When counting or indexing malformed UTF-8, each invalid byte
counts as one replacement character, U+FFFD.
