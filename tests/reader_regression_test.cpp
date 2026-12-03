#include "diagnostics.hpp"
#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

TEST_CASE("Templates keep literal $insert and $splice forms")
{
    const auto source = R"maindo(
x := 5
ys := ['b 'c]
assert (== `(a ($insert x) (foo x) ~x) '(a ($insert x) (foo x) 5))
assert (== `(a ($splice ys) ~@ys) '(a ($splice ys) b c))
n := 'v
assert (== `(f ~n.size (~n)) '(f v.size (v)))
true
)maindo";
    CHECK(maindo::eval(std::string_view(source)) == Object{Boolean{true}});
    CHECK_THROWS_WITH(Read("`~@xs"), doctest::Contains("~@ splices into a list template"));
}

TEST_CASE("Reader errors point at the offending term")
{
    CHECK_THROWS_WITH(Read("y := 1\n@= 5"), "2:1: assignment operator requires a left operand");
    CHECK_THROWS_WITH(Read("f (^)"), "1:4: expected an expression after '^'");
    CHECK_THROWS_WITH(Read("x := 1 = 2 = "), "1:12: expected an expression after '='");
}

TEST_CASE("A byte order mark does not count as a column")
{
    const std::string source = "\xEF\xBB\xBFx := \"abc";
    CHECK_THROWS_WITH(Read(source), "1:6: unterminated string");
    CHECK(maindo::source_position(source, 3) == "1:1");
    CHECK(maindo::source_position(source, 0) == "1:1");
    const auto window = maindo::source_window("bom", source, 8);
    CHECK(window == "bom:1:6\n 1 | x := \"abc\n   |      ^\n");
    const auto second = maindo::source_window("bom", "\xEF\xBB\xBF" "a\nbc", 6);
    CHECK(second == "bom:2:2\n 1 | a\n 2 | bc\n   |  ^\n");
}

TEST_CASE("An offset on the newline of CRLF stays on the line it ends")
{
    const std::string_view text = "ab\r\ncd\r\n";
    CHECK(maindo::source_position(text, 2) == "1:3");
    CHECK(maindo::source_position(text, 3) == "1:3");
    CHECK(maindo::source_position(text, 4) == "2:1");
    CHECK(maindo::source_position(text, 7) == "2:3");
    CHECK(maindo::source_position(text, 8) == "3:1");
    CHECK(maindo::source_window("crlf", text, 3) == "crlf:1:3\n 1 | ab\n   |   ^\n 2 | cd\n");
}

TEST_CASE("The template depth is restored when reading fails")
{
    for (const std::string_view source : {"`(a", "`(a ~(b", "`(a ~(b ^))"})
    {
        Reader reader{.source = source};
        CHECK_THROWS(ReadExpr(reader));
        CHECK(reader.templates == 0);
    }
    Reader reader{.source = "`(a ~b)"};
    CHECK_NOTHROW(ReadExpr(reader));
    CHECK(reader.templates == 0);
}

TEST_CASE("Generated sources do not keep stale offsets on the do head")
{
    auto program = Read("\n\n\nx := 1\ny := 2");
    REQUIRE(program.children.front().lexeme == "do");
    program.children.front().offset = 7;
    const auto source = maindo::generated_source(program);
    CHECK(program.offset == 0);
    CHECK(program.children.front().offset == maindo::no_offset);
    CHECK(program.children[1].offset == 0);
    CHECK(source.text.starts_with("(:= x 1)\n"));
}
