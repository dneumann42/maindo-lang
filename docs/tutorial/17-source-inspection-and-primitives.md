## Source inspection and primitives

Use `read-source-file path` to load source as text. Giving it `"-"`
reads all of stdin. `read` returns executable syntax, while
`source-parts text name` preserves layout information such as comments
and nested groups for tools. A source-part record carries its kind,
original text, multiline flag, and children. `name` labels diagnostics.
Use `same-source-syntax left right` to check that both strings produce
the same parse, and `text-column text start` to measure text from an
initial display column.

<!-- example: {"stdin": "; an explanation\necho   42\n"} -->
```maindo
source := read-source-file "-"
tree := source-parts source "<example>"
assert (= tree.kind "root")
assert (= tree.children.[0].kind "comment")
assert (same-source-syntax source "echo 42\n")
assert (not (same-source-syntax source "echo 43\n"))
assert (= (text-column "abc" 4) 7)
```

Quoted forms can be inspected without evaluating them.
`syntax-symbol-name` extracts the spelling of a bare syntax name.
`syntax-atom-text` also accepts string literal syntax and returns its decoded text.
`field-specification` splits a field declaration into its symbol and
optional type. `pair` builds the same two-element tuple used for
record entries and raised errors.

```maindo
form := '(+ amount 2)
assert (= (length form) 3)
assert (= (syntax-symbol-name form.[1]) "amount")
field := field-specification '(amount Number)
assert (= field [(symbol "amount") Number])
entry := pair (symbol "amount") 42
assert (= (record [entry]).amount 42)
```

### Operations behind the library

The primitive operations below are useful when implementing abstractions
that normally use the prelude. The source-level forms in the other
sections show the usual way to call them.

| Area | Operations |
| --- | --- |
| Arithmetic | `number-add`, `number-subtract`, `number-multiply`, `number-divide`, `number-remainder`, `number-floor-divide`, and `number-power` |
| Comparison | `<`, `=`, and `number-less-or-equal` |
| Collection access | `.` and `[]` implement the member and index suffixes |
| I/O and errors | `read-input-line` takes a prompt, and `raise-value` raises the supplied value |
| Type checks | `check-type value Type` returns the value if it matches and reports a runtime error otherwise |
| Generic declarations | `declare-generic` builds a typed generic from a name, parameter types, and result type |
| Class declarations | `declare-class` registers a type with required generics and fields, and `make-field-class` constructs an explicit class with bases and fields |
| Method expansion | `typed-method-syntax`, `method-types`, and `typed-method-lambda` inspect method forms. `register-typed-method` installs an implementation for a generic and a list of argument types |

```maindo
assert (= (number-add 20 22) 42)
assert (= (number-subtract 50 8) 42)
assert (= (number-multiply 6 7) 42)
assert (= (number-divide 84 2) 42)
assert (= (check-type 42 Number) 42)
assert (= (try { raise-value 42 } catch value { value }) 42)
```
