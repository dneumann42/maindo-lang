#!/bin/sh
# End-to-end checks of the Ffi bind command and the Os module, run both
# through the JIT and as a linked executable without the compiler.
# usage: sh tests/ffi_cli_test.sh /path/to/maindo
set -eu
maindo=$1
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

cat > "$work/ffi.maindo" <<EOF
require maindo
use maindo.Os import [
    path-exists directory-exists file-exists
    create-directory create-directories remove-directory
    write-file read-file append-file file-size delete-file move-path
    open-input-file open-output-file close-file
    with-input-file with-output-file directory-entries
]

base := "$work/ffi"
deep := concat-text [base "/one/two/three"]

when (path-exists base) { ^ fail "fixture starts clean" }
when (not (create-directories deep)) { ^ fail "create-directories" }
when (not (directory-exists deep)) { ^ fail "directory-exists" }
when (create-directories deep) { ^ fail "a repeat creates nothing new" }
when (create-directory deep) { ^ fail "create-directory sees the existing one" }

file := concat-text [deep "/data.txt"]
moved := concat-text [deep "/moved.txt"]
final := concat-text [deep "/final.txt"]

when (not (write-file file "one\\ntwo\\n")) { ^ fail "write-file" }
when (not (append-file file "three\\n")) { ^ fail "append-file" }
when (not (== (read-file file) "one\\ntwo\\nthree\\n")) { ^ fail "read-file" }
when (not (== (file-size file) 14)) { ^ fail "file-size" }
when (not (file-exists file)) { ^ fail "file-exists" }
when (directory-exists file) { ^ fail "a file is not a directory" }
collision := false
try { create-directory file } catch reason { collision @= true }
when (not collision) { ^ fail "mkdir must reject an existing file" }

reader := open-input-file file
when (not (== (reader.read) "one")) { ^ fail "stream line one" }
when (not (== (reader.read) "two")) { ^ fail "stream line two" }
when (not (== (reader.read) "three")) { ^ fail "stream line three" }
when (not (== (reader.read) nothing)) { ^ fail "stream eof" }
close-file reader

with-output-file writer moved {
    writer.write "kept\\n"
}
when (not (== (read-file moved) "kept\\n")) { ^ fail "with-output-file flushes" }

; A block that raises still closes its stream, and the message reaches
; the caller.
raised := false
try {
    with-input-file again moved {
        again.read
        fail "escaped body"
    }
} catch error {
    when (not (== error "escaped body")) { ^ fail "with-input-file re-raises" }
    raised @= true
}
when (not raised) { ^ fail "with-input-file ran the body" }

; Empty writes still create/truncate files. Both whole-file and line reads
; preserve bytes when a line crosses a read chunk or contains a null.
binary := concat-text [(repeat-text "x" 17000) (byte 0) "end"]
when (not (write-file file "")) { ^ fail "empty write" }
when (not (== (read-file file) "")) { ^ fail "empty read" }
when (not (append-file file binary)) { ^ fail "binary append" }
when (not (== (read-file file) binary)) { ^ fail "binary file" }
with-input-file binary-reader file {
    when (not (== (binary-reader.read) binary)) { ^ fail "binary line" }
}

when (not (delete-file file)) { ^ fail "delete-file" }
when (path-exists file) { ^ fail "delete-file removed the file" }
when (delete-file file) { ^ fail "deleting twice reports the second removal" }
when (not (move-path moved final)) { ^ fail "move-path" }
when (not (== (directory-entries deep) ["final.txt"])) { ^ fail "directory-entries" }
echo "ffi program ok"
EOF

# remove-directory of a still-full path reports through the library: the
# final.txt keeps deep non-empty.
cat >> "$work/ffi.maindo" <<'EOF'
failed := false
try {
    remove-directory (concat-text [base "/one/two"])
} catch reason { failed @= true }
when (not failed) { ^ fail "remove-directory reports a full directory" }
delete-file final
when (not (remove-directory deep)) { ^ fail "remove-directory on the leaf" }
when (not (remove-directory (concat-text [base "/one/two"]))) { ^ fail "parent" }
when (not (remove-directory (concat-text [base "/one"]))) { ^ fail "grandparent" }
when (not (remove-directory base)) { ^ fail "root" }
EOF

