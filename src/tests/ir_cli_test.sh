#!/bin/sh
set -eu

owl=$1
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
fixture=$(mktemp -d)
trap 'rm -rf "$fixture"' EXIT
mkdir -p "$fixture/project/.git" "$fixture/project/src"
source="$fixture/project/src/main.owl"
cache="$fixture/project/.owlcache"
cat > "$source" <<'owl'
fun total first (second : 22) { + first second }
assert (== (total 20) 42)
echo (total (second : 20) (first : 22))
owl

# Compilation works with external compilers unavailable.
export OWL_CLANG="$fixture/no-clang"

cd "$fixture"
[ "$("$owl" --run --no-eval "$source")" = 42 ]
[ -z "$(find "$cache" -mindepth 1 -print)" ]

explicit_ir="$fixture/project/export.ll"
[ "$("$owl" --run --no-eval --emit-ir "$explicit_ir" "$source")" = 42 ]
[ -z "$(find "$cache" -mindepth 1 -print)" ]
test -s "$explicit_ir"
[ "$("$owl" --run --no-eval --link-ir "$explicit_ir")" = 42 ]

kept_binary="$fixture/kept-program"
"$owl" --no-eval -o "$kept_binary" "$source"
[ "$("$kept_binary")" = 42 ]
[ -z "$(find "$cache" -mindepth 1 -print)" ]
[ ! -e "$kept_binary.ll" ]

args_source="$fixture/project/src/arguments.owl"
cat > "$args_source" <<'owl'
first := (args)
second := (args)
expected := into-list second
assert (== (into-list first) expected)
assert (== (into-list first) [])
echo expected
owl
[ "$("$owl" --run --no-eval "$args_source")" = '[]' ]
[ "$("$owl" --run --no-eval "$args_source" -- --flag 'two words' '')" = '["--flag" "two words" ""]' ]

"$owl" --run --no-eval -o "$kept_binary" "$args_source" -- '--flag' > "$fixture/output"
[ "$(cat "$fixture/output")" = '["--flag"]' ]
[ "$("$kept_binary" 'direct run' '')" = '["direct run" ""]' ]

printf '%s\n' 'echo (eval (read "into-list (args)"))' > "$args_source"
[ "$("$owl" --run "$args_source" -- 'dynamic eval')" = '["dynamic eval"]' ]
[ -z "$(find "$cache" -mindepth 1 -print)" ]
[ ! -e "$fixture/.owlcache" ]

printf '%s\n' 'echo (eval "command answer { `42 }\nanswer")' > "$fixture/embedded.owl"
"$owl" --build "$fixture/embedded.owl" -o "$fixture/embedded"
[ "$(PATH="$fixture/no-tools" "$fixture/embedded")" = 42 ]

[ "$("$owl" --run --keep-ir "$args_source" -- 'kept IR')" = '["kept IR"]' ]
set -- "$cache"/build-*/program.ll
[ "$#" -eq 1 ]
test -s "$1"
set -- "$cache"/build-*/eval.ll
[ "$#" -eq 1 ]
test -s "$1"
[ "$(find "$cache" -mindepth 2 -print | wc -l)" -eq 2 ]

"$owl" --no-eval --keep-ir "$source" > "$fixture/stdout.ll"
set -- "$cache"/build-*/program.ll
[ "$#" -eq 2 ]
cmp -s "$fixture/stdout.ll" "$1" || cmp -s "$fixture/stdout.ll" "$2"

input_source="$fixture/project/src/input.owl"
cat > "$input_source" <<'owl'
assert (== (read-line "Name: ") "Ada")
assert (== (stream-read stdin) "")
assert (== (read-line) "last line")
assert (== (read-line) nothing)
echo "done"
owl
[ "$(printf 'Ada\n\nlast line' | "$owl" --run --no-eval "$input_source")" = "Name: done" ]

diagnostic_dir="$fixture/diagnostic"
mkdir -p "$diagnostic_dir"
cat > "$diagnostic_dir/main.owl" <<'owl'
use Broken
fun call-it { (Broken.explode 0) }
(call-it)
owl
cat > "$diagnostic_dir/broken.owl" <<'owl'
fun explode ignored {
    byte 256
}
owl
if "$owl" --run --no-eval "$diagnostic_dir/main.owl" > "$fixture/output" 2> "$fixture/error"; then
    exit 1
