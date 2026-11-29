## Iterators and command-line arguments

An iterator is a zero-argument function that returns one item per call.
`nothing` ends iteration. `items` reads from a list. `range start end`
adds one at each step and excludes `end`. `for iterator action` calls the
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

<!-- example: {"args": ["--flag", "two words", ""], "stdout": "[\"--flag\" \"two words\" \"\"]"} -->
```maindo
arguments := into-list (args)
assert (= arguments (program-arguments))
echo arguments
```

```sh
bin/maindo --run arguments.maindo -- --flag "two words" ""
# ["--flag" "two words" ""]
```

A closure can implement its own iterator. Only `nothing` ends the
sequence, so false values and zero can be items.

```maindo
fun countdown start {
    current := shared start
    lambda {
        value := @ current
        when (< value 0) { ^ nothing }
        @= current (- value 1)
        value
    }
}
assert (= (into-list (countdown 3)) [3 2 1 0])
```