"$maindo" -r "$work/ffi.maindo"
"$maindo" -b --no-eval "$work/ffi.maindo" -o "$work/ffi-os" > /dev/null
"$work/ffi-os"

cat > "$work/ffi-direct.maindo" <<EOF
; Direct calls, a buffer, a library the program does not link.
require maindo
use maindo.Os import [path-exists]

bind my-pow ["libm.so.6" "pow"] (base double exponent double) -> double
bind c-strchr "strchr" (text cstr character int) -> text
bind c-strdup "strdup" (text cstr) -> owned
bind c-getcwd "getcwd" (buffer ptr size size) -> text
bind c-boom "access" (path cstr flags int) -> int
bind c-nothing "definitely-not-a-symbol-9f3c1" (v int) -> int

when (not (== (my-pow 2 10) 1024)) { ^ fail "libm pow" }

when (not (== (c-strchr "some text with a tail" 119) "with a tail")) {
    ^ fail "borrowed result aliases argument"
}
when (not (== (c-strdup "owned text result") "owned text result")) { ^ fail "owned result" }
when (not (== (c-strchr "abc" 122) nothing)) { ^ fail "null result" }

local-return := with-buffer space 16 { ^ "returned from buffer body" }
when (not (== local-return "returned from buffer body")) { ^ fail "buffer body return" }

rejected := false
try { c-strdup (concat-text ["before" (byte 0) "after"]) } catch problem { rejected @= true }
when (not rejected) { ^ fail "embedded null in cstr" }

cwd := with-buffer space 4096 {
    c-getcwd space 4096
}
when (not cwd) { ^ fail "getcwd" }
when (not (path-exists (check-type cwd String))) { ^ fail "getcwd text" }

; The error of a failed call names the C reason.
when (>= (c-boom "/no/such/place/at/all" 0) 0) { ^ fail "open lied" }
message := c-error (c-errno)
when (not (ends-with message "No such file or directory")) {
    ^ fail (concat-text ["errno text: " message])
}

; A missing symbol reports when first reached, and does not poison the
; cache: a later successful call of another name still works.
missing := false
try {
    c-nothing 1
} catch reason { missing @= true }
when (not missing) { ^ fail "missing symbol reported" }
when (not (== (my-pow 3 3) 27)) { ^ fail "calls still work" }
EOF

"$maindo" -r "$work/ffi-direct.maindo"
"$maindo" -b --no-eval "$work/ffi-direct.maindo" -o "$work/ffi-direct" > /dev/null
"$work/ffi-direct"

# Foreign calls must not leak: tens of thousands of string crossings,
# file roundtrips, and buffers, with the resident peak held near baseline.
cat > "$work/ffi-memory.maindo" <<EOF
require maindo
use maindo.Os import [create-directory write-file read-file]
base := "$work/ffi-memory"
create-directory base
index := 0
while (< index 40000) {
    path := concat-text [base "/f" (tostring (number-remainder index 4)) ".txt"]
    write-file path "payload repeated for pressure"
    when (not (== (read-file path) "payload repeated for pressure")) {
        ^ fail "roundtrip"
    }
    index @= + index 1
}
EOF
"$maindo" -b --no-eval "$work/ffi-memory.maindo" -o "$work/ffi-memory-bin" > /dev/null
python3 - "$work/ffi-memory-bin" <<'EOF'
import resource, subprocess, sys
before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
subprocess.run([sys.argv[1]], check=True, stdout=subprocess.DEVNULL)
after = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
if after - before > 40 * 1024:
    sys.exit(f"ffi grew the resident peak by {after - before} KB")
EOF

# Importing the module adds its native dependency even when no SDL call runs.
printf 'use maindo.Sdl3 as sdl\nnothing\n' |
    "$maindo" --no-eval --emit-ir "$work/sdl.ll" -
grep -q '^; maindo native-library: SDL3$' "$work/sdl.ll"
printf 'nothing\n' | "$maindo" --no-eval --emit-ir "$work/plain.ll" -
if grep -q '^; maindo native-library: SDL3$' "$work/plain.ll"; then
    echo "SDL3 dependency leaked into a program that does not import it" >&2
    exit 1
fi

echo "ffi CLI tests passed"
