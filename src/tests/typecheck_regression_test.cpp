#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

TEST_CASE("Loop types settle only when the truth of a binding settles")
{
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
fun f c Boolean -> Int {
    x := c
    i := 0
    when x {
        while (< i 2) {
            unless x { ^ "bad" }
            x @= false
            i @= + i 1
        }
    }
    0
}
f true
)owl")), doctest::Contains("expected Int, got String"));
    CHECK(owl::eval(std::string_view(R"owl(
fun f c Boolean -> Int {
    x := c
    i := 0
    when x {
        while (< i 2) {
            unless x { ^ 5 }
            x @= false
            i @= + i 1
        }
    }
    0
}
f true
)owl")) == Object{Number{5}});
}

TEST_CASE("Function type tests use only the signature a function was checked with")
{
    // An unannotated parameter was checked only with the arguments of calls.
    CHECK(owl::eval(std::string_view(R"owl(
fun ident n { n }
assert (== (ident 1) 1)
fun test g Object -> Int {
    if (is g (String -> Int)) (g "s") else 0
}
o := eval "ident"
assert (not (is o (String -> Int)))
test o
)owl")) == Object{Number{0}});
    CHECK(owl::eval(std::string_view(R"owl(
fun f n -> Int { n }
fun test g Object -> Int {
    if (is g (String -> Int)) (g "s") else 0
}
test (eval "f")
)owl")) == Object{Number{0}});
    // A test that can fail at runtime keeps both branches.
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
fun pick -> Int {
    g := lambda n { + n 1 }
    if (is g (Int -> Int)) 1 else "not an int"
}
(pick)
)owl")), doctest::Contains("expected Int"));
    CHECK(owl::eval(std::string_view(R"owl(
fun h n Int -> Int { + n 1 }
fun pick g Object -> Int { if (is g (Int -> Int)) (g 41) else 0 }
k := lambda n Int { * n 2 }
assert (is h (Int -> Number))
assert (not (is h (Number -> Int)))
fun twice f (Int -> Int) x Int -> Int { f (f x) }
+ (+ (pick h) (pick k)) (+ (twice (lambda n { + n 3 }) 1) (pick (lambda n { "no" })))
)owl")) == Object{Number{42 + 82 + 7}});
}

TEST_CASE("Eval cannot change the type of a binding of the code that runs it")
{
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
fun f -> Int {
    x := 1
    r := eval "& x"
    r @= "s"
    x
}
(f)
)owl")), doctest::Contains("expected Int"));
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
fun f -> Int {
    x := 1
    eval "(move x)"
    x
}
(f)
)owl")), doctest::Contains("cannot move x"));
    CHECK(owl::eval(std::string_view(R"owl(
fun f -> Int {
    x := 1
    eval "x @= 9"
    r := eval "& x"
    r @= + x 1
    caught := try {
        r @= "s"
        0
    } catch e { 1 }
    + x caught
}
(f)
)owl")) == Object{Number{11}});
}

TEST_CASE("Recursive structural classes accept recursive records")
{
    CHECK(owl::eval(std::string_view(R"owl(
struct Link value Int next (| Link Nothing)
class Chain [next (| Chain Nothing)]
fun walk c Chain -> Int { 1 }
assert (is (Link 1 nothing) Chain)
walk (Link 1 (Link 2 nothing))
)owl")) == Object{Number{1}});
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
struct Bad value Int next String
class Chain [next (| Chain Nothing)]
fun walk c Chain -> Int { 1 }
walk (Bad 1 "s")
)owl")), doctest::Contains("expected Chain, got Bad"));
}

TEST_CASE("Typed functions stand where a Callable is expected")
{
    CHECK(owl::eval(std::string_view(R"owl(
fun take f Callable -> Int { 0 }
fun h n Int -> Int { + n 1 }
+ (+ (take h) (take (lambda { 1 }))) 1
)owl")) == Object{Number{1}});
}

TEST_CASE("Moving an annotated module binding explains why it is rejected")
{
    CHECK_THROWS_WITH(owl::eval(std::string_view(R"owl(
held (List Int) := []
held @= append (move held) 1
)owl")), doctest::Contains("cannot move held"));
    CHECK(owl::eval(std::string_view(R"owl(
held (| (List Int) Nothing) := []
held @= append (move held) 1
fun local -> (List Int) {
    items (List Int) := []
    items @= append (move items) 2
    items
}
+ (length held) (length (local))
)owl")) == Object{Number{2}});
}
