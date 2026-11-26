#include "reader.hpp"
#include <cctype>
#include <stdexcept>

bool Reader::atEof() noexcept
{
    return index >= source.size();
}

void Reader::next(int count) noexcept
{
    index += count;
}

char Reader::chr() noexcept
{
    if (index < 0 || atEof())
        return '\0';
    return source.at(index);
}

void Reader::skipWhitespace() noexcept
{
    while (!atEof() && IsWhitespace(chr()))
        next();
}

bool IsWhitespace(char chr) noexcept
{
    return std::isspace(static_cast<unsigned char>(chr)) != 0;
}

Node ReadList(Reader &reader)
{
    if (reader.atEof())
        throw std::runtime_error("Reader is EOF.");
    if (reader.chr() != '(')
        throw std::runtime_error("Expected '(' to start the list.");
    reader.next(); // consume '('

    auto list = Node{};
    while (!reader.atEof())
    {
        auto expr = ReadExpr(reader);
        if (!expr)
            continue;
        list.children.emplace_back(*expr);
        reader.skipWhitespace();
        if (reader.chr() == ')')
        {
            reader.next();
            break;
        }
        if (reader.atEof())
            throw std::runtime_error("Unbalanced parenthesis.");
    }
    return list;
}

Node ReadNumber(Reader &reader)
{
    int start = reader.index;
    while (!reader.atEof() && std::isdigit(reader.chr()))
    {
        reader.next();
    }
    Node node{.type = Node::Type::Number,
              .lexeme = reader.source.substr(start, reader.index - start)};
    return node;
}

Node ReadSymbol(Reader &reader)
{
    int start = reader.index;
    while (!reader.atEof() && !SpecialChars.contains(reader.chr()))
    {
        reader.next();
    }
    Node node{.type = Node::Type::Symbol,
              .lexeme = reader.source.substr(start, reader.index - start)};
    return node;
}

std::optional<Node> ReadExpr(Reader &reader)
{
    reader.skipWhitespace();
    if (reader.atEof())
        return std::nullopt;
    if (reader.chr() == '(')
    {
        return ReadList(reader);
    }

    if (std::isdigit(reader.chr()))
    {
        return ReadNumber(reader);
    }

    return ReadSymbol(reader);
}

Node Read(std::string_view source)
{
    Reader reader{.source = source};
    Node module{.type = Node::Type::List};

    module.children.emplace_back(
        Node{.type = Node::Type::Symbol, .lexeme = "do"});

    while (!reader.atEof())
    {
        reader.skipWhitespace();
        auto op_expr = ReadExpr(reader);
        if (!op_expr)
            break;
        module.children.emplace_back(*op_expr);
    }

    return module;
}
