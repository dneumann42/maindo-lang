#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

namespace
{
Object run(std::string_view source) { return owl::eval(Read(source)); }
}

TEST_CASE("A pair value passes as a positional argument")
{
    CHECK(run("fun show e { e }\np := pair (symbol \"name\") 1\nshow p") == run("pair (symbol \"name\") 1"));
    CHECK(run("fun f x { x }\np := pair (symbol \"x\") 1\nf p") == run("pair (symbol \"x\") 1"));
    CHECK(run("fun f a b { [a b] }\np := pair (symbol \"b\") 1\nf p 2") == run("[(pair (symbol \"b\") 1) 2]"));
    CHECK(run("fun f e { e }\nfun g { pair (symbol \"e\") 5 }\nf (g)") == run("pair (symbol \"e\") 5"));
    CHECK(run("fun id v { v }\np := pair (symbol \"name\") 1\n[(id p) 2]") == run("[(pair (symbol \"name\") 1) 2]"));
    CHECK(run("p := pair (symbol \"name\") 1\nlist p 2") == run("[(pair (symbol \"name\") 1) 2]"));
}

TEST_CASE("A pair value is not taken for a named or omitted argument")
{
    // Optional and rest parameters bind a pair value by position.
    CHECK(run("fun f a (b : 1) { [a b] }\np := pair (symbol \"b\") 7\nf p") == run("[(pair (symbol \"b\") 7) 1]"));
    CHECK(run("fun f a (b : 1) items... { [a b items] }\np := pair (symbol \"b\") 7\nf 1 p 3") ==
          run("[1 (pair (symbol \"b\") 7) [3]]"));
    CHECK(run("k := (lambda x (y : 2) { [x y] })\np := pair (symbol \"y\") 7\nk p") == run("[(pair (symbol \"y\") 7) 2]"));
    // A named argument's value may itself be a pair.
    CHECK(run("fun f x (y : 2) { [x y] }\np := pair (symbol \"y\") 7\nf 1 (y : p)") == run("[1 (pair (symbol \"y\") 7)]"));
}

TEST_CASE("A generic receives pair values positionally")
{
    const auto source = R"owl(
generic gg Self Object Object -> Object
method gg a Object b Object c Object -> Object { [a b c] }
p := pair (symbol "c") 9
gg 1 2 p
)owl";
    CHECK(owl::eval(std::string_view(source)) == run("[1 2 (pair (symbol \"c\") 9)]"));
    CHECK_THROWS_WITH(owl::eval(std::string_view("generic gg Self Object -> Object\n"
                                                    "method gg a Object b Object -> Object { [a b] }\n"
                                                    "gg 1 (b : 2)")),
                      "a generic takes no named arguments");
}

TEST_CASE("Call syntax still names arguments")
{
    CHECK(run("fun f a b c { [a b c] }\nf (c : 3) 1 2") == run("[1 2 3]"));
    CHECK(run("fun f a b c { [a b c] }\ng := f\ng (c : 3) 1 2") == run("[1 2 3]"));
    CHECK(run("fun price base (fee : 2) (total : (+ base fee)) { total }\n"
              "[(price 40) (price 39 (total : 42) (fee : 3)) (price (base : 40))]") == run("[42 42 42]"));
    CHECK(run("fun h a { a }\neval \"h (a : 5)\"") == run("5"));
    CHECK(run("fun h a { a }\nq := pair (symbol \"a\") 6\neval \"h q\"") == run("pair (symbol \"a\") 6"));
    // Syntax a command builds is call syntax too.
    CHECK(run("fun f a b { [a b] }\ncommand call-named { `(f (b : 2) 1) }\ncall-named") == run("[1 2]"));
    CHECK_THROWS_WITH(run("fun show e { e }\nshow (name : 1)"), "unknown named argument name for show");
}

TEST_CASE("Assignment binds a pair as a value")
{
    CHECK(run("p := pair (symbol \"name\") 1\np") == run("pair (symbol \"name\") 1"));
    CHECK(run("name := 9\np := name : 1\np") == run("pair 9 1"));
    CHECK(run("x := 0\nx = (pair (symbol \"target\") 2)\nx") == run("pair (symbol \"target\") 2"));
    CHECK(run("x := 0\ny := 1\nx : y\nx") == run("0"));
}

TEST_CASE("A pair evaluates both sides")
{
    CHECK(run("a := 1\nb := 2\n(a : b)") == run("pair 1 2"));
    CHECK(run("name := 9\np := (name : 1)\np") == run("pair 9 1"));
    CHECK_THROWS_WITH(run("p := (nosuchpairkey : 1)\np"), "unknown name: nosuchpairkey");
    // In a record entry a bare name is still the symbol key, even when bound.
    CHECK(run("name := 9\n(record [name : 1]).name") == run("1"));
}
