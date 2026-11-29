---
title: Types, classes, and generics
description: Structural subtyping, function types, and generic dispatch in Maindo.
lang: en
---

Type names start with a capital letter. A binding, parameter, or field can
carry a type after its name. A type on the first line of a block declares the
block's result.

| Syntax                       | Meaning                                                         |
|------------------------------|-----------------------------------------------------------------|
| `(List Number)`              | A list of numbers                                               |
| `(Record Symbol String)`     | A record with symbol keys and string values                     |
| `A & B` or `(& A B)`         | Values that satisfy both types                                  |
| `A \| B` or `(\| A B)`       | Values that satisfy either type                                 |
| `(Number String -> Boolean)` | A function taking a number and a string and returning a boolean |
| `(-> Number)`                | A function taking no arguments and returning a number           |

Intersection binds more tightly than union. Group a compound type inside a
larger expression if its boundaries need to be explicit. In a function type,
the arrow comes after all the parameters. Use parentheses to nest another
function type. `Bool` is an alias for `Boolean`.

## Records and structural classes

`struct Vec3 x Number y Number z Number` declares a structural class and a
constructor named `Vec3`. Constructor arguments can be positional or named.
Field types are optional. Use a regular `fun` with default arguments if you
want a custom constructor. A standalone `class Point Self.x Number Self.y
Number` specifies the shape without generating a constructor. A record or
another struct satisfies that shape if the required fields are present and
their values have the declared types.

```maindo
struct Vec3 x Number y Number z Number
class Point Self.x Number Self.y Number

method + self Vec3 other Vec3 -> Vec3 {
    Vec3 (+ self.x other.x) (+ self.y other.y) (+ self.z other.z)
}
method - self Vec3 other Vec3 -> Vec3 {
    Vec3 (- self.x other.x) (- self.y other.y) (- self.z other.z)
}
method * self Vec3 other Vec3 -> Vec3 {
    Vec3 (* self.x other.x) (* self.y other.y) (* self.z other.z)
}
method / self Vec3 other Vec3 -> Vec3 {
    Vec3 (/ self.x other.x) (/ self.y other.y) (/ self.z other.z)
}

method name self Vec3 { "Vec3" }
method is-character self Vec3 { true }

generic describe self Self { String }
method describe self Algebraic & Character { name self }

a := Vec3 10 20 (z = 30)
b := Vec3 30 20 10
assert (is a Point)
assert (is (record [x = 1, y = 2]) Point)
assert (is Vec3 (& Algebraic Character))
assert (= (describe a) "Vec3")
assert (= (+ a b) (Vec3 40 40 40))
assert (= (- a b) (Vec3 -20 0 20))
assert (= (* a b) (Vec3 300 400 300))
assert (= (/ a a) (Vec3 1 1 1))

labels (Record String String) := record [("name" = "Vec3")]
```

A capability class lists the operations its members must support. It can
also include `Self.field Type` requirements. `is value Type` checks
membership, while `is Type OtherType` checks subtyping. For a field
requirement, the second form uses the declared field types. The value form
checks actual fields, including on plain records.

The core library defines `Additive`, `Subtractive`, `Multiplicative`,
`Divisible`, and `Algebraic` using the four arithmetic generics. Their
numeric methods call `number-add`, `number-subtract`, `number-multiply`,
and `number-divide`. User methods register on those same generic values.
The arithmetic signatures accept heterogeneous overloads. The library also
defines `Stringable` (`tostring`), `Named` (`name`), `Character`
(`name` and `is-character`), `Sized` (`size`), and `Ordered`
(`less-than`). `Number` is the class of `Int` and `Real`. Both implement
`Algebraic`, `Ordered`, `Equatable`, and `Stringable`, as well as `Remainder` (`%`),
`FloorDivisible` (`//`), and `Exponentiable` (`**`). Native types such as
`Int`, `Real`, `Boolean`, `String`, `List`, and `Record` are available directly
as type literals.

## Passing functions

```maindo
fun render operation (Number -> String | Nothing) value Number {
    operation value
}

fun label value Any -> String {
    tostring value
}

assert (is (Any -> String) (Number -> String | Nothing))
assert (= (render label 42) "42")
```

## How the checker and dispatcher work

