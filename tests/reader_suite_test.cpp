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
}
