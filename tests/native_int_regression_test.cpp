#include "jit/jit.hpp"
#include "diagnostics.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>

TEST_CASE("A method reached through a generic site checks its own sites")
{
    CHECK(maindo::eval(R"maindo(
generic h Self Object -> Object
method h a Int b Int -> Int { + a b }
generic g Self Object -> Object
method g a Int b Int -> Int { h a b }
fun f a Int -> Int { g a 1 }
fun loop n Int -> Int {
    s := 0
    i := 0
    while (< i n) {
        s @= + s (g i 1)
        i @= + i 1
    }
    s
}
assert (== (f 5) 6)
assert (== (loop 10) 55)
f 5
)maindo") == Object{Number{6}});
}

TEST_CASE("Native integer code runs redefined methods and operators reached through a site")
{
    CHECK(maindo::eval(R"maindo(
generic h Self Object -> Object
method h a Number b Number -> Number { + a b }
generic g Self Object -> Object
method g a Int b Int -> Int { h a b }
fun f a Int -> Int { g a 1 }
assert (== (f 5) 6)
eval "method h a Int b Int -> Int { * a 100 }"
assert (== (f 5) 500)

; A generic rebound to another one is seen by methods that call it.
generic other Self Object -> Object
method other a Int b Int -> Int { - a b }
h @= other
assert (== (f 5) 4)

generic k Self Object -> Object
method k a Int b Int -> Int { + a b }
fun via-k a Int -> Int { k a 1 }
assert (== (via-k 5) 6)
eval "method maindo.Core.+ a Int b Int -> Int { 1000 }"
via-k 5
)maindo") == Object{Number{1000}});
}

TEST_CASE("A fault in deep native recursion is replayed once on the boxed path")
{
    const auto source = R"maindo(
fun d n Int -> Int { when (== n 0) { ^ 9223372036854775807 }
 + 1 (d (- n 1)) }
d 10000
)maindo";
    const auto start = std::chrono::steady_clock::now();
    try
    {
        maindo::eval(std::string_view(source));
        FAIL("expected an integer overflow");
    }
    catch (const maindo::Fault &fault)
    {
        CHECK(std::string(fault.what()) == "integer overflow");
        CHECK(fault.details.find("Stack trace") != std::string::npos);
    }
    // Replaying natively at every level took quadratic time.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
}

TEST_CASE("Unbounded recursion raises a stack overflow fault")
{
    for (const auto *source : {"fun e n { e (- n 1) }\ne 1", "fun e n Int -> Int { e (- n 1) }\ne 1",
                               "fun e n { try { e (- n 1) } catch error { 0 } }\ne 1"})
    {
        CAPTURE(source);
        try
        {
            maindo::eval(std::string_view(source));
            FAIL("expected a stack overflow");
        }
        catch (const maindo::Fault &fault)
        {
            CHECK(std::string(fault.what()) == "stack overflow");
            CHECK(fault.details.find("Stack trace") != std::string::npos);
            // Repeated frames are folded rather than printed once per call.
            CHECK(fault.details.find("[previous line repeated ") != std::string::npos);
            CHECK(std::ranges::count(fault.details, '\n') < 200);
        }
    }
    // Deep recursion that fits in the stack still runs.
    CHECK(maindo::eval(R"maindo(
fun e n { when (== n 0) { ^ 0 }
 + 1 (e (- n 1)) }
fun d n Int -> Int { when (== n 0) { ^ 0 }
 + 1 (d (- n 1)) }
+ (e 10000) (d 100000)
)maindo") == Object{Number{110000}});
}
