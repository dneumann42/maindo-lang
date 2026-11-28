#include "evaluator.hpp"
#include "reader.hpp"

#include <doctest/doctest.h>

TEST_CASE("Commands splice caller syntax without capturing command bindings")
{
    const auto source = R"maindo(
command choose xs {
    temporary := true
    when temporary { ^ eval xs.[0] }
}
fun choose-value temporary {
    choose (+ temporary 2)
}
choose-value 40
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{42}});
    const auto ir = maindo::compile_ir(Read(source), false);
    CHECK(ir.find("maindo.fun.choose-value") != std::string::npos);
    CHECK(ir.find("md_eval") == std::string::npos);
    CHECK(ir.find("maindo.fun.choose\"") == std::string::npos);
    CHECK_THROWS(maindo::compile_ir(Read("eval '(+ 1 2)"), false));
}

TEST_CASE("Compiled eval reuses lexical bindings and builds syntax from data")
{
    const auto source = R"maindo(
fun twice n { + n n }
x := 20
form := list 'twice x
assert (= (eval form) 40)
eval (read "(+ x (twice 11))")
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{42}});
    CHECK(maindo::eval(Read("eval '(eval '(+ 2 3))")) == Object{Number{5}});
}

TEST_CASE("Shared aliases, unique moves, and weak expiry work in compiled code")
{
    const auto source = R"maindo(
owner := shared 1
observer := weak owner
alias := owner
write-ref alias 7
assert (= (read-ref owner) 7)
owner := nothing
assert (not (= (lock observer) nothing))
alias := nothing
assert (= (lock observer) nothing)
first := unique 40
second := move first
assert (= first nothing)
write-ref second (+ (read-ref second) 2)
read-ref second
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{42}});
    CHECK_THROWS(maindo::eval(Read("x := unique 1\ny := x")));
}

TEST_CASE("Commands can select syntax using compile-time conditions")
{
    const auto source = R"maindo(
command maybe xs {
    when (= (length xs) 0) { ^ 41 }
    eval xs.[0]
}
+ (maybe) (maybe 1)
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{42}});
}

TEST_CASE("The Maindo prelude provides lazy conditionals and logic")
{
    const auto source = R"maindo(
calls := shared 0
fun counted calls value {
    write-ref calls (+ (read-ref calls) 1)
    value
}
assert (= (if true 42 else (fail "else evaluated")) 42)
assert (= (if false (fail "then evaluated")) nothing)
assert (= (and (counted calls 9) false (fail "and did not short circuit")) false)
assert (= (or false (counted calls 7) (fail "or did not short circuit")) 7)
assert (= (and) true)
assert (= (or) false)
assert (> 2 1)
read-ref calls
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Number{2}});
    const auto ir = maindo::compile_ir(Read(source), false);
    CHECK(ir.find("md_eval") == std::string::npos);
    CHECK(ir.find("maindo.fun.not") != std::string::npos);
    CHECK(maindo::eval(Read("eval '(if false 1 else 42)")) == Object{Number{42}});
}

TEST_CASE("Program definitions can override prelude commands")
{
    CHECK(maindo::eval(Read("command if xs { 42 }\n(if)")) == Object{Number{42}});
}
