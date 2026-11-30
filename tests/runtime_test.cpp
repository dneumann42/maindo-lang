#include "eval_internal.hpp"
#include "evaluator.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>
#include <thread>

TEST_CASE("A closure runs on another thread while its program state lives")
{
    maindo::ProgramScope scope;
    const auto add1 = maindo::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    Object result;
    std::thread([&] { result = maindo::invoke(add1, {Object{Number{41}}}); }).join();
    CHECK(result == Object{Number{42}});
    CHECK(maindo::invoke(add1, {Object{Number{1}}}) == Object{Number{2}});
}

TEST_CASE("A closure called after its program ended raises an error")
{
    const auto add1 = maindo::eval(std::string_view("fun add1 x { + x 1 }\nadd1"));
    CHECK_THROWS_WITH(maindo::invoke(add1, {Object{Number{41}}}),
                      "function called after its program ended");
}

TEST_CASE("Field assignment rejects a unique reference like record construction")
{
    CHECK_THROWS_WITH(maindo::eval(Read("u := &^ 1\nr := record [a = 0]\nr.a := move u")),
                      "unique reference must be moved");
    CHECK_THROWS_WITH(maindo::eval(Read("u := &^ 1\nr := record [a = [0]]\nr.a := [(move u)]")),
                      "unique reference must be moved");
    CHECK(maindo::eval(Read("r := record [a = 0, b = (record [c = 1])]\nr.b.c := 42\nr.b.c")) ==
          Object{Number{42}});
}

TEST_CASE("An eval environment rejects rebinding a name to a unique reference")
{
    CHECK_THROWS(maindo::eval(Read(R"maindo(
scope := (make-environment)
eval "x := 1" scope
eval "x := &^ 5" scope
)maindo")));
}

TEST_CASE("Rest parameters bind fixed arguments by the regular rule")
{
    CHECK(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 1 2 3 4")) ==
          Object{List{{Number{1}, Number{2}, List{{Number{3}, Number{4}}}}}});
    CHECK(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 1 (b = 2)")) ==
          Object{List{{Number{1}, Number{2}, List{}}}});
    CHECK_THROWS_WITH(maindo::eval(Read("fun g a b rest... { [a b rest] }\ng 2 (a = 1)")),
                      "duplicate argument: a");
    CHECK_THROWS_WITH(maindo::eval(Read("fun f a b { [a b] }\nf 2 (a = 1)")),
                      "duplicate argument: a");
}
