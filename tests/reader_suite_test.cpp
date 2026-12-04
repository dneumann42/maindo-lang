#include "reader.hpp"

#include <doctest/doctest.h>

TEST_SUITE("Reader")
{
    TEST_CASE("atEof detects an empty source")
    {
        Reader reader{.source = ""};
        CHECK(reader.atEof());
    }

    TEST_CASE("atEof detects positions at and beyond the end")
    {
        Reader reader{.source = "abc", .index = 2};
        CHECK_FALSE(reader.atEof());

        reader.next();
        CHECK(reader.atEof());

        reader.next();
        CHECK(reader.atEof());
    }

    TEST_CASE("next advances one position by default")
    {
        Reader reader{.source = "abc"};
        reader.next();
        CHECK(reader.index == 1);
    }

    TEST_CASE("next advances by the requested count")
    {
        Reader reader{.source = "abcd", .index = 1};
        reader.next(2);
        CHECK(reader.index == 3);
        CHECK_FALSE(reader.atEof());

        reader.next(0);
        CHECK(reader.index == 3);
    }

    TEST_CASE("skips whitespace")
    {
        Reader reader{.source = "  \t \n  X", .index = 0};
        reader.skipWhitespace();
        CHECK(reader.chr() == 'X');
    }

    TEST_CASE("reads a number and leaves the next expression unread")
    {
        Reader reader{.source = "  123 add"};

        auto number = ReadExpr(reader);

        REQUIRE(number.has_value());
        CHECK(number->type == Node::Type::Number);
        CHECK(number->lexeme == "123");
        CHECK(reader.chr() == ' ');

        auto symbol = ReadExpr(reader);

        REQUIRE(symbol.has_value());
        CHECK(symbol->type == Node::Type::Symbol);
        CHECK(symbol->lexeme == "add");
        CHECK(reader.atEof());
    }

    TEST_CASE("reads an operator as a symbol")
    {
        Reader reader{.source = "+"};

        auto symbol = ReadExpr(reader);

        REQUIRE(symbol.has_value());
        CHECK(symbol->type == Node::Type::Symbol);
        CHECK(symbol->lexeme == "+");
        CHECK(reader.atEof());
    }

    TEST_CASE("reads lists")
    {
        Reader reader{.source = "(1 (2 3) hello)", .index = 0};
        auto expr = ReadExpr(reader);
        REQUIRE(expr.has_value());
        CHECK(expr->type == Node::Type::List);
        CHECK(expr->children[0].type == Node::Type::Number);
        CHECK(expr->children[0].lexeme == "1");
        CHECK(expr->children[1].type == Node::Type::List);
        CHECK(expr->children[1].children[1].type == Node::Type::Number);
        CHECK(expr->children[1].children[1].lexeme == "3");
    }

    TEST_CASE("reads statements, continuations, blocks, and returns")
    {
        const auto ast = Read(R"maindo(
            ;; Leading comment
            command pick xs {
                x := or xs.0 \
                        nothing
                echo 'else, ^ eval x ; trailing comment
            }
        )maindo");

        REQUIRE(ast.children.size() == 2);
        CHECK(ast.children.front().lexeme == "do");
        const auto &command = ast.children.at(1).children;
        CHECK(command.at(0).lexeme == "command");
        const auto &body = command.at(3).children;
        REQUIRE(body.size() == 4);
        CHECK(body.at(0).lexeme == "do");
        const auto &assignment = body.at(1).children;
        CHECK(assignment.at(0).lexeme == ":=");
        CHECK(assignment.at(1).lexeme == "x");
        const auto &fallback = assignment.at(2).children;
        CHECK(fallback.at(0).lexeme == "or");
        const auto &index = fallback.at(1).children;
        CHECK(index.at(0).lexeme == "[]");
        CHECK(index.at(1).lexeme == "xs");
        CHECK(index.at(2).lexeme == "0");
        CHECK(fallback.at(2).lexeme == "nothing");
        const auto &quote = body.at(2).children.at(1).children;
        CHECK(quote.at(0).lexeme == "quote");
        CHECK(quote.at(1).lexeme == "else");
        const auto &returned = body.at(3).children;
        CHECK(returned.at(0).lexeme == "return");
        CHECK(returned.at(1).children.at(0).lexeme == "eval");
    }

    TEST_CASE("annotates blocks before the opening brace")
    {
        const auto leading = Read("fun greet -> String { ^ \"Hello\" }");
        const auto &leading_body = leading.children.at(1).children.at(2);
        REQUIRE(leading_body.annotation);
        CHECK(type_text(*leading_body.annotation) == "String");
        CHECK(leading_body.children.at(1).children.at(0).lexeme == "return");

        const auto applied = Read("fun first values (List Number) -> (| Number Nothing) { values.0 }");
        const auto &definition = applied.children.at(1).children;
        const auto &applied_body = definition.at(4);
        REQUIRE(applied_body.annotation);
        CHECK(type_text(*applied_body.annotation) == "(| Number Nothing)");
        // Parameters pair with a following type term at definition sites.
        CHECK(definition.at(2).lexeme == "values");
        CHECK(definition.at(3).type == Node::Type::TypeLiteral);
        REQUIRE(definition.at(3).annotation);
        CHECK(type_text(*definition.at(3).annotation) == "(List Number)");

        const auto spaced = Read("{ Number, 1 }");
        const auto &block = spaced.children.at(1);
        CHECK_FALSE(block.annotation);
        REQUIRE(block.children.size() >= 2);
        CHECK(block.children.at(1).type == Node::Type::TypeLiteral);
    }

    TEST_CASE("reads capitalized terms as type literals")
    {
        const auto ast = Read("x (List String) := [\"Hello\"]");
        const auto &binding = ast.children.at(1);
        CHECK(binding.children.at(0).lexeme == ":=");
        const auto &name = binding.children.at(1);
        CHECK(name.lexeme == "x");
        REQUIRE(name.annotation);
        CHECK(type_text(*name.annotation) == "(List String)");
    }

    TEST_CASE("calls parenthesized paths with index expressions")
    {
        const auto member = Read("m.name").children.at(1);
        CHECK(member.children.at(0).lexeme == ".");
        const auto member_call = Read("(m.name)").children.at(1);
        REQUIRE(member_call.children.size() == 1);
        CHECK(member_call.children.front() == member);

        for (auto source : {"xs.0", "xs.(record.index)"})
        {
            const auto path = Read(source).children.at(1);
            CHECK(path.children.at(0).lexeme == "[]");
            const auto call = Read(std::string("(") + source + ")").children.at(1);
            REQUIRE(call.children.size() == 1);
            CHECK(call.children.front() == path);
        }
    }

    TEST_CASE("indexes with a literal position or a parenthesized expression")
    {
        const auto chained = Read("xs.0.1").children.at(1);
        CHECK(chained.children.at(0).lexeme == "[]");
        CHECK(chained.children.at(2).type == Node::Type::Number);
        CHECK(chained.children.at(2).lexeme == "1");
        CHECK(chained.children.at(1).children.at(0).lexeme == "[]");
        CHECK(chained.children.at(1).children.at(2).lexeme == "0");

        const auto computed = Read("xs.(- n 1)").children.at(1);
        CHECK(computed.children.at(0).lexeme == "[]");
        CHECK(computed.children.at(2).children.at(0).lexeme == "-");
        CHECK(Read("xs.(i)").children.at(1).children.at(2).lexeme == "i");

        CHECK_THROWS_WITH(Read("xs.[0]"), "1:3: index with xs.0 or xs.(i)");
        CHECK_THROWS_WITH(Read("xs.0a"), "1:5: expected a delimiter after index");
    }

    TEST_CASE("reads a list literal term by term")
    {
        const auto mixed = Read("[a = 1 b]").children.at(1);
        REQUIRE(mixed.children.size() == 3);
        CHECK(mixed.children.at(1).lexeme == "=");
        CHECK(mixed.children.at(1).children.at(2).lexeme == "1");
        CHECK(mixed.children.at(2).lexeme == "b");

        CHECK(Read("[a b, c d]").children.at(1).children.size() == 5);
        CHECK(Read("[a\n b\n c]").children.at(1).children.size() == 4);

        const auto typed = Read("[x Int = 0, y Int]").children.at(1);
        REQUIRE(typed.children.size() == 4);
        REQUIRE(typed.children.at(1).children.at(1).annotation);
        CHECK(type_text(*typed.children.at(1).children.at(1).annotation) == "Int");

        CHECK_THROWS(Read("[= 1]"));
        CHECK_THROWS(Read("[a =]"));
        CHECK_THROWS_WITH(Read("[^ a]"), "1:2: '^' belongs in a block, not a list");
    }

    TEST_CASE("parentheses always call")
    {
        const auto twice = Read("((f))").children.at(1);
        REQUIRE(twice.children.size() == 1);
        REQUIRE(twice.children.at(0).children.size() == 1);
        CHECK(twice.children.at(0).children.at(0).lexeme == "f");

        const auto applied = Read("((make-adder 1) 41)").children.at(1);
        REQUIRE(applied.children.size() == 2);
        CHECK(applied.children.at(0).children.at(0).lexeme == "make-adder");

        CHECK(Read("([1])").children.at(1).children.size() == 1);
        CHECK(Read("((List Int))").children.at(1).type == Node::Type::TypeLiteral);
        CHECK_THROWS_WITH(Read("#\"a\""), "1:1: a Char is written (char \"a\")");
    }

    TEST_CASE("does not consume infix type chains as block annotations")
    {
        for (auto op : {"|", "&"})
        {
            const auto form = Read(std::string("f -> Int ") + op + " String {}").children.at(1);
            REQUIRE(form.children.size() == 6);
            CHECK(form.children.at(1).lexeme == "->");
            CHECK(form.children.at(3).lexeme == op);
            CHECK_FALSE(form.children.back().annotation);
        }
    }

    TEST_CASE("shares the compound type reader for nested applications and arrows")
    {
        const auto ast = Read("(Record Symbol (List (Number -> (| String Nothing))))");
        const auto &literal = ast.children.at(1);
        REQUIRE(literal.type == Node::Type::TypeLiteral);
        REQUIRE(literal.annotation);
        CHECK(type_text(*literal.annotation) == "(Record Symbol (List (Number -> (| String Nothing))))");
        CHECK(Read(type_text(*literal.annotation)) == ast);
    }

    TEST_CASE("reads nested prefix class operators")
    {
        const auto ast = Read("(| Int (& String Char (List Int)) Nothing)");
        const auto &literal = ast.children.at(1);
        REQUIRE(literal.annotation);
        CHECK(type_text(*literal.annotation) == "(| Int (& String Char (List Int)) Nothing)");
    }

    TEST_CASE("reads a list with tuple entries and interpolated strings")
    {
        const auto ast = Read(R"maindo(
            record [1 2, 3
                text = "Hello, \(person.name)!\n"
            ]
        )maindo");

        const auto &list = ast.children.at(1).children.at(1).children;
        REQUIRE(list.size() == 5);
        CHECK(core_member(ast.children.at(1).children.at(1)) == "list");
        CHECK(list.at(1).lexeme == "1");
        CHECK(list.at(2).lexeme == "2");
        CHECK(list.at(3).lexeme == "3");
        const auto &tuple = list.at(4).children;
        CHECK(tuple.at(0).lexeme == "=");
        CHECK(tuple.at(1).lexeme == "text");
        const auto &parts = tuple.at(2).children;
        CHECK(parts.at(0).lexeme == "interpolate");
        CHECK(parts.at(1).type == Node::Type::String);
        CHECK(parts.at(1).lexeme == "Hello, ");
        const auto &member = parts.at(2).children;
        CHECK(member.at(0).lexeme == ".");
        CHECK(member.at(1).lexeme == "person");
        CHECK(member.at(2).lexeme == "name");
        CHECK(parts.at(3).lexeme == "!\n");
    }

    TEST_CASE("accepts a reader-specific postfix command registry")
    {
        constexpr std::string_view commands[]{"=>"};
        Reader reader{.source = "x => parse input",
                      .postfixCommands = commands};
        const auto ast = Read(reader);
        const auto &call = ast.children.at(1).children;
        CHECK(call.at(0).lexeme == "=>");
        CHECK(call.at(1).lexeme == "x");
        CHECK(call.at(2).children.at(0).lexeme == "parse");
    }

    TEST_CASE("rejects incomplete or mismatched syntax")
    {
        CHECK(Read("()").children.at(1).children.empty());
        CHECK_THROWS(Read("("));
        CHECK_THROWS(Read("[)"));
        CHECK_THROWS(Read("{"));
        CHECK_THROWS(Read("x :="));
        CHECK_THROWS(Read("x.()"));
        CHECK_THROWS(Read("^"));
        CHECK_THROWS(Read("'"));
        CHECK_THROWS(Read("\"unterminated"));
        CHECK_THROWS_WITH(Read("echo 1\r\n)"), "2:1: expected an expression");
    }
}

