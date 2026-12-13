#include "jit/jit.hpp"
#include "eval_internal.hpp"
#include "jit/native.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <future>

TEST_CASE("Commands splice caller syntax without capturing command bindings")
{
    const auto source = R"owl(
command choose form {
    temporary := true
    when temporary { ^ form }
}
fun choose-value temporary {
    choose (+ temporary 2)
}
choose-value 40
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    const auto ir = owl::compile_ir(Read(source), false);
    CHECK(ir.find("owl.fun.choose-value") != std::string::npos);
    CHECK(ir.find("md_eval") == std::string::npos);
    CHECK(ir.find("owl.fun.choose\"") == std::string::npos);
    CHECK_THROWS(owl::compile_ir(Read("eval '(+ 1 2)"), false));
}

TEST_CASE("Compiled eval reuses lexical bindings and builds syntax from data")
{
    const auto source = R"owl(
fun twice n { + n n }
x := 20
form := list 'twice x
assert (== (eval form) 40)
eval (read "(+ x (twice 11))")
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK(owl::eval(Read("eval '(eval '(+ 2 3))")) == Object{Number{5}});
}

TEST_CASE("Dynamic eval raises catchable diagnostics and preserves raised values")
{
    const auto source = R"owl(
syntax := try { eval ")" } catch error { error }
unless (is syntax Tuple) { fail "expected a pair" }
assert (== syntax.0 'syntax-error)
assert (== syntax.1 "1:1: expected an expression")
assert (== (try { eval (read ")") } catch error { error }) syntax)
unbound := try { eval "missing-name" } catch error { error }
unless (is unbound Tuple) { fail "expected a pair" }
assert (== unbound.0 'runtime-error)
assert (== unbound.1 "unknown name: missing-name")
runtime := try { eval "[].1" } catch error { error }
unless (is runtime Tuple) { fail "expected a pair" }
assert (== runtime.0 'runtime-error)
message := runtime.1
unless (is message String) { fail "expected a message" }
assert (< 0 (length message))
assert (== (try { eval "raise nothing" } catch error { error }) nothing)
assert (== (try { eval "fail \"explicit\"" } catch error { error }) "explicit")
eval "(+ 20 22)"
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK_THROWS_WITH(owl::eval(Read("eval \")\"")), "1:1: expected an expression");
}

TEST_CASE("Shared aliases, unique moves, and weak expiry work in compiled code")
{
    const auto source = R"owl(
owner := shared 1
observer := weak owner
alias := owner
alias = 7
assert (== (@ owner) 7)
owner @@= nothing
assert (not (== (lock observer) nothing))
alias @@= nothing
assert (== (lock observer) nothing)
first := unique 40
second := move first
assert (== first nothing)
second = (+ (@ second) 2)
@ second
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK_THROWS(owl::eval(Read("x := unique 1\ny := x")));
}

TEST_CASE("Borrowed reference parameters mutate the caller's binding")
{
    CHECK(owl::eval(Read(R"owl(
struct Reader [index Number : 0]
fun next reader (Ref Reader) { reader.index = + reader.index 1 }
reader := Reader 40
copy := reader
alias (Ref Reader) := ref reader
next alias
next (ref reader)
assert (== copy.index 40)
reader.index
)owl")) == Object{Number{42}});

    CHECK_THROWS(owl::eval(Read(R"owl(
fun escaped {
    value := 42
    ref value
}
@ (escaped)
)owl")));

    CHECK_THROWS(owl::eval(Read(R"owl(
value Number := 42
alias := ref value
alias = "wrong"
)owl")));
}

TEST_CASE("Reference type applications check the ownership kind and element type")
{
    CHECK(owl::eval(Read(R"owl(
owner &+Number := &+ 40
observer &!Number := &! owner
cell &^Number := &^ 2
assert (is observer &!Number)
assert (is owner (&+))
assert (is (&^ 2) (&^))
assert (== (to-source &!Number) "&!Number")
base Number := 40
borrow &Number := & base
assert (is borrow &Number)
borrow = 40
held := lock observer
unless held { fail "the owner is gone" }
+ (@ held) (@ cell)
)owl")) == Object{Number{42}});
    CHECK_THROWS(owl::eval(Read("owner &+Number := &+ \"wrong\"")));
    CHECK_THROWS(owl::eval(Read("owner &^Number := &+ 42")));
}

TEST_CASE("Commands can select syntax using compile-time conditions")
{
    const auto source = R"owl(
command maybe forms... {
    when (== (length forms) 0) { ^ 41 }
    forms.0
}
+ (maybe) (maybe 1)
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("The owl prelude provides lazy conditionals and logic")
{
    const auto source = R"owl(
calls := shared 0
fun counted calls value {
    calls = (+ (@ calls) 1)
    value
}
assert (== (if true 42 else (fail "else evaluated")) 42)
assert (== (if false (fail "then evaluated")) nothing)
assert (== (and (counted calls 9) false (fail "and did not short circuit")) false)
assert (== (or false (counted calls 7) (fail "or did not short circuit")) 7)
assert (== (and) true)
assert (== (or) false)
assert (> 2 1)
@ calls
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{2}});
    const auto ir = owl::compile_ir(Read(source), false);
    CHECK(ir.find("md_eval") == std::string::npos);
    CHECK(owl::eval(Read("eval '(if false 1 else 42)")) == Object{Number{42}});
}

TEST_CASE("Program definitions can override prelude commands")
{
    CHECK(owl::eval(Read("command if xs... { 42 }\n(if)")) == Object{Number{42}});
}

TEST_CASE("The owl cond command splices only the selected clause at runtime")
{
    const auto source = R"owl(
fun choose value {
    picked := cond {
        (== value 1) : { ^ 21 }
        (== value 2) : nothing
        (== value 3) : { fail "unexpected branch" }
        true : 42
    }
    assert (not (== value 1))
    picked
}
assert (== (choose 1) 21)
assert (== (choose 2) nothing)
assert (== (choose 4) 42)
assert (== (cond {}) nothing)
cond {
    false : (fail "unexpected branch")
    true : (+ 20 22)
    (fail "unexpected condition") : 0
}
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK(owl::compile_ir(Read(source), false).find("md_eval") == std::string::npos);
    CHECK_THROWS_WITH(owl::eval(Read("cond { + 1 2 }")), "cond expects condition : body");
}

TEST_CASE("owl raises preserve values and unwind to the nearest catch")
{
    const auto source = R"owl(
fun descend count payload {
    when (== count 0) { raise payload }
    descend (- count 1) payload
}
fun early-return {
    try { ^ 41 } catch error { fail "unexpected catch" }
    fail "try swallowed return"
}
assert (== (early-return) 41)
state := 0
payload := shared 42
try {
    try {
        state = 1
        descend 40 payload
        fail "continued after raise"
    } catch error {
        assert (== state 1)
        raise error
    }
} catch error {
    assert (== error payload)
    unless (is error &+Number) { fail "expected the raised reference" }
    assert (== (@ error) 42)
}
error := "outer"
assert (== (try { raise nothing } catch error { error }) nothing)
assert (== error "outer")
assert (== (try { fail "message" } catch error { error }) "message")
assert (== (try { 42 } catch error { fail "unexpected catch" }) 42)
fun recover {
    try { raise 42 } catch error { ^ error }
    fail "catch swallowed return"
}
(recover)
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK(owl::compile_ir(Read(source), false).find("md_eval") == std::string::npos);
    CHECK(owl::eval(Read("try { eval (read \"raise 42\") } catch error { error }")) == Object{Number{42}});
    CHECK(owl::eval(Read("try { [].1 } catch error { error }")) ==
          Object{String{"list index 1 out of range (size 0)"}});
    CHECK_THROWS_WITH(owl::eval(Read("try { number-floor-divide 1 0 } catch error { 0 }")),
                      "integer division by zero");
    CHECK_THROWS_WITH(owl::eval(Read("raise \"unhandled\"")), "unhandled");
    CHECK_THROWS_WITH(owl::compile_ir(Read("try {} catch 1 {}")), "catch binding must be a symbol");
}

TEST_CASE("Prelude iterators are independent and stay exhausted")
{
    const auto source = R"owl(
first := items [false 0 42]
second := items [9]
assert (== (first) false)
assert (== (second) 9)
assert (== (first) 0)
assert (== (second) nothing)
assert (== (first) 42)
assert (== (first) nothing)
assert (== (first) nothing)
empty := items []
assert (== (empty) nothing)
next := range -2 1
assert (== (next) -2)
assert (== (next) -1)
assert (== (next) 0)
assert (== (next) nothing)
assert (== (next) nothing)
empty-range := range 1 0
assert (== (empty-range) nothing)
true
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Boolean{true}});
    CHECK_THROWS_WITH(owl::eval(Read("[nothing 8]")), "a list cannot hold nothing");
    CHECK_THROWS_WITH(owl::eval(Read("append [8] nothing")), "a list cannot hold nothing");
}

TEST_CASE("For consumes any iterator up to the first nothing")
{
    const auto source = R"owl(
seen := shared []
save := lambda value { seen = (append (@ seen) value) }
for value (items [false 0]) { save value }
for value (range 2 5) { save value }
for value (items []) { fail "called for empty iterator" }
calls := shared 0
custom := lambda {
    calls = (+ (@ calls) 1)
    if (== (@ calls) 1) "last" else nothing
}
assert (== (for value custom { save value }) nothing)
assert (== (@ calls) 2)

value := 99
total := 0
for value (range 1 4) { total += value }
assert (== total 6)
assert (== value 99)

fun first-match {
    for value (range 0 5) {
        when (== value 2) { ^ value }
    }
    nothing
}
assert (== (first-match) 2)
@ seen
)owl";
    const Object expected = List{{Boolean{false}, Number{0}, Number{2}, Number{3}, Number{4}, String{"last"}}};
    CHECK(owl::eval(std::string_view(source)) == expected);
    CHECK(owl::compile_ir(Read(source), false).find("md_eval") == std::string::npos);
}

TEST_CASE("Pair lists stay lists, record builds records, and classes list their fields")
{
    const auto source = R"owl(
pairs := [(pair (symbol "x") 1), (pair (symbol "y") 2)]
assert (is pairs List)
assert (== (length pairs) 2)
assert (is (list (pair (symbol "x") 1) (pair (symbol "y") 2)) List)
point := record [x : 1, y : 2]
assert (is point Record)
assert (== point.y 2)
assert (== (record pairs) point)

class Point [x Number, y Number]
assert (is point Point)
assert (not (is (record [x : 1]) Point))

generic area Self -> Number
struct Square x Number side Number
method area shape Square -> Number { * shape.side shape.side }
class Shape [x Number] area
assert (is (Square 0 2) Shape)
assert (not (is point Shape))

assert (is (char "a") Char)
assert (== (to-source (char "a")) "(char \"a\")")
fun make-adder n { lambda value { + value n } }
((make-adder 1) 41)
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK(owl::eval(Read("fun char text { 7 }, char \"a\"")) == Object{Number{7}});
    CHECK_THROWS_WITH(owl::eval(Read("class Bad [x Int : 0]")),
                      doctest::Contains("a class field takes no default"));
    CHECK_THROWS_WITH(owl::eval(Read("class Bad [x]")), doctest::Contains("class field x requires a type"));
    CHECK_THROWS_WITH(owl::eval(Read("class Bad Self.x Int")), doctest::Contains("class Name [field Type]"));
}

TEST_CASE("Braced and bracketed records read with the @ reader command")
{
    const auto source = R"owl(
x := 2
r := @{a : x, b : (+ x 40)}
assert (== r.a 2)
assert (== r.b 42)
assert (== @{a : 1}.a 1)
assert (== @[a : 1].a 1)
s := @[a : x]
assert (== s.a 2)
assert (is @{} Record)
assert (is @[] Record)
fun first value { value.a }
assert (== (first @{a : 42}) 42)
assert (== (first @[a : 42]) 42)
values := [@{a : 1} @[a : 2]]
assert (== values.0.a 1)
assert (== values.1.a 2)
assert (== @[b : 2].b 2)
mixed := @{3, a : 1}
assert (== mixed.0 3)
assert (== mixed.a 1)
assert (== (eval "@{a : 1}") @{a : 1})
assert (== (eval "@[a : 1]") @[a : 1])
assert (== (record {a : 5}).a 5)
assert (== (record [a : 5]).a 5)
cell := &+ 40
assert (== (@ cell) 40)
assert (== (% 7 2) 1)
mm := match @{a : 7} {
    @[a : v] : v
    _ : 0
}
assert (== mm 7)
nn := match @[a : 8] {
    @{a : v} : v
    _ : 0
}
assert (== nn 8)
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK_THROWS_WITH(owl::eval(Read("r := @{a : 1}\nr.b")),
                      doctest::Contains("has no field b"));
    CHECK_THROWS_WITH(owl::eval(Read("r := @[a : 1]\nr.b")),
                      doctest::Contains("has no field b"));
}

TEST_CASE("Printed record source evaluates to the original value")
{
    const auto value = owl::eval(Read(R"owl(
record [
    z : ["a\"b" "\\(" "\n" true '(+ 1 2) 'xs.0]
    "text key" : (record [42])
    7 : (symbol "two words")
    scale : (/ 1 3)
    special : [(/ 0 0) (/ 1 0) (/ -1 0)]
]
)owl"));
    const auto source = owl::display(value);
    CHECK(source.starts_with("(record ["));
    CHECK(owl::eval(Read(source)) == value);
    CHECK(owl::display(Record{}) == "(record [])");
    CHECK(owl::eval(Read(R"(to-source "hello")")) == Object{String{R"("hello")"}});
    CHECK_THROWS_WITH(owl::display(SharedRef{std::make_shared<SharedCell>(Nothing{})}),
                      "value cannot be printed as owl source");

    const Object tiny = Number{std::numeric_limits<double>::denorm_min()};
    CHECK(owl::eval(Read(owl::display(tiny))) == tiny);
}

TEST_CASE("Prelude stream records share their cursor across aliases")
{
    const auto program = Read(R"owl(
assert (== stdout stdout)
assert (== stdin stdin)
input := open-string-stream "first\n\nlast"
alias := input
assert (== (stream-read input) "first")
assert (== (stream-read alias) "")
assert (== (stream-read input) "last")
assert (== (stream-read alias) nothing)
alias.write "more\n"
assert (== (stream-read input) "more")
stream-write input "again"
stream-read alias
)owl");
    CHECK(owl::eval(program) == Object{String{"again"}});
}

TEST_CASE("Functions bind named arguments and evaluate omitted defaults")
{
    const auto source = R"owl(
fun vec3 x (y : 69) (z : 20) {
    record [x : x, y : y, z : z]
}
point := vec3 10 (z : 20) (y : 3)
assert (== point.x 10)
assert (== point.y 3)
assert (== point.z 20)
default-point := vec3 (x : 10)
assert (== default-point.y 69)
assert (== default-point.z 20)
assert (== (vec3 10 3 20) point)
assert (== (eval '(vec3 10 (z : 20) (y : 3))) point)
alias := vec3
assert (== (alias (z : 20) (y : 3) (x : 10)) point)

fun flags first (second : first) { list first second }
assert (== (flags (== 2 2)) [true true])
assert (== (flags true (second : false)) [true false])
assert (== (to-source '(flags true (second : false))) "'(flags true (second : false))")
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Struct declarations accept field lists and inline default values")
{
    const auto source = R"owl(
struct Reader [
    source String
    index Number : 0
    parts (List String)
]
struct InlineReader \
    source String \
    (index Number : 0)

reader := Reader "source" (parts : ["part"])
assert (== reader.source "source")
assert (== reader.index 0)
assert (== reader.parts ["part"])
assert (== (Reader "source" 3 ["part"]).index 3)
assert (== (InlineReader "source").index 0)
(InlineReader "source" (index : 42)).index
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Class and struct names resolve like ordinary command names")
{
    const auto source = R"owl(
command struct forms... { 20 }
command class forms... { 22 }
result := struct TestStruct [field Number]
+ result (class TestClass)
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Int and Real keep distinct types, precision, and dispatch")
{
    const auto source = R"owl(
generic numeric-kind Self -> String
method numeric-kind self Number { "number" }
method numeric-kind self Int { "int" }
method numeric-kind self Real { "real" }
integral Int := + 9007199254740992 1
decimal Real := + 2 0.5
either Number := integral
assert (== (numeric-kind either) "int")
assert (== (numeric-kind decimal) "real")
assert (== (class-name (class-of either)) "Int")
assert (== (class-name (class-of decimal)) "Real")
assert (is Int Number)
assert (is Real Number)
assert (is Number (| Int Real))
assert (not (is String Number))
assert (is Int Algebraic)
assert (is Int Equatable)
assert (is Real Ordered)
assert (is Real Remainder)
assert (is Int FloorDivisible)
assert (is Int Exponentiable)
assert (is Real Stringable)
assert (is (+ 3 4) Int)
assert (is (/ 4 2) Real)
assert (is (** 3 2) Int)
assert (is (** 3 -2) Real)
assert (== (number-power -2 63) -9223372036854775808)
assert (== (number-power -1 9223372036854775807) -1)
assert (is (number-power 3 0.0) Real)
assert (is (// -7 2) Int)
assert (is (% 7.0 2) Real)
assert (== (number "9007199254740993") integral)
assert (is (number "2.0") Real)
assert (is integral Int)
assert (< 9007199254740992.0 integral)
assert (> integral 9007199254740992.0)
assert (!= 9007199254740992.0 integral)
assert (== 2 2.0)
items := record [(pair 2 "two")]
assert (== items.(2.0) "two")
assert (is (eval (to-source 2.0)) Real)
integral
)owl";
    const auto result = owl::eval(std::string_view(source));
    REQUIRE(result.get_if<Int>());
    CHECK(result.get_if<Int>()->value == 9007199254740993);
    CHECK_THROWS_WITH_AS(owl::builtin("number-add", {Int{INT64_MAX}, Int{1}}),
                         "integer overflow", std::runtime_error);
    CHECK_THROWS_WITH(owl::eval(std::string_view("** 2 63")), "integer overflow");
}

TEST_CASE("number parses reader spellings, and real // agrees with %")
{
    const auto source = R"owl(
assert (== (number "0x10") nothing)
assert (== (number " 12") nothing)
assert (== (number "12 ") nothing)
assert (== (number "-12") -12)
assert (== (// 1 0.1) 9)
assert (== (// -1 0.1) -10)
assert (== (+ (* (// 7.5 2) 2) (% 7.5 2)) 7.5)
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("struct from a class and record requires every declared field")
{
    const auto source = R"owl(
struct Point x Int y Int
p := Point 1 2
struct (class-of p) (record [x : 1])
)owl";
    CHECK_THROWS_WITH(owl::eval(std::string_view(source)), "missing field: y");
}

TEST_CASE("A struct cannot take a built-in type name")
{
    CHECK_THROWS_WITH(owl::eval(std::string_view("struct Int value\n42")), "reserved type name Int");
}

TEST_CASE("Additional numeric operators support equality, negatives, and fractional operands")
{
    const auto source = R"owl(
assert (<= 42 42)
assert (>= 42 42)
assert (<= -1 0)
assert (>= 0 -1)
assert (not (<= 2 1))
assert (not (>= 1 2))
assert (not (<= (/ 0 0) 0))
assert (not (>= 0 (/ 0 0)))
assert (!= [1 2] [1 3])
assert (not (!= [1 2] [1 2]))
assert (== (% -7.5 2) -1.5)
assert (== (// -7 2) -4)
assert (== (** 9 0.5) 3)

struct OperatorValue amount Number
method <= left OperatorValue right Number { <= left.amount right }
method != left OperatorValue right Number { != left.amount right }
method ** left OperatorValue right Number { OperatorValue (** left.amount right) }
assert (<= (OperatorValue 2) 3)
assert (not (!= (OperatorValue 2) 2))
assert (== (** (OperatorValue 2) 3).amount 8)
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
    CHECK_THROWS_WITH(owl::eval(std::string_view("<= 1 \"text\"")),
                      "no applicable method for <= on (Int String)");
}

TEST_CASE("Field assignment updates records through their bindings")
{
    const auto source = R"owl(
settings := record [nested : (record [amount : 1])]
original := settings
settings.nested.amount = 100
settings.enabled = true
assert (== original.nested.amount 1)
assert (== settings.nested.amount 100)
assert settings.enabled

typed (Record Symbol Number) := record [count : 1]
typed.count = 2
struct Counter count Number
counter := Counter 1
counter.count = typed.count
+ settings.nested.amount counter.count
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{102}});
    CHECK_THROWS_WITH(owl::eval(std::string_view(
        "a (Record Symbol Number) := record [b : 1]\na.b = \"text\"")),
        "expected Number, got String");
    CHECK_THROWS_WITH(owl::eval(std::string_view(
        "a := record []\na.b.c = 1")), "record key not found: b");
}

TEST_CASE("Tostring dispatches through records built by constructors")
{
    const auto source = R"owl(
struct Sample value Int
struct Empty []
assert (== (tostring (Empty)) "(record [])")
assert (== (tostring (Sample 42)) "(record [(value : 42)])")
assert (is (Sample 42) ToString)
assert (is [false 42 "text"] (List ToString))
assert (is (List Number) ToString)
assert (is (Record Symbol Number) ToString)
assert (== (tostring [false 42 "text"]) "[false 42 \"text\"]")
assert (== (tostring (record [value : [false 42]])) "(record [(value : [false 42])])")
assert (== (tostring (record [z : (char "a"), a : "text"])) "(record [(a : \"text\") (z : (char \"a\"))])")
assert (== (tostring (shared 42)) "<shared reference>")
assert (== (tostring (unique 42)) "<unique reference>")
assert (== (tostring [[(unique 42)]]) "[[<unique reference>]]")

method tostring self Sample { "custom" }
assert (== (tostring [(Sample 42)]) "[custom]")
assert (== "value: \((record [sample : (Sample 42)]))" "value: (record [(sample : custom)])")
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Named values run in call order and defaults run only when omitted")
{
    const auto source = R"owl(
fun mark log value {
    log = (append (@ log) value)
    value
}
fun make log offset {
    lambda first (second : mark log (+ first offset)) (third : fail "third was supplied") {
        list first second third
    }
}
log := shared []
call := make log 10
assert (== (call (mark log 1) (third : mark log 3)) [1 11 3])
assert (== (call 0 (third : mark log 4) (second : mark log 5)) [0 5 4])
assert (== (@ log) [1 3 11 4 5])
42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("Functions report invalid named arguments")
{
    CHECK_THROWS_WITH(owl::eval(Read("fun f x { x }\nf (y : 1)")), "unknown named argument y for f");
    CHECK_THROWS_WITH(owl::eval(Read("fun f x { x }\nf (x : 1) (x : 2)")), "duplicate argument x");
    CHECK_THROWS_WITH(owl::eval(Read("fun f x { x }\nf 1 (x : 2)")), "duplicate argument x");
    CHECK_THROWS_WITH(owl::eval(Read("fun f x (y : 2) { x }\nf (y : 1)")), "missing argument x for f");
    CHECK_THROWS_WITH(owl::eval(Read("fun f x (x : 1) { x }\n(f)")), "duplicate parameter");
    CHECK(owl::eval(Read("fun f x { x }\nf (1 : 2)")) ==
          owl::eval(Read("pair 1 2")));
}

TEST_CASE("Generated IR binds named arguments for direct and indirect calls")
{
    const auto program = Read(R"owl(
fun pair first (second : first) { list first second }
alias := pair
pair 20 (second : 22)
alias (second : 22) (first : 20)
)owl");
    const auto ir = owl::compile_ir(program, false);
    CHECK(ir == owl::compile_ir(program, false));

    const auto entry = ir.find("define ptr @\"OWL_entry\"");
    REQUIRE(entry != std::string::npos);
    // Named arguments lower to private markers, and the callee binds them by key.
    const auto first_named = ir.find("call void @\"md_push_named\"", entry);
    const auto direct = ir.find("call ptr @\"owl.fun.pair\"", entry);
    const auto indirect = ir.find("call ptr @\"md_invoke_named\"", entry);
    REQUIRE(first_named != std::string::npos);
    REQUIRE(direct != std::string::npos);
    REQUIRE(indirect != std::string::npos);
    CHECK(first_named < direct);
    CHECK(direct < indirect);

    const auto next_named = ir.find("call void @\"md_push_named\"", direct);
    REQUIRE(next_named != std::string::npos);
    const auto last_named = ir.find("call void @\"md_push_named\"", next_named + 1);
    REQUIRE(last_named != std::string::npos);
    CHECK(next_named < indirect);
    CHECK(last_named < indirect);
}

TEST_CASE("Generated IR guards default expressions with an argument presence check")
{
    const auto ir = owl::compile_ir(Read(R"owl(
fun make-default { 42 }
fun optional (value : (make-default)) { value }
(optional)
)owl"), false);
    const auto begin = ir.find("define ptr @\"owl.fun.optional\"");
    REQUIRE(begin != std::string::npos);
    const auto end = ir.find("\n}", begin);
    REQUIRE(end != std::string::npos);
    const auto body = ir.substr(begin, end - begin);
    const auto bind = body.find("call ptr @\"md_bind_procedure\"");
    const auto pop = body.find("call ptr @\"md_pop_value_argument\"");
    const auto missing = body.find("icmp eq ptr");
    const auto branch = body.find("br i1");
    const auto fallback = body.find("call ptr @\"owl.fun.make-default\"");
    REQUIRE(fallback != std::string::npos);
    CHECK(bind < pop);
    CHECK(pop < missing);
    CHECK(missing < branch);
    CHECK(branch < fallback);
}

TEST_CASE("Read-only values and private reference reads do not allocate slots")
{
    const auto program = Read(R"owl(
fun choose condition value {
    private := &+ value
    if condition (@ private) else 7
}
assert (== (choose true 42) 42)
assert (== (choose false 42) 7)
42
)owl");
    const auto ir = owl::compile_ir(program, false);
    const auto begin = ir.find("define ptr @\"owl.fun.choose\"");
    REQUIRE(begin != std::string::npos);
    const auto end = ir.find("\n}", begin);
    REQUIRE(end != std::string::npos);
    const auto body = std::string_view(ir).substr(begin, end - begin);
    CHECK(body.contains("phi ptr"));
    CHECK_FALSE(body.contains("@\"md_slot\""));
    CHECK_FALSE(body.contains("@\"md_empty_slot\""));
    CHECK_FALSE(body.contains("@\"md_read_ref\""));
    CHECK(owl::eval(program) == Object{Int{42}});
}

TEST_CASE("Local reference storage is preserved when a reference can escape")
{
    CHECK(owl::eval(Read(R"owl(
fun local-write value {
    private := &+ value
    private = + (@ private) 1
    @ private
}
fun escaped value {
    reference := &+ value
    lambda { @ reference }
}
fun exposed {
    reference := &+ 0
    eval "reference = 42"
    @ reference
}
assert (== (local-write 41) 42)
get := escaped 42
assert (== (get) 42)
(exposed)
)owl")) == Object{Int{42}});
}

TEST_CASE("Compiled constants retain exact bytes and validate cached types on each call")
{
    CHECK(owl::eval(Read(R"owl(
fun bytes { "a\0b" }
fun accepts value Object -> Boolean { is value (List Int) }
assert (== (bytes) (join-text "a" (join-text (byte 0) "b")))
assert (== (length (bytes)) 3)
assert (== (bytes).2 (char "b"))
assert (accepts [9223372036854775807])
assert (not (accepts ["text"]))
assert (accepts [1])
true
)owl")) == Object{Boolean{true}});
}

TEST_CASE("Symbolic reference operations preserve ownership semantics")
{
    CHECK(owl::eval(Read(R"owl(
owner := shared 1
alias := owner
alias = 20
assert (== (@ owner) 20)
cell := unique 21
cell = (+ (@ cell) 1)
+ (@ owner) (@ cell)
)owl")) == Object{Number{42}});
}

TEST_CASE("Definitions, assignments and reference replacements are distinct")
{
    CHECK(owl::eval(Read(R"owl(
x := 1
{
    x := + x 39
    set x 41
    assert (== x 41)
}
assert (== x 1)
fun hello r &Int { r = 32 }
hello (ref x)
assert (== x 32)
owner := shared 1
holder := record [nested : (record [cell : owner])]
holder.nested.cell = 2
assert (== (@ owner) 2)
holder.nested.cell @@= shared 42
assert (== (@ owner) 2)
@ holder.nested.cell
)owl")) == Object{Number{42}});

    CHECK_THROWS(owl::eval(Read("x := 1\nx := 2")));
    CHECK_THROWS(owl::eval(Read("missing = 2")));
    CHECK_THROWS(owl::eval(Read("x := 1\n= x 2")));
    CHECK_THROWS(owl::eval(Read("x := shared 1\nx = \"wrong\"")));
    CHECK_THROWS(owl::eval(Read("x := shared 1\nx @@= 2")));
}

TEST_CASE("Type guards constrain writes and writable borrows")
{
    CHECK(owl::eval(Read(R"owl(
fun hello r &Int { r = 32 }
x (| Int String) := 0
when (is x Int) { hello (ref x) }
x
)owl")) == Object{Number{32}});

    CHECK(owl::eval(Read(R"owl(
fun update r &Int { r = 42 }
fun run x (| Int String) {
    if (is x Int) { update (& x), x } else { x }
}
assert (== (run "text") "text")
run 0
)owl")) == Object{Number{42}});

    CHECK(owl::eval(Read(R"owl(
x (| Int String) := 0
when (is x Int) { x = 1, assert (== x 1) }
x = "text"
== x "text"
)owl")) == Object{Boolean{true}});

    const std::string setup = "fun hello r &Int { r = 32 }\nx (| Int String) := 0\n";
    CHECK_THROWS_WITH(owl::eval(Read(setup + "when (is x Int) { x = \"text\" }")), "expected Int, got String");
    CHECK_THROWS_WITH(owl::eval(Read(setup + "hello (ref x)")), "expected &Int, got &(| Int String)");
    CHECK_THROWS_WITH(owl::eval(Read(setup + "alias := ref x\nwhen (is x Int) { hello (ref x) }")),
                      "expected &Int, got &(| Int String)");
    CHECK_THROWS_WITH(owl::eval(Read(setup + "alias := if (is x Int) { ref x } else { nothing }\nx = \"text\"")),
                      "expected Int, got String");
}

TEST_CASE("Into-list evaluates its iterator expression once and consumes the remainder")
{
    const auto source = R"owl(
fun counted calls {
    calls = (+ (@ calls) 1)
    items [false 0 ""]
}
calls := shared 0
assert (== (into-list (counted calls)) [false 0 ""])
assert (== (@ calls) 1)
next := range 0 3
assert (== (next) 0)
assert (== (into-list next) [1 2])
assert (== (into-list next) [])
into-list (args)
)owl";
    CHECK(owl::eval(Read(source)) == Object{List{}});
    CHECK_THROWS_WITH(owl::eval(Read("(into-list)")), "wrong argument count for command into-list");
    CHECK_THROWS_WITH(owl::eval(Read("into-list (args) (args)")), "wrong argument count for command into-list");
}

TEST_CASE("Generic call sites follow method changes and rebinding")
{
    CHECK(owl::eval(R"owl(
generic kind Self -> String
method kind value Number -> String { "number" }
fun classify value { kind value }
fun repeat value times Int -> String {
    result := ""
    i := 0
    while (< i times) {
        set result (kind value)
        set i (+ i 1)
    }
    result
}

; One call site sees each scalar shape in turn.
assert (== (classify 1) "number")
assert (== (classify 1.5) "number")
assert (== (repeat 1 3) "number")

; A narrower method registered later replaces the cached choice.
register-typed-method kind [Int] (lambda value Int -> String { "int" })
assert (== (classify 1) "int")
assert (== (classify 1.5) "number")
assert (== (repeat 1 3) "int")

; Redefining a method for the same types takes effect on the next call.
register-typed-method kind [Int] (lambda value Int -> String { "int again" })
assert (== (repeat 1 3) "int again")

; A method that captures runs through the regular path.
suffix := "!"
register-typed-method kind [Int] (lambda value Int -> String { "captured\(suffix)" })
assert (== (repeat 1 3) "captured!")

; Arguments with no scalar shape, and calls without a method, keep their behavior.
assert (== (try { classify "text" } catch error { error }) "no applicable method for kind on (String)")
assert (== (try { classify [1] } catch error { error }) "no applicable method for kind on (List)")

; Rebinding a generic, which registers no method, still reaches the new generic.
generic first Self -> String
method first value Int -> String { "first" }
generic second Self -> String
method second value Int -> String { "second" }
fun call-first value Int -> String { first value }
assert (== (call-first 1) "first")
set first second
call-first 1
)owl") == Object{String{"second"}});
}

TEST_CASE("Native integer code calls the method a generic currently selects")
{
    CHECK(owl::eval(R"owl(
generic step Self Self -> Int
method step a Number b Number -> Int { 1 }
fun total n Int -> Int {
    sum := 0
    i := 0
    while (< i n) {
        set sum (+ sum (step i 2))
        set i (+ i 1)
    }
    sum
}
assert (== (total 10) 10)

; A narrower method registered later is selected on the next entry.
register-typed-method step [Int Int] (lambda a Int b Int -> Int { + a b })
assert (== (total 4) 14)

; Redefining it takes effect on the next entry too.
register-typed-method step [Int Int] (lambda a Int b Int -> Int { * a b })
assert (== (total 4) 12)

; A method without a native integer entry keeps the boxed path.
register-typed-method step [Int Int] (lambda a Int b Int -> Int { (length "abc") })
assert (== (total 4) 12)

; Recursion through a generic.
generic fib Self -> Int
method fib n Int -> Int {
    if (< n 2) n else (+ (fib (- n 1)) (fib (- n 2)))
}
fun fib-of n Int -> Int { fib n }
assert (== (fib-of 20) 6765)
total 3
)owl") == Object{Number{9}});
}

TEST_CASE("Eval returns live values and keeps their compiled functions available")
{
    const auto source = R"owl(
generic operation Object -> Object
struct Quantity amount Number
register-method (class-of (Quantity 0)) operation (lambda self Quantity { self.amount })
value := eval "Quantity 42"
assert (supports value operation)
; Methods a program registers while it runs dispatch through the generic as a value.
fun send g Generic receiver { g receiver }
assert (== (send operation value) 42)
assert (== (send operation (record [amount : 43])) 43)
assert (== (eval "operation") operation)

callbacks := check-type (eval "[(lambda { lambda { 42 } })]") List
make-callback := check-type callbacks.0 Callable
callback := check-type (make-callback) Callable
assert (== (callback) 42)

owner := shared 0
alias := check-type (eval "owner") &+Number
alias = 42
assert (== (@ owner) 42)
unique-owner := check-type (eval "unique 42") &^Number
assert (== (@ unique-owner) 42)
value
)owl";
    const auto result = owl::eval(std::string_view(source));
    const auto *record = result.get_if<Record>();
    REQUIRE(record != nullptr);
    CHECK(record->values.at(Symbol{"amount"}) == Object{Number{42}});
}

TEST_CASE("Receiver methods match record shapes and follow typed overloads")
{
    CHECK(owl::eval(R"owl(
        struct Amount value Number
        struct Measured value Number unit String
        generic choose Object -> Int
        register-method (class-of (Amount 0)) choose (lambda value Amount -> Int { 1 })
        register-method (class-of (Measured 0 "")) choose (lambda value Measured -> Int { 2 })
        method choose value Int -> Int { 3 }
        fun send operation Generic value { operation value }
        assert (== (send choose (record [value : 42])) 1)
        assert (== (send choose (record [value : 42, unit : "m"])) 2)
        assert (== (send choose 42) 3)
        42
    )owl") == Object{Int{42}});

    CHECK_THROWS_WITH(owl::eval(R"owl(
        struct First value Number
        struct Second value Number
        generic choose Object -> Int
        register-method (class-of (First 0)) choose (lambda value First -> Int { 1 })
        register-method (class-of (Second 0)) choose (lambda value Second -> Int { 2 })
        fun send operation Generic value { operation value }
        send choose (record [value : 42])
    )owl"), "ambiguous methods for choose");
}

TEST_CASE("Conditional bindings release their owners when the conditional ends")
{
    CHECK(owl::eval(R"(
        observer := nothing
        when (== (owner := shared 42) nothing) {
            observer := weak owner
            held := lock observer
            unless held { fail "the owner is gone" }
            assert (== (@ held) 42)
        }
        lock observer
    )") == Object{Nothing{}});
}

TEST_CASE("Enums dispatch on type objects and runtime symbols")
{
    const auto source = R"owl(
enum Justify [Start, Center, End]
enum Only [Single]
fun advance value Justify -> Justify { next value }

kind (type Justify) := Justify
assert (is kind Enum)
assert (is kind (type Justify))
assert (not (is kind (type Only)))
assert (== (low kind) Start)
assert (== (high Justify) End)
assert (== (low Only) Single)
assert (== (next Single) Single)
assert (== (advance Start) Center)
assert (== (next End) Start)
assert (== (prev Start) End)
assert (== (ord End) 2)
cursor := items Justify
fresh := items Justify
assert (== (cursor) Start)
assert (== (into-list cursor) [Center End])
assert (== (cursor) nothing)
assert (== (cursor) nothing)
assert (== (into-list fresh) [Start Center End])
assert (== (into-list (items Only)) [Single])
assert (is Start Justify)
assert (is Start Enum)
assert (is Center JustifySymbol)
assert (not (is Single Justify))
assert (== Start (symbol "Start"))
prev End
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Symbol{"Center"}});
    CHECK_THROWS_WITH(owl::compile_ir(Read("enum Empty []"), false),
                      "enum expects a type name and a nonempty list of members");
    CHECK_THROWS_WITH(owl::compile_ir(Read("enum Duplicate [One, One]"), false),
                      "duplicate enum member: One");
    CHECK_THROWS(owl::compile_ir(Read(R"owl(
enum Leftward [Left]
enum Rightward [Right]
value Rightward := low Leftward
)owl"), false));
}

TEST_CASE("Named symbol types and metatype dispatch work outside enum declarations")
{
    const auto source = R"owl(
class ShadeSymbol Symbol
class Light ShadeSymbol
class Dark ShadeSymbol
class Shade (| Light Dark)
generic first (type Self) -> Self
generic successor Self -> Self
method first kind (type Shade) -> Shade { Light }
method successor shade Shade -> Shade { Dark }

shade Shade := first Shade
assert (== shade Light)
assert (== (eval "Light") Light)
assert (is Light ShadeSymbol)
assert (not (is (symbol "other") Shade))
successor shade
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Symbol{"Dark"}});
    CHECK_THROWS_WITH(owl::compile_ir(Read("class Alpha Beta\nclass Beta Alpha"), false),
                      doctest::Contains("cyclic type declaration"));
}

TEST_CASE("Enum declarations use the core generics when an operation name is shadowed")
{
    const auto source = R"owl(
fun next n Int -> Int { + n 1 }
enum Shade [Light, Dark]
assert (== (next 1) 2)
owl.Core.next Light
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Symbol{"Dark"}});
}

TEST_CASE("Repeated eval uses current bindings and creates fresh closures")
{
    const auto source = R"owl(
fun evaluate x {
    check-type (eval "lambda { x }") (-> Object)
}
first := evaluate 10
second := evaluate 32
assert (not (== first second))
assert (== (first) 10)
assert (== (second) 32)

fun in-env scope {
    eval "total = + total 1" scope
}
left := (make-environment)
right := (make-environment)
environment-define left "total" 10
environment-define right "total" 30
in-env left
in-env left
in-env right
+ (check-type (eval "total" left) Int) (check-type (eval "total" right) Int)
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Int{43}});
}

TEST_CASE("Concurrent eval executions keep bindings and loaded images isolated")
{
    constexpr std::string_view source = R"owl(
fun evaluate x { check-type (eval (read "+ x 1")) Int }
+ (evaluate 10) (evaluate 30)
)owl";
    auto first = std::async(std::launch::async, [=] { return owl::eval(source); });
    auto second = std::async(std::launch::async, [=] { return owl::eval(source); });
    CHECK(first.get() == Object{Int{42}});
    CHECK(second.get() == Object{Int{42}});
}

TEST_CASE("Native images link directly to retained images and release rejected symbols")
{
    owl::NativeJit jit;
    auto first = jit.compile(R"ir(
        define i64 @module_v1(i64 %x) {
            %result = add i64 %x, 2
            ret i64 %result
        }
    )ir", "module_v1");
    CHECK_THROWS(jit.compile(R"ir(
        declare i64 @OWL_test_nonexistent_symbol()
        define i64 @repl_entry() {
            %result = call i64 @OWL_test_nonexistent_symbol()
            ret i64 %result
        }
    )ir", "repl_entry"));
    auto second = jit.compile(R"ir(
        declare i64 @module_v1(i64)
        define i64 @repl_entry() {
            %result = call i64 @module_v1(i64 40)
            ret i64 %result
        }
    )ir", "repl_entry");
    CHECK(reinterpret_cast<std::int64_t (*)()>(second.entry)() == 42);
    CHECK(reinterpret_cast<std::int64_t (*)(std::int64_t)>(first.entry)(1) == 3);
}

TEST_CASE("Separate module emission calls published functions through their cells")
{
    const owl::SourceLibrary library{{
        {"project", "Caller", Read("use Leaf\nfun compute x Int -> Int { Leaf.compute x }\n")},
        {"project", "Leaf", Read("fun compute x Int -> Int { + x 2 }\n")}
    }, 0};
    owl::NativeEmission emission;
    emission.entry_symbol = "reload_test_entry";
    emission.modules.emplace(std::pair{"project", "Caller"}, owl::NativeEmission::Module{2, false});
    emission.modules.emplace(std::pair{"project", "Leaf"}, owl::NativeEmission::Module{1, true});
    const auto ir = owl::compile_ir(library, true, {}, nullptr, nullptr, nullptr, nullptr, &emission);
    CHECK(ir.find("declare ptr @\"owl.fun.project:Leaf#1.compute\"") != std::string::npos);
    CHECK(ir.find("define ptr @\"owl.fun.project:Leaf#1.compute\"") == std::string::npos);
    CHECK(ir.find("ptr @\"owl.fun.project:Leaf#1.compute\"(ptr %") == std::string::npos);
    CHECK(ir.find("call ptr @\"owl.live.project:Leaf.compute\"(ptr %") != std::string::npos);
    CHECK(ir.find("@\"owl.cell.project:Leaf.compute\" = internal global ptr null") != std::string::npos);
    CHECK(ir.find(", ptr @\"owl.init.project:Leaf#1\"") == std::string::npos);
}

TEST_CASE("A # term reads as a lambda that ends at its block")
{
    const auto same = [](std::string_view sigil, std::string_view spelled) {
        CHECK(Read(sigil) == Read(spelled));
    };
    same("f #x { x }", "f (lambda x { x })");
    same("f #{ 1 } 2", "f (lambda { 1 }) 2");
    same("f # x y { + x y }", "f (lambda x y { + x y })");
    same("f #ctx Number (n : 1) rest... -> Number { n } (k : 2)",
         "f (lambda ctx Number (n : 1) rest... -> Number { n }) (k : 2)");
    same("f #x \\\n y { x }", "f (lambda x y { x })");
    same("f #x {\n    x\n} after", "f (lambda x { x }) after");
    same("items := [#{ 1 } #x { x }]", "items := [(lambda { 1 }) (lambda x { x })]");
    same("view := #{ 1 }", "view := lambda { 1 }");
    same("command thunk body { `#{ ~body } }", "command thunk body { `(lambda { ~body }) }");
    same("a#b", "a#b");

    CHECK_THROWS_WITH(Read("f #x"), "1:3: expected '{' to finish the # lambda");
    CHECK_THROWS_WITH(Read("f #x\n{ x }"), "1:3: expected '{' to finish the # lambda");
    CHECK_THROWS_WITH(Read("[#x]"), "1:2: expected '{' to finish the # lambda");
    CHECK_THROWS_WITH(Read("f #x -> { x }"), "1:6: expected a class and '{' after '->'");

    const auto source = R"owl(
fun apply f value { f value }
add := #a (b : 2) { + a b }
total := apply #n Number -> Number {
    + n 1
} 40
assert (== total 41)
apply add 40
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Number{42}});
}
