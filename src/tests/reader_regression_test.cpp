#include "diagnostics.hpp"
#include "jit/jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <doctest/doctest.h>

TEST_CASE("Templates keep literal $insert and $splice forms")
{
    const auto source = R"owl(
x := 5
ys := ['b 'c]
assert (== `(a ($insert x) (foo x) ~x) '(a ($insert x) (foo x) 5))
assert (== `(a ($splice ys) ~@ys) '(a ($splice ys) b c))
n := 'v
assert (== `(f ~n.size (~n)) '(f v.size (v)))
true
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Boolean{true}});
    CHECK_THROWS_WITH(Read("`~@xs"), doctest::Contains("~@ splices into a list template"));
}

TEST_CASE("Reader errors point at the offending term")
{
    CHECK_THROWS_WITH(Read("y := 1\n= 5"), "2:1: assignment operator requires a left operand");
    CHECK_THROWS_WITH(Read("f (^)"), "1:4: expected an expression after '^'");
    CHECK_THROWS_WITH(Read("x := 1 : 2 : "), "1:12: expected an expression after ':'");
}

TEST_CASE("File-scope reader commands invoke ordinary commands")
{
    const auto source = R"owl(
reader-command "!" expression twice
reader-command "%" block lambda
command twice value { `(+ ~value ~value) }
postfix-command plus-by left right { `(+ ~left ~right) }
double := %x Number -> Number { ! x plus-by 1 }
== (double 20) 42
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Boolean{true}});

    CHECK_THROWS_WITH(Read("reader-command \"%\" block lambda\n%arg"),
                      "2:1: expected '{' to finish the % lambda");
    CHECK_THROWS_WITH(Read("reader-command \"!\" expression echo\n[! 2]"),
                      "2:2: '!' belongs in a block, not a list");
    CHECK_THROWS_WITH(Read("reader-command \"^\" block lambda"),
                      "1:16: conflicting reader command for '^'");
    CHECK(Read("!flag").children.at(1).lexeme == "!flag");
    CHECK(Read("@{a : 1}").children.at(1).children.at(0).lexeme == "record");
    CHECK(Read("@{a : 1}").children.at(1).children.at(1).children.at(0).lexeme == "do");
    CHECK(Read("@[a : 1]").children.at(1).children.at(0).lexeme == "record");
}

TEST_CASE("Binary reader commands honor the owl operator table")
{
    const auto source = R"owl(
fun foo value { + value 9 }
x := $ 1 + (foo 32)
y := $ 4 * 3 + 2
z := + 100 $ 4 * (3 / 2) - 5
assert (== x 42)
assert (== y 14)
assert (== z 101)
assert (== ($ 20 - 4 - 2) 14)
assert (== ($ 2 ** 3 ** 2) 512)
fun combine left Number right Number { + (* left 10) right }
register-binary-operator "++" 35 combine
assert (== ($ 1 + 2 ++ 3 * 4) 33)
assert (== ($ (2 ++ 3) * 4) 92)
register-binary-operator "++" 25 combine
assert (== ($ 1 + 2 ++ 3 * 4) 42)
assert ($ 1 + 2 <= 4)
register-binary-operator "join" 30 join-text
assert (== ($ String "a" join "b") "ab")
true
)owl";
    CHECK(owl::eval(std::string_view(source)) == Object{Boolean{true}});
    CHECK_THROWS_WITH(owl::eval(std::string_view("$ 1 +")), doctest::Contains("expected an operand"));
    CHECK_THROWS_WITH(owl::eval(std::string_view("$ 1 unknown 2")), doctest::Contains("unknown binary operator"));
}

TEST_CASE("A byte order mark does not count as a column")
{
    const std::string source = "\xEF\xBB\xBFx := \"abc";
    CHECK_THROWS_WITH(Read(source), "1:6: unterminated string");
    CHECK(owl::source_position(source, 3) == "1:1");
    CHECK(owl::source_position(source, 0) == "1:1");
    const auto window = owl::source_window("bom", source, 8);
    CHECK(window == "bom:1:6\n 1 | x := \"abc\n   |      ^\n");
    const auto second = owl::source_window("bom", "\xEF\xBB\xBF" "a\nbc", 6);
    CHECK(second == "bom:2:2\n 1 | a\n 2 | bc\n   |  ^\n");
}

TEST_CASE("An offset on the newline of CRLF stays on the line it ends")
{
    const std::string_view text = "ab\r\ncd\r\n";
    CHECK(owl::source_position(text, 2) == "1:3");
    CHECK(owl::source_position(text, 3) == "1:3");
    CHECK(owl::source_position(text, 4) == "2:1");
    CHECK(owl::source_position(text, 7) == "2:3");
    CHECK(owl::source_position(text, 8) == "3:1");
    CHECK(owl::source_window("crlf", text, 3) == "crlf:1:3\n 1 | ab\n   |   ^\n 2 | cd\n");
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
    const auto source = owl::generated_source(program);
    CHECK(program.offset == 0);
    CHECK(program.children.front().offset == owl::no_offset);
    CHECK(program.children[1].offset == 0);
    CHECK(source.text.starts_with("(:= x 1)\n"));
}

TEST_CASE("List lines ending in a brace block can be bare calls")
{
    CHECK(Read(R"(
[
    layout-example "One" {
        row {}
    }
    layout-example "Two" { column {} }]
)") == Read(R"([
    (layout-example "One" { row {} })
    (layout-example "Two" { column {} })
])"));
    CHECK(Read("[row {}, column {}]") == Read("[(row {}) (column {})]"));
    CHECK(Read("[a b\nrow\n{}]") == Read("[a b, row, {}]"));
    CHECK(Read("[a : {} b]") == Read("[(a : {}) b]"));
    CHECK(Read("[a : {}]") == Read("[(a : {})]"));
    CHECK(Read("[a\n:\n1 b]") == Read("[(a : 1) b]"));
    CHECK(Read("[a :\nrow {}]") == Read("[(a : row) {}]"));
}

TEST_CASE("A colon inside a symbol stays part of the symbol")
{
    const auto program = Read("id: := 40\nid: = + id: 2\nkey : id:");
    const auto &binding = program.children.at(1);
    const auto &assignment = program.children.at(2);
    const auto &pair = program.children.at(3);
    CHECK(binding.children.at(1).lexeme == "id:");
    CHECK(assignment.children.at(0).lexeme == "=");
    CHECK(assignment.lexeme.empty());
    CHECK(pair.children.at(0).lexeme == ":");
    CHECK(pair.lexeme == ":");
    CHECK(pair.children.at(2).lexeme == "id:");
    CHECK(owl::syntax_text(assignment, true) == "(id: = (+ id: 2))");
    CHECK(owl::syntax_text(pair, true) == "(key : id:)");
    CHECK(Read("record [id: 1]") != Read("record [id : 1]"));
}
