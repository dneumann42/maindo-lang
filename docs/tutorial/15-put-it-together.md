## Put it together

Save this as `sum.maindo`. It parses every command-line argument as a number,
uses a shared cell to accumulate the sum from inside a closure, and reports
invalid input with the original argument text.

<!-- example: {"args": ["10", "20", "12"], "stdout": "Sum: 42", "no_eval": true} -->
```maindo
total := shared 0
for (args) (lambda text {
    value := number text
    when (= value nothing) { fail "expected a number, got \(text)" }
    @= total (+ (@ total) value)
})
echo "Sum: \(@ total)"
```

```sh
bin/maindo --run --no-eval sum.maindo -- 10 20 12
# Sum: 42
```