fi
grep -F 'byte expects an integer' "$fixture/error" >/dev/null
grep -F 'broken.owl:2:5' "$fixture/error" >/dev/null
grep -F '2 |     byte 256' "$fixture/error" >/dev/null
grep -F '|     ^' "$fixture/error" >/dev/null
grep -F 'at call-it (' "$fixture/error" >/dev/null
grep -F 'at explode (' "$fixture/error" >/dev/null

"$owl" --no-eval -o "$fixture/diagnostic-program" "$diagnostic_dir/main.owl"
mv "$diagnostic_dir/broken.owl" "$diagnostic_dir/broken.saved"
if "$fixture/diagnostic-program" > "$fixture/output" 2> "$fixture/error"; then
    exit 1
fi
grep -F 'broken.owl:2:5' "$fixture/error" >/dev/null
grep -F '2 |     byte 256' "$fixture/error" >/dev/null

printf 'echo 1\r\n)\r\n' > "$diagnostic_dir/malformed.owl"
if "$owl" --ast "$diagnostic_dir/malformed.owl" > "$fixture/output" 2> "$fixture/error"; then
    exit 1
fi
grep -F 'malformed.owl:2:1' "$fixture/error" >/dev/null
grep -F '2 | )' "$fixture/error" >/dev/null
grep -F 'at parse (' "$fixture/error" >/dev/null

