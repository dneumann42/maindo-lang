## Input and output

`print` writes its arguments without adding a separator or newline.
`echo` adds a newline. The lower-level `write` takes a single string.

```maindo
write "start "
print "value=" 42
echo " done"                  ; start value=42 done
```

The standard library's `Term` module writes ANSI escape sequences.
`(clear-screen)` clears the screen and moves the cursor home.

```maindo
require std
use std.Term import [clear-screen]
(clear-screen)
echo "Ready"
```

`Term.move-cursor row column` uses one-based coordinates. The module also
provides `clear-line`, `hide-cursor`, `show-cursor`, and `reset-style`.
`Term.ansi sequence` returns a string prefixed with the ANSI control
sequence introducer.

`read-line "Name: "` displays a prompt and returns the input as a string
without its newline. Press Ctrl+C to cancel the read and return `nothing`.
`(read-line)` and `stream-read stdin` read without a prompt. All three
return `nothing` at end of input. `stream-write stdout text` writes a string
to standard output.

Save the next block as `input.maindo` and run
`printf 'first\nsecond\n' | bin/maindo --run input.maindo`.

<!-- example: {"stdin": "first\nsecond\n", "stdout": "first / second"} -->
```maindo
first := (read-line)
second := stream-read stdin
stream-write stdout "\(first) / \(second)\n"   ; first / second
assert (= (read-line) nothing)
```

`open-string-stream` reads from a string and appends writes to it.
`open-file-stream path mode` opens a file for reading (`"r"`), truncating
writes (`"w"`), or appending (`"a"`). The stream keeps its file open while
owners remain. Both `stream-write output text` and `output.write text`
send text to a stream. Run the file examples in a scratch directory. They
create or truncate the named output files there.

```maindo
buffer := open-string-stream "first\n"
stream-write buffer "second\n"
assert (= (stream-read buffer) "first")
assert (= (stream-read buffer) "second")
assert (= (stream-read buffer) nothing)

output := open-file-stream "tutorial-output.txt" "w"
output.write "first\n"
output := nothing
output := open-file-stream "tutorial-output.txt" "a"
stream-write output "second\n"
output := nothing
input := open-file-stream "tutorial-output.txt" "r"
assert (= (stream-read input) "first")
assert (= (stream-read input) "second")
```

Use `stream` directly to adapt a zero-argument read operation and a
one-argument write operation. The lower-level `string-stream-operations`
and `file-stream-operations` each return a list with the read callable at
index zero and the write callable at index one.

```maindo
custom := stream (lambda { "ready" }) (lambda text { print text })
assert (= (stream-read custom) "ready")
stream-write custom "custom\n"

string-ops := string-stream-operations "hello\n"
read-string := string-ops.[0]
assert (= (read-string) "hello")

file-ops := file-stream-operations "tutorial-raw.txt" "w"
write-file := file-ops.[1]
write-file "raw operations\n"
```

### Drawing a terminal status line

Import the zero-argument terminal helpers by name to call them.
This example clears a line, draws a status message, then restores the
cursor and style. `ansi` builds an escape sequence as a string, so your
program can inspect it before writing it.

```maindo
require std
use std.Term import [clear-line hide-cursor show-cursor reset-style]
assert (= (Term.ansi "0m") (join-text (byte 27) "[0m"))
(hide-cursor)
Term.move-cursor 3 1
(clear-line)
print "Ready"
(reset-style)
(show-cursor)
```
