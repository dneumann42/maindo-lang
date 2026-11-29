## Shared and unique references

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