TEST_CASE("Parenthesized postfix equals keeps its origin through the rewrite")
{
    Reader reader{.source = "(z = + 10 10)"};
    const auto postfix = ReadExpr(reader);
    REQUIRE(postfix.has_value());
    REQUIRE(postfix->children.size() == 3);
    CHECK(postfix->children[0].lexeme == "=");
    CHECK(postfix->children[1].lexeme == "z");
    CHECK(postfix->children[2].children.front().lexeme == "+");

    Reader prefix_reader{.source = "(= z (+ 10 10))"};
    const auto prefix = ReadExpr(prefix_reader);
    REQUIRE(prefix.has_value());
    CHECK(postfix->children == prefix->children);
    CHECK(*postfix != *prefix);
}

TEST_CASE("Reader regressions")
{
    // [a b] calls maindo.Core.list, so a local list cannot replace it.
    CHECK(core_member(Read("[1 2]").children.at(1)) == "list");

    // The class alias is a command; (type T) is a metatype.
    const auto declaration = Read("(class Shade (| Light Dark))").children.at(1);
    CHECK(declaration.type == Node::Type::List);
    CHECK(declaration.children.at(0).lexeme == "class");
    CHECK(type_text(*declaration.children.at(2).annotation) == "(| Light Dark)");
    CHECK(type_text(*Read("(type Shade)").children.at(1).annotation) == "(type Shade)");

    // Bare operators remain ordinary terms.
    for (const auto *op : {"|", "&"})
    {
        const auto expression = Read(std::string("Int ") + op + " String").children.at(1);
        REQUIRE(expression.children.size() == 3);
        CHECK(expression.children.at(1).type == Node::Type::Symbol);
        CHECK(expression.children.at(1).lexeme == op);
    }

    // Prefix class expressions work inside list literals.
    const auto list = Read("[x, (| Number String)]").children.at(1);
    REQUIRE(list.children.size() == 3);
    CHECK(type_text(*list.children.at(2).annotation) == "(| Number String)");

    // A byte order mark at the start of a file is skipped.
    CHECK(Read("\xEF\xBB\xBF" "echo 1").children.at(1).children.at(0).lexeme == "echo");

    // Parse errors point at the construct; columns count characters.
    CHECK_THROWS_WITH(Read("echo #\"a\""), "1:6: a Char is written (char \"a\")");
    CHECK_THROWS_WITH(Read("x := (List y z w)"), "1:12: expected a type argument in List");
    CHECK_THROWS_WITH(Read("echo \"abc\n\n"), "1:6: unterminated string");
    CHECK_THROWS_WITH(Read("echo (1 2\n\n"), "1:6: expected ')'");
    CHECK_THROWS_WITH(Read("echo [1 2\n"), "1:6: expected ']'");
    CHECK_THROWS_WITH(Read("echo \"\\(1\n"), "1:7: expected ')'");
    CHECK_THROWS_WITH(Read("echo \"\xC3\xA9\" #\"a\""), "1:10: a Char is written (char \"a\")");
}