mkdir -p "$fixture/terminal"
cat > "$fixture/terminal/helpers.owl" <<'owl'
export [answer]
fun answer value { value }
owl
cat > "$fixture/terminal/facade.owl" <<'owl'
include helpers
export [answer]
owl
cat > "$fixture/terminal/main.owl" <<'owl'
use owl.Term import [clear-screen]
import facade
assert (== (answer 42) 42)
assert (== (Facade.answer 42) 42)
assert (== (owl.Base.if true 42 else 0) 42)
assert (== (eval '(owl.Base.if false 0 else 42)) 42)
(clear-screen)
Term.move-cursor 3 5
owl
[ "$("$owl" --run "$fixture/terminal/main.owl")" = "$(printf '\033[2J\033[H\033[3;5H')" ]

[ "$("$owl" -r --no-eval "$source")" = 42 ]
"$owl" --build --no-eval -o "$fixture/build-long" "$source"
[ "$("$fixture/build-long")" = 42 ]
"$owl" -b --no-eval "$source"
[ "$(./a.out)" = 42 ]

check_repl() {
    output=$(printf '%s\n' '(help)' '+ 20 22' 'quit' | "$owl" "$@")
    [ "$(printf '%s\n' "$output" | head -n 1)" = 'owl repl (0.0.0)' ]
    printf '%s\n' "$output" | grep -Fx '>> Enter owl code to evaluate it. Type q or quit to exit.' >/dev/null
    printf '%s\n' "$output" | grep -F '>> 42' >/dev/null
}
check_repl
check_repl --repl
check_repl -i
[ "$(printf 'echo 42\n' | "$owl" --run -)" = 42 ]

"$owl" --help > "$fixture/help"
grep -F -- '--build, -b' "$fixture/help" >/dev/null
grep -F -- '--help, -h' "$fixture/help" >/dev/null
"$owl" -h > "$fixture/short-help"
cmp "$fixture/help" "$fixture/short-help"
if "$owl" --unknown > "$fixture/output" 2> "$fixture/error"; then
    exit 1
fi
grep -F -- 'unknown option --unknown' "$fixture/error" >/dev/null

cat > "$fixture/format-input" <<'owl'
; keep this comment
x  := (+ 2 3)
long-name  :=  record [a : 1, width : (+ 2 3)]

fun render (value : 42) {
echo  ((value)), echo (value : 20)
echo value "abcdefghijklmnopqrstuvwxyz" "abcdefghijklmnopqrstuvwxyz" "abcdefghijklmnopqrstuvwxyz"
echo "prefix \(echo "abcdefghijklmnopqrstuvwxyz" "abcdefghijklmnopqrstuvwxyz" "abcdefghijklmnopqrstuvwxyz") suffix"
}
owl
"$owl" --format "$fixture/format-input" > "$fixture/formatted"
"$owl" --format - < "$fixture/formatted" > "$fixture/formatted-again"
cmp "$fixture/formatted" "$fixture/formatted-again"
"$owl" --ast "$fixture/format-input" > "$fixture/before-ast"
"$owl" --ast "$fixture/formatted" > "$fixture/after-ast"
cmp "$fixture/before-ast" "$fixture/after-ast"
grep -Fx '; keep this comment' "$fixture/formatted" >/dev/null
grep -Fx 'x         := + 2 3' "$fixture/formatted" >/dev/null
grep -Fx 'long-name := record [' "$fixture/formatted" >/dev/null
grep -Fx '    a     : 1' "$fixture/formatted" >/dev/null
grep -Fx '    width : (+ 2 3)' "$fixture/formatted" >/dev/null
grep -Fx '    echo ((value)), echo (value : 20)' "$fixture/formatted" >/dev/null
grep -F ' \' "$fixture/formatted" >/dev/null
awk 'length > 79 { exit 1 }' "$fixture/formatted"

# Template fragments such as (~f) do not parse alone; formatting keeps them.
printf 'command call f {\n    `(~f)\n}\n' > "$fixture/template.owl"
"$owl" --format "$fixture/template.owl" | grep -F '`(~f)' >/dev/null

# Formatting stdout contains only source, including when the source prints.
[ "$(printf 'echo 42\n' | "$owl" --format -)" = 'echo 42' ]

if printf '(\n' | "$owl" --format - > "$fixture/output" 2> "$fixture/error"; then
    exit 1
fi
test ! -s "$fixture/output"
grep -F '<stdin>' "$fixture/error" >/dev/null

[ "$("$owl" --run --no-eval "$script_dir/compatibility_tests/fixtures/class-composition.owl")" = 'record
42' ]

cat > "$fixture/structural.owl" <<'owl'
struct Quantity [amount Number, unit String : "items"]
struct SameShape amount Number unit String
struct Empty []
made := Quantity (amount : 42)
plain := record [amount : 42, unit : "items"]
assert (== made plain)
assert (is made SameShape)
assert (is plain Quantity)
assert (is (record [amount : 42, unit : "items", extra : true]) Quantity)
assert (not (is (record [amount : "42", unit : "items"]) Quantity))
assert (not (is (record [amount : 42]) Quantity))
assert (== (Empty) (record []))
assert (is plain Empty)
assert (not (is 42 Empty))
assert (== (class-name (class-of made)) "Quantity")
assert (== (class-name (value-class made)) "record")
assert (== (tostring made) (tostring plain))
assert (== (to-source made) (to-source plain))
generic measure Object -> Int
method measure value Record { 0 }
method measure value Quantity { 42 }
assert (== (measure made) 42)
assert (== (measure plain) 42)
assert (== (measure (record [unrelated : true])) 0)
owl
"$owl" --run --no-eval "$fixture/structural.owl"
"$owl" --run "$fixture/structural.owl"

# A snapshot produced by Owl before constructors returned plain records.
cat > "$fixture/legacy-struct.owl" <<'owl'
use owl.Pickle as pickle
arguments := into-list (args)
path := arguments.0
loaded := pickle.load path
assert (== loaded (record [x : 42]))
assert (== (class-name (value-class loaded)) "record")
owl
"$owl" --run "$fixture/legacy-struct.owl" -- "$script_dir/compatibility_tests/fixtures/legacy-struct.pkl"

for source in 'class Old [] {}' 'old := class Old [] {}' 'echo (class Old [] {})'; do
    if printf '%s\n' "$source" |
        "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error"; then
        exit 1
    fi
    grep -F 'class expects bracketed fields' "$fixture/error" >/dev/null
done

for source in 'old := class Old [amount Number]' 'echo (class Old (& Number Int))' \
    'eval "old := class Old [amount Number]"' 'declare-class Old [] []'; do
    if printf '%s\n' "$source" |
        "$owl" --run - > "$fixture/output" 2> "$fixture/error"; then
        exit 1
    fi
    grep -F 'declarations belong at file scope' "$fixture/error" >/dev/null
done

for factory in make-class make-field-class; do
    if printf '%s "Old" [] []\n' "$factory" |
        "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error"; then
        exit 1
    fi
    grep -F "unknown name: $factory" "$fixture/error" >/dev/null
done

cat > "$fixture/types.owl" <<'owl'
generic choose Object Object -> Object
method choose left Number right Number { + left right }
method choose left Number right String { right }
method choose left (List Number) right Number { + left.0 right }
method choose left right Boolean { right }
method choose left Object right { nothing }

fun identity value { value }
fun apply-one operation value { operation value }
fun decrement value { - value 1 }
fun greet -> String { ^ "Hello" }
fun greetings -> (List String) {
    ; Keep a multiline typed block in the formatter round trip.
    ^ [(greet)]
}

assert (== (choose 40 2) 42)
assert (== (choose 40 "text") "text")
assert (== (choose [40] 2) 42)
assert (== (choose "text" true) true)
assert (== (apply-one identity "text") "text")
assert (== (decrement (apply-one identity 43)) 42)
assert (== (greetings).0 "Hello")
assert (== (to-text (List (List Number))) "(List (List Number))")
assert (supports 40 choose)
owl
"$owl" --run --no-eval "$fixture/types.owl"
"$owl" --format "$fixture/types.owl" > "$fixture/types-formatted"
"$owl" --ast "$fixture/types.owl" > "$fixture/before-ast"
"$owl" --ast "$fixture/types-formatted" > "$fixture/after-ast"
cmp "$fixture/before-ast" "$fixture/after-ast"

reject_with_type_error() {
    message=$1
    if "$owl" --emit-ir - - > "$fixture/output" 2> "$fixture/error"; then
        return 1
    fi
    test ! -s "$fixture/output"
    grep -F "$message" "$fixture/error" >/dev/null
}

reject_with_type_error 'no applicable method for - on (String Int)' <<'owl'
fun decrement value { - value 1 }
decrement "text"
owl

reject_with_type_error 'expected Number, got String' <<'owl'
values (List Number) := [1 "text"]
owl

reject_with_type_error 'ambiguous methods for choose' <<'owl'
generic choose Object Object -> Object
method choose left Number right { left }
method choose left right Number { right }
choose 1 2
owl

reject_with_type_error 'no applicable method for choose' <<'owl'
generic choose Object Object -> Object
method choose left Number right String { right }
choose 1 true
owl

"$owl" --run - <<'owl'
value Number := 42
; Evaluated code may assign a binding it receives only a value of its type.
caught := try { eval "value = \"text\"" } catch error { error }
unless (is caught Tuple) { fail "expected an eval error" }
assert (== caught.0 'runtime-error)
assert (== value 42)
owl

reject_with_type_error 'expected String, got Int' <<'owl'
fun increment value { + value 1 }
result String := increment 41
owl

reject_with_type_error 'expected String, got Int' <<'owl'
fun greet -> String { ^ 42 }
greet
owl

reject_with_type_error 'expected Number, got String' <<'owl'
struct Counter count Number
counter := Counter "text"
owl

"$owl" --run --no-eval - <<'owl'
struct Value amount Number
value := Value 40
method + left Number right Value { + left right.amount }
assert (== (+ 2 value) 42)
assert (== (+ 20 22) 42)
owl

# Compile the structural declarations and arithmetic documentation fixture without eval.
cp "$script_dir/compatibility_tests/fixtures/docs-oops-01-records-and-structural-classes.owl" \
    "$fixture/oops.owl"
"$owl" --run --no-eval "$fixture/oops.owl"

"$owl" --run --no-eval - <<'owl'
generic combine Self Self -> Self
method combine left Number right Number { + left right }
class Combinable combine
method combine left Combinable right Combinable { left }
assert (is Number Combinable)
assert (not (is String Combinable))
assert (== (combine 20 22) 42)
value Combinable := 42
assert (== (combine value 0) 42)

fun numeric value Algebraic { value }
assert (== (numeric 2) 2)
assert (is String Stringable)
assert (is List Sized)
assert (is Number Ordered)
owl

reject_with_type_error 'expected String, got Int' <<'owl'
generic title Self -> String
method title self Number { 4 }
owl

reject_with_type_error 'expected Number, got String' <<'owl'
fun use-string operation (String -> String) { operation "value" }
fun number-label value Number -> String {
    tostring value
}
use-string number-label
owl

# The repl keeps definitions in an environment shared by every eval.
repl="$fixture/repl"
printf 'counter := 40\n+ counter 2\ncounter = + counter 1\ncounter\n' |
    "$owl" --repl > "$repl" 2>&1
grep -q '^>> nothing$' "$repl" &&
    grep -q '^>> 42$' "$repl" &&
    grep -q '^>> 41$' "$repl" ||
    { echo "repl environment test failed"; cat "$repl"; exit 1; }

# Procedures and reader commands remain defined across REPL submissions.
"$owl" --repl > "$repl" 2>&1 <<'owl'
fun answer { ^ 100 }
(answer)
fun original { ^ (answer) }
command forty-two { `(+ 40 2) }
forty-two
postfix-command plus-by left right { `(+ ~left ~right) }
40 plus-by 3
fun answer { ^ 101 }
(answer)
(original)
counter := 50
fun step { counter += 1 }
(step)
counter
fun produce input { ^ (+ input 1) }
fun use-old input { ^ (produce input) }
fun produce input { ^ "different" }
+ (use-old 50) 1
owl
grep -q '^>> 100$' "$repl" &&
    grep -q '^>> 42$' "$repl" &&
    grep -q '^>> 43$' "$repl" &&
    grep -q '^>> 101$' "$repl" &&
    grep -q '^>> 51$' "$repl" &&
    grep -q '^>> 52$' "$repl" &&
    test "$(grep -c '^>> 100$' "$repl")" -eq 2 ||
    { echo "repl declaration test failed"; cat "$repl"; exit 1; }

# Explicit environments preserve compiled dependencies and live bindings.
"$owl" --run - <<'owl'
scope := (make-environment)
other := (make-environment)
assert (== (eval "counter := 40\nfun increment { counter += 1\n^ counter }\n(increment)\ncounter" scope) 41)
increment := eval "increment" scope
environment-define other "increment" increment
assert (== (eval "(increment)" other) 42)
assert (== (eval "counter" scope) 42)

eval "fun helper form { `(+ ~form 2) }" scope
eval "command add-two form { helper form }" scope
eval "fun helper form { `(+ ~form 3) }" scope
assert (== (eval "(add-two 40)" scope) 42)

failed := try {
    eval "fun increment { ^ 99 }\nfail \"stop\"" scope
    false
} catch error { true }
assert failed
assert (== (eval "(increment)" scope) 43)
owl

postfix_source="$fixture/postfix/main.owl"
mkdir -p "$fixture/postfix"
cat > "$postfix_source" <<'owl'
fun calculate input {
    value Number := input
    value += + 1 2
    value *= 4
    value /= 2
    value -= -1
    value
}
assert (== (calculate 2) 11)
assert (== (40 plus-by 2) 42)
postfix-command plus-by left right { `(+ ~left ~right) }

state := record [(value : 40)]
state.value += 2
assert (== state.value 42)
owl
"$owl" --run --no-eval "$postfix_source"
cat >> "$postfix_source" <<'owl'
assert (== (eval "40 plus-by 2") 42)
eval "state.value -= 2"
assert (== state.value 40)
owl
"$owl" --run "$postfix_source"

"$owl" --run --no-eval - <<'owl'
use owl.Css

fun stylesheet accent {
    Css.css {
        .card { --accent : accent }
        #hero { margin : 0 }
        media "print" {
            ".card > p" { color : "black" }
        }
    }
}

expected := ".card {\n    --accent: teal;\n}\n#hero {\n    margin: 0;\n}\n@media print {\n.card > p {\n    color: black;\n}\n}\n"
assert (== (stylesheet "teal") expected)
assert (== (syntax-symbol-name '.card) ".card")
assert (== (syntax-atom-text '".card > p") ".card > p")
owl

"$owl" --run --no-eval - <<'owl'
use owl.Html

fun page name {
    Html.html {
        lang : "en"
        head {
            meta { charset : "utf-8" }
            title { name }
            style { "p > a { color: teal; }" }
        }
        body {
            input { disabled : true, required : false, aria-hidden : false }
            custom-element { data-name : name }
            p { [name (Html.tag "br" {})], (if false "hidden"), "next" }
        }
    }
}

make-doctype := Html.doctype
assert (== (tostring (make-doctype)) "<!doctype html>")
assert (== (tostring (page "<&")) "<html lang=\"en\"><head><meta charset=\"utf-8\"><title>&lt;&amp;</title><style>p > a { color: teal; }</style></head><body><input disabled aria-hidden=\"false\"><custom-element data-name=\"&lt;&amp;\"></custom-element><p>&lt;&amp;<br>next</p></body></html>")
assert (== (tostring (Html.fragment { (Html.comment "a note"), hr {} })) "<!--a note--><hr>")
assert (== (tostring (Html.tag "IMG" { alt : "test" })) "<IMG alt=\"test\">")
assert (== (tostring (Html.fragment { textarea { "\n<&" } })) "<textarea>\n\n&lt;&amp;</textarea>")
assert (== (tostring (try { Html.fragment { br { "invalid" } } } catch err { err })) "br cannot have children")
assert (== (tostring (try { Html.fragment { script { "</ScRiPt>" } } } catch err { err })) "closing tag in script text")
owl

dispatch_source="$fixture/project/src/dispatch.owl"
dispatch_ir="$fixture/dispatch.ll"
cat > "$dispatch_source" <<'owl'
generic scored Self -> Int
method scored value Number -> Int {
    when (== value 0) { raise "zero" }
    10
}
fun score value Number -> Int { scored value }
assert (== (score 1) 10)
assert (== (score 1.5) 10)
assert (== (try { score 0 } catch error { error }) "zero")

register-typed-method scored [Int] (lambda value Int -> Int { 20 })
assert (== (score 1) 20)
assert (== (score 1.5) 10)
register-typed-method scored [Number] (lambda value Number -> Int { 30 })
assert (== (score 1.5) 30)
assert (== (score 1) 20)
echo "dispatch checked"
owl
[ "$("$owl" --run --no-eval --emit-ir "$dispatch_ir" "$dispatch_source")" = 'dispatch checked' ]
# A checked method can be called by name, while an already compiled caller
# still sees a later implementation.
optimized_source="$fixture/project/src/optimized.owl"
optimized_ir="$fixture/optimized.ll"
cat > "$optimized_source" <<'owl'
generic choose-value Object -> Int
method choose-value value Int -> Int { 10 }
fun selected value Int -> Int {
    "unused optimizer probe"
    if true (choose-value value) else 88
}
assert (== (selected 1) 10)
register-typed-method choose-value [Int] (lambda value Int -> Int { 20 })
assert (== (selected 1) 20)
echo (selected 1)
owl
[ "$("$owl" --run --no-eval --emit-ir "$optimized_ir" "$optimized_source")" = 20 ]
# Focus on this call's body so a direct call elsewhere cannot satisfy the test.
sed -n '/^define .*selected/,/^}/p' "$optimized_ir" > "$fixture/selected.ll"
grep -q 'call ptr @"owl.lambda\.' "$fixture/selected.ll"


native_source="$fixture/project/src/native-scalars.owl"
native_ir="$fixture/native-scalars.ll"
cat > "$native_source" <<'owl'
fun increment value Int -> Number { number-add value 1 }
assert (== (increment 2305843009213693951) 2305843009213693952)
assert (== (number-subtract -2305843009213693952 1) -2305843009213693953)
assert (== (number-multiply 1073741824 4294967296) 4611686018427387904)
assert (== (number-add 2 0.5) 2.5)
assert (< -2305843009213693952 -1)
fun carry-real value Number -> Number { value }
assert (== (to-source (carry-real 0.0)) "0.0")
assert (== (to-source (carry-real -0.0)) "-0.0")
assert (== (to-source (number-divide 0.0 -1.0)) "-0.0")
assert (== (carry-real 0.1) 0.1)
assert (== (number-add 0.5 0.25) 0.75)
assert (== (number-multiply (real-power 2.0 -300) (real-power 2.0 300)) 1.0)
assert (== (length "") 0)
assert (== (length "界界") 2)
assert (== (join-text "a\0" "b") "a\0b")
assert (== (record [short : "value"]).short "value")

values := [1 2]
extended := append values 3
assert (== values [1 2])
assert (== extended [1 2 3])
assert (== [1 2] [1.0 2.0])
shared-list := &+ [1 2]
snapshot := @ shared-list
$append-list-ref shared-list 3
assert (== snapshot [1 2])
assert (== (@ shared-list) [1 2 3])

struct Holder item &+Int
owner &+Int := &+ 1
wrapped := Holder owner
assert (is wrapped Holder)
assert (is wrapped Holder)

generic select-item Object -> Int
method select-item value Object -> Int { 1 }
fun selected value { select-item value }
assert (== (selected values) 1)
assert (== (selected values) 1)
register-typed-method select-item [List] (lambda value List -> Int { 2 })
assert (== (selected values) 2)
owl
"$owl" --run --no-eval --emit-ir "$native_ir" "$native_source"
grep -F 'ptrtoint ptr' "$native_ir" >/dev/null
# Annotations are checked statically, so the compiled program checks none.
if grep -F 'md_check_annotation' "$native_ir" >/dev/null; then
    exit 1
fi

if "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error" <<'owl'
echo (number-multiply 2305843009213693951 8)
owl
then
    exit 1
fi
grep -F 'integer overflow' "$fixture/error" >/dev/null

# A declared result is checked when the program compiles, never while it runs.
[ "$("$owl" --run --no-eval - <<'owl'
fun result -> Int { 42 }
name := Int
declare-type name String
echo (result)
owl
)" = 42 ]

if "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error" <<'owl'
values := [[(&^ 1)]]
copy := values
owl
then
    exit 1
fi
grep -F 'unique reference must be moved' "$fixture/error" >/dev/null

integer_source="$fixture/project/src/integer-functions.owl"
integer_ir="$fixture/integer-functions.ll"
cat > "$integer_source" <<'owl'
fun next value Int -> Int { + value 1 }
fun sum n Int -> Int {
    index Int := 0
    total Int := 0
    while (< index n) {
        when (== (% index 2) 0) { total += index }
        index = next index
    }
    total
}
assert (== (sum 10) 20)
assert (== (sum 0) 0)

fun fib n Int -> Int {
    when (< n 2) { ^ n }
    + (fib (- n 1)) (fib (- n 2))
}
assert (== (fib 10) 55)
fun quotient n Int d Int -> Int { // n d }
fun remainder n Int d Int -> Int { % n d }
assert (== (quotient -7 3) -3)
assert (== (quotient 7 -3) -3)
assert (== (remainder -9223372036854775808 -1) 0)
fun increment n Number -> Number { + n 1 }
assert (== (increment 2) 3)
assert (== (increment 2.5) 3.5)

fun identity n Int -> Int { n }
raised := try { raise 42 } catch caught { caught }
unless (is raised Int) { fail "expected the raised number" }
assert (== (error-details (identity raised)) (error-details raised))

counter := 0
fun update-counter n Int -> Int {
    counter = n
    n
}
assert (== (update-counter 42) 42)
assert (== counter 42)

register-typed-method + [Int Int] (lambda a Int b Int -> Int { 99 })
assert (== (next 1) 99)
assert (== (sum 10) 99)
owl
"$owl" --run --no-eval --emit-ir "$integer_ir" "$integer_source"
sed -n '/^define internal i64 @"owl.native-int\./,/^}/p' "$integer_ir" > "$fixture/native-functions"
grep -F ' = phi i64 ' "$fixture/native-functions" >/dev/null
grep -F 'call i64 @"owl.native-int.' "$fixture/native-functions" >/dev/null
grep -F '@llvm.sadd.with.overflow.i64' "$fixture/native-functions" >/dev/null
if grep -F '@"md_' "$fixture/native-functions" >/dev/null; then
    exit 1
fi

if "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error" <<'owl'
fun increment n Int -> Int { + n 1 }
fun outer n Int -> Int { increment n }
echo (outer 9223372036854775807)
owl
then
    exit 1
fi
grep -F 'integer overflow' "$fixture/error" >/dev/null
grep -F 'at increment ' "$fixture/error" >/dev/null
grep -F 'at outer ' "$fixture/error" >/dev/null

# Overflow in a method a native region selected replays through the boxed path.
if "$owl" --run --no-eval - > "$fixture/output" 2> "$fixture/error" <<'owl'
generic scale Self -> Int
method scale n Int -> Int { * n 4611686018427387904 }
fun scaled n Int -> Int { scale n }
echo (scaled 2)
owl
then
    exit 1
fi
grep -F 'integer overflow' "$fixture/error" >/dev/null
grep -F 'at <lambda> ' "$fixture/error" >/dev/null
grep -F 'at scaled ' "$fixture/error" >/dev/null
