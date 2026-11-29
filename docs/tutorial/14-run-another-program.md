## Run another program

`exec` runs one command from a block. Bare words and string literals become
arguments directly. Parenthesized Maindo expressions can supply strings.
The child process inherits standard input and the environment. Maindo
captures standard output and standard error. A successful command returns
its standard output as a string. Any nonempty standard error is raised as a
string, even if the process exits successfully. With empty standard error,
a nonzero exit status raises a message that includes the status.

```maindo
name := "Ada"
result := exec { printf "%s" (join-text "Hello, " name) }
assert (= result "Hello, Ada")
```

The command runs directly. Shell syntax is interpreted only when a shell
is the program being run.

Catch a child's stderr or a failure status with `try`. The shell is
explicit in this example because it interprets `>&2`.

```maindo
warning := try {
    exec { /bin/sh "-c" "printf warning >&2" }
} catch error { error }
assert (= warning "warning")

failure := try {
    exec { /bin/sh "-c" "exit 7" }
} catch error { error }
assert (= failure "process exited with status 7")
```