1. **Read declarations.** The reader folds compound type terms and expands
   program-scope `generic`, `class`, and `struct` declarations into
   bindings. A type stores a name and ordered child types. In a function
   type the last child is the result. The compiler records procedure
   annotations on closures for runtime checks. An unannotated position
   in a runtime closure signature is treated as unknown.
2. **Collect and infer.** The checker collects signatures and field
   requirements, then walks expressions. Unannotated parameters start
   with fresh type variables. Uses constrain those variables and a
   recursive binding is rejected. Calls instantiate independent copies of
   inferred variables. When branches yield different types the checker
   joins them, forming a union if neither is a subtype of the other.
3. **Compare types.** An actual union must have every member accepted by
   the target. An expected union accepts any matching alternative. An
   expected intersection requires every component. An actual intersection
   can establish a subtype through any component. Lists and records
   compare corresponding type arguments covariantly. Functions compare
   parameters in reverse order and results in the ordinary direction.
   For example, a function accepting `Any` and returning `String` can
   be used at `(Number -> String | Nothing)`.
4. **Check generic contracts.** `generic combine left Self right Self
   { Self }` binds `Self` from the first parameter declared directly as
   `Self` and substitutes that type throughout the signature. The checker
   uses the substituted contract when it knows the generic declaration.
   The runtime checks arguments and results when a generic is invoked.
5. **Prove capability membership.** Check required record fields and look
   for a method for each required operation. Each method must accept the
   entire required argument tuple for the prospective member. In that
   tuple, `Self` and unrestricted `Any` positions represent the
   prospective member. Fixed types remain fixed. An in-progress query
   cannot prove itself, so a method specialized on a capability cannot
   establish that same capability without independent evidence.
6. **Dispatch.** Filter the method table by all argument types. Method A
   dominates B when every A parameter is a subtype of its B counterpart
   and at least one is strictly narrower. Invoke the unique
   undominated method. Incomparable matches report ambiguity. Missing
   matches report a dispatch error. Registering the same signature again
   replaces its implementation. When the checker lacks a concrete
   argument shape or access to the method table, the runtime performs the
   selection.

Existing explicit class values and receiver methods continue to work.
A legacy receiver method is considered after typed dispatch finds no
applicable method. Named structural classes are looked up in the current
program's class registry.

## Explicit class values and receiver methods

Use the class constructor form `class Name [bases] { fields }` when
implementations or base classes are held in bindings. `struct class-value
field-record` creates an instance. `generic "label" arity` creates a generic
value without a typed declaration. A receiver method can target the base
class or the derived class. `supports` checks whether an operation can be
used on a value, and `class-of`, `class-name`, and `class-capabilities`
inspect its class.

```maindo
base := class Reading [] { value Number }
derived := class Adjusted [base] { offset Number }
measure := generic "measure" 1
method measure base self { self.value }
sample := struct derived (record [value = 40, offset = 2])

assert (supports sample measure)
assert (= (class-of sample) derived)
assert (= (class-name derived) "Adjusted")
assert (= (class-capabilities derived) [base])
assert (= (measure sample) 40)

method measure derived self { + self.value self.offset }
echo (measure sample)
```

Use `make-class` to construct a class from a label, base classes, and
method entries. Each `method-entry` pairs a generic with its callable.
`register-method class generic callable` adds or replaces a receiver method.

```maindo
measure := generic "measure" 1
meter := make-class "Meter" [] [
    (method-entry measure (lambda self { self.value }))
]
sample := struct meter (record [value = 40])
assert (= (measure sample) 40)
register-method meter measure (lambda self { + self.value 2 })
assert (= (measure sample) 42)
```

## Choosing among overloaded methods

Every argument participates in typed dispatch. You can use a concrete
type, a compound type such as `(List Number)`, or an unconstrained
argument in the same method table.

```maindo
generic summarize left Any right Any { String }
method summarize left Number right Number { tostring (+ left right) }
method summarize left (List Number) right Number {
    tostring (+ left.[0] right)
}
method summarize left right String { right }
assert (= (summarize 40 2) "42")
assert (= (summarize [40] 2) "42")
assert (= (summarize true "ready") "ready")
```

This example fails with an ambiguity because each method is more specific
in a different argument.

<!-- example: {"error": "ambiguous methods for choose"} -->
```maindo
choose := generic "choose" 2
method choose left Number right { left }
method choose left right Number { right }
choose 1 2
```
