#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

namespace
{
Object run(std::string_view source) { return maindo::eval(Read(source)); }
}

TEST_CASE("A pair value passes as a positional argument")
{
    CHECK(run("fun show e { e }\np := (name = 1)\nshow p") == run("(name = 1)"));
    CHECK(run("fun f x { x }\np := pair (symbol \"x\") 1\nf p") == run("(x = 1)"));
    CHECK(run("fun f a b { [a b] }\np := pair (symbol \"b\") 1\nf p 2") == run("[(b = 1) 2]"));
    CHECK(run("fun f e { e }\nfun g { (e = 5) }\nf (g)") == run("(e = 5)"));
    CHECK(run("fun id v { v }\np := (name = 1)\n[(id p) 2]") == run("[(name = 1) 2]"));
    CHECK(run("p := (name = 1)\nlist p 2") == run("[(name = 1) 2]"));
}

TEST_CASE("A pair value is not taken for a named or omitted argument")
{
    // Optional and rest parameters bind a pair value by position.
    CHECK(run("fun f a (b = 1) { [a b] }\np := (b = 7)\nf p") == run("[(b = 7) 1]"));
    CHECK(run("fun f a (b = 1) items... { [a b items] }\np := (b = 7)\nf 1 p 3") ==
          run("[1 (b = 7) [3]]"));
    CHECK(run("k := (lambda x (y = 2) { [x y] })\np := (y = 7)\nk p") == run("[(y = 7) 2]"));
    // A named argument's value may itself be a pair.
    CHECK(run("fun f x (y = 2) { [x y] }\np := (y = 7)\nf 1 (y = p)") == run("[1 (y = 7)]"));
}

TEST_CASE("A generic receives pair values positionally")
{
    const auto source = R"maindo(
generic gg Self Object Object -> Object
method gg a Object b Object c Object -> Object { [a b c] }
p := (c = 9)
gg 1 2 p
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == run("[1 2 (c = 9)]"));
    CHECK_THROWS_WITH(maindo::eval(std::string_view("generic gg Self Object -> Object\n"
                                                    "method gg a Object b Object -> Object { [a b] }\n"
                                                    "gg 1 (b = 2)")),
                      "a generic takes no named arguments");
}

TEST_CASE("Call syntax still names arguments")
{
    CHECK(run("fun f a b c { [a b c] }\nf (c = 3) 1 2") == run("[1 2 3]"));
    CHECK(run("fun f a b c { [a b c] }\ng := f\ng (c = 3) 1 2") == run("[1 2 3]"));
    CHECK(run("fun price base (fee = 2) (total = (+ base fee)) { total }\n"
              "[(price 40) (price 39 (total = 42) (fee = 3)) (price (base = 40))]") == run("[42 42 42]"));
    CHECK(run("fun h a { a }\neval \"h (a = 5)\"") == run("5"));
    CHECK(run("fun h a { a }\nq := (a = 6)\neval \"h q\"") == run("(a = 6)"));
    // Syntax a command builds is call syntax too.
    CHECK(run("fun f a b { [a b] }\ncommand call-named { `(f (b = 2) 1) }\ncall-named") == run("[1 2]"));
    CHECK_THROWS_WITH(run("fun show e { e }\nshow (name = 1)"), "unknown named argument name for show");
}

TEST_CASE("Assignment binds a literal pair as a value")
{
    CHECK(run("p := (name = 1)\np") == run("pair (symbol \"name\") 1"));
    CHECK(run("p := name = 1\np") == run("pair (symbol \"name\") 1"));
    CHECK(run("x := 0\nx @= (target = 2)\nx") == run("(target = 2)"));
    CHECK(run("x := 0\ny := 1\nx = y\nx") == run("0"));
}
