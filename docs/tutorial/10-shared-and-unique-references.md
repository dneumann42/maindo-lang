## Borrowed, shared, unique, and weak references

Use `ref binding` to borrow an existing binding. A parameter declared
`(Ref T)` accepts a borrowed reference to a value of type `T`. Use `@`
and `@=` to read and replace the value. Field access and field assignment
through a borrowed reference operate on the original binding.

```maindo
struct Reader [index Number = 0]

fun next reader (Ref Reader) {
    reader.index := + reader.index 1
}

reader := Reader 0
next (ref reader)
assert (= reader.index 1)
```

A borrow follows the binding when its value changes. Keep the binding alive
for as long as you use the borrow. Using a reference after the binding leaves
scope raises a runtime error.

Annotate owning cells with `(SharedRef T)` or `(UniqueRef T)` and weak
observers with `(WeakRef T)`. The element type describes the value in the
cell. Locking a weak observer can return `nothing` when the cell expires.

Use `shared value` to create a mutable cell with copyable owners. `@ ref`
or `read-ref ref` reads a copy of its contents. `@= ref value` or
`write-ref ref value` replaces the contents. All shared owners see the
same updates.

`weak` observes a shared cell without owning it. `lock` returns a strong
reference if the cell is alive, or `nothing` after its last strong owner
is dropped.

```maindo
counter := shared 40
alias := counter
observer := weak counter
@= alias (+ (@ counter) 2)
assert (= (read-ref counter) 42)
counter := nothing
assert (= (@ (lock observer)) 42)
alias := nothing
assert (= (lock observer) nothing)
```

Use `unique value` when a cell has one owner. Maindo rejects a copy of a
live unique reference at runtime. Use `move` on a binding to transfer
ownership and leave `nothing` in the old binding. Scope exit and replacement
release owned values. Shared reference counting cannot reclaim a strong
cycle, so use weak references for links that should not own their target.

```maindo
fun update cell {
    write-ref cell (+ (@ cell) 2)
    move cell
}

original := unique 40
result := update (move original)
assert (= original nothing)
assert (= (@ result) 42)
result := nothing
```

