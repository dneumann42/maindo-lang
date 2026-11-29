## Structs, classes, and generic calls

Every value has a class. `class-of value` returns that class, and
`class-name class-value` returns its name as text. For example, the class of
`1` is named `number`. The reference classes are named `shared-reference`,
`unique-reference`, and `weak-reference`.

A struct combines a class with a record of fields. Read its fields with
dot access or an index, just as with a record. Struct equality compares
class identity and field contents. Two separately created classes are
distinct even if their names and methods match.

A generic is a callable whose implementation is selected when you invoke
it. Typed methods dispatch on the types of all arguments. A receiver
method dispatches on the class of the first argument. Either method
receives the original arguments.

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
method choose left (List Number) right Number { + left.[0] right }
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
`-`, `*`, and `/` are also overloadable. The `<` primitive compares
numbers, and the `less-than` generic offers an overloadable comparison.

A callable stored in a record or struct field is also callable with dot
notation. `value.action x` fetches the field and passes `value` as the first
argument. Generic calls such as `(magnitude value)` use class methods and
do not look up a field named `magnitude`.

