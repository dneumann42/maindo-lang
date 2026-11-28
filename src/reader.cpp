#include "reader.hpp"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <utility>

bool Reader::atEof() noexcept
{
    return index >= source.size();
}

void Reader::next(std::size_t count) noexcept
{
    index += count;
}

char Reader::chr() noexcept
{
    return atEof() ? '\0' : source[index];
}

void Reader::skipWhitespace() noexcept
{
    while (IsWhitespace(chr()))
        next();
}

bool IsWhitespace(char chr) noexcept
{
    return std::isspace(static_cast<unsigned char>(chr)) != 0;
}

namespace
{
using Type = Node::Type;

Node Atom(Type type, std::string_view lexeme)
{
    return {.type = type, .lexeme = std::string(lexeme), .children = {}};
}

Node Form(std::string_view name, std::vector<Node> args = {})
{
    args.insert(args.begin(), Atom(Type::Symbol, name));
    return {.type = Type::List, .children = std::move(args)};
}

[[noreturn]] void Fail(const Reader &reader, std::string message)
{
    std::size_t line = 1;
    std::size_t column = 1;
    for (std::size_t i = 0; i < reader.index && i < reader.source.size(); ++i)
    {
        if (reader.source[i] == '\r' ||
            (reader.source[i] == '\n' &&
             (i == 0 || reader.source[i - 1] != '\r')))
        {
            ++line;
            column = 1;
        }
        else if (reader.source[i] != '\n')
            ++column;
    }
    throw std::runtime_error(std::to_string(line) + ":" +
                             std::to_string(column) + ": " + message);
}

bool IsNewline(char chr)
{
    return chr == '\n' || chr == '\r';
}

bool IsDigit(char chr)
{
    return chr >= '0' && chr <= '9';
}

bool IsSymbolChar(char chr)
{
    return chr != '\0' && !IsWhitespace(chr) && !SpecialChars.contains(chr);
}

char Peek(const Reader &reader, std::size_t offset)
{
    return reader.index + offset < reader.source.size()
               ? reader.source[reader.index + offset]
               : '\0';
}

void SkipTrivia(Reader &reader, bool includeNewlines)
{
    while (!reader.atEof())
    {
        const char chr = reader.chr();
        if (IsWhitespace(chr) && (includeNewlines || !IsNewline(chr)))
            reader.next();
        else if (chr == ';')
        {
            while (!reader.atEof() && !IsNewline(reader.chr()))
                reader.next();
        }
        else if (chr == '\\' && IsNewline(Peek(reader, 1)))
        {
            reader.next();
            if (reader.chr() == '\r' && Peek(reader, 1) == '\n')
                reader.next();
            reader.next();
        }
        else
            break;
    }
}

Node ReadSymbol(Reader &reader)
{
    const auto start = reader.index;
    while (IsSymbolChar(reader.chr()))
        reader.next();
    if (reader.index == start)
        Fail(reader, "expected a symbol");
    return Atom(Type::Symbol,
                reader.source.substr(start, reader.index - start));
}

bool IsNamed(const Node &node, std::string_view name)
{
    return node.type == Type::Symbol && node.lexeme == name;
}

bool HasPostfix(const Reader &reader, const std::vector<Node> &terms,
                bool parenthesized = false)
{
    return terms.size() >= 2 && terms[1].type == Type::Symbol &&
           (parenthesized || !IsNamed(terms[1], "=")) &&
           std::ranges::find(reader.postfixCommands, terms[1].lexeme) !=
               reader.postfixCommands.end();
}

Node Combine(Reader &reader, std::vector<Node> terms,
             bool parenthesized = false)
{
    if (!terms.empty() && IsNamed(terms.front(), "^"))
    {
        if (terms.size() == 1)
            Fail(reader, "expected an expression after '^'");
        terms.erase(terms.begin());
        return Form("return", {Combine(reader, std::move(terms))});
    }
    std::string postfix;
    if (HasPostfix(reader, terms, parenthesized))
    {
        if (terms.size() == 2)
            Fail(reader,
                 "expected an expression after '" + terms[1].lexeme + "'");
        Node left = std::move(terms[0]);
        Node command = std::move(terms[1]);
        // A call argument can distinguish this form from prefix equality.
        if (IsNamed(command, "=")) postfix = "=";
        terms.erase(terms.begin(), terms.begin() + 2);
        Node right = Combine(reader, std::move(terms));
        terms.clear();
        terms.emplace_back(std::move(command));
        terms.emplace_back(std::move(left));
        terms.emplace_back(std::move(right));
    }
    if (terms.size() == 1 &&
        (!parenthesized || terms.front().type == Type::List))
        return std::move(terms.front());
    return {.type = Type::List, .lexeme = std::move(postfix), .children = std::move(terms)};
}

Node ReadTerm(Reader &reader);

std::vector<Node> ReadTerms(Reader &reader, char closing, bool multiline)
{
    std::vector<Node> terms;
    while (true)
    {
        SkipTrivia(reader, multiline);
        const char chr = reader.chr();
        if (reader.atEof() || (closing && chr == closing) ||
            (!multiline && (IsNewline(chr) || chr == ',')))
            return terms;
        if (chr == '^' && terms.empty())
        {
            terms.emplace_back(Atom(Type::Symbol, "^"));
            reader.next();
        }
        else
            terms.emplace_back(ReadTerm(reader));
    }
}

Node ReadDelimitedExpression(Reader &reader, char closing)
{
    auto terms = ReadTerms(reader, closing, true);
    if (reader.atEof())
        Fail(reader, std::string("expected '") + closing + "'");
    if (terms.empty())
        Fail(reader, "expected an expression");
    auto expression = Combine(reader, std::move(terms));
    reader.next();
    return expression;
}

Node ReadSequence(Reader &reader, char closing, bool literalList)
{
    std::vector<Node> items;
    while (true)
    {
        SkipTrivia(reader, true);
        if (reader.atEof())
        {
            if (closing)
                Fail(reader, std::string("expected '") + closing + "'");
            break;
        }
        if (closing && reader.chr() == closing)
        {
            reader.next();
            break;
        }
        auto terms = ReadTerms(reader, closing, false);
        if (terms.empty())
            Fail(reader, "expected an expression before ','");
        if (literalList && !HasPostfix(reader, terms) &&
            !IsNamed(terms.front(), "^"))
        {
            for (auto &term : terms)
                items.emplace_back(std::move(term));
        }
        else
            items.emplace_back(Combine(reader, std::move(terms)));
        if (reader.chr() == ',')
            reader.next();
    }
    return Form(literalList ? "list" : "do", std::move(items));
}

Node ReadString(Reader &reader)
{
    reader.next();
    std::string literal;
    std::vector<Node> parts;
    while (!reader.atEof())
    {
        const char chr = reader.chr();
        reader.next();
        if (chr == '"')
        {
            if (parts.empty())
                return Atom(Type::String, literal);
            if (!literal.empty())
                parts.emplace_back(Atom(Type::String, literal));
            return Form("interpolate", std::move(parts));
        }
        if (chr != '\\')
        {
            literal += chr;
            continue;
        }
        switch (reader.chr())
        {
        case '(':
            if (!literal.empty())
                parts.emplace_back(Atom(Type::String, literal));
            literal.clear();
            reader.next();
            parts.emplace_back(ReadDelimitedExpression(reader, ')'));
            continue;
        case 'n':
            literal += '\n';
            break;
        case 'r':
            literal += '\r';
            break;
        case 't':
            literal += '\t';
            break;
        case '"':
        case '\\':
            literal += reader.chr();
            break;
        default:
            Fail(reader, "invalid string escape");
        }
        reader.next();
    }
    Fail(reader, "unterminated string");
}

Node ReadPrimary(Reader &reader)
{
    switch (reader.chr())
    {
    case '(':
        return ReadList(reader);
    case '[':
        reader.next();
        return ReadSequence(reader, ']', true);
    case '{':
        reader.next();
        return ReadSequence(reader, '}', false);
    case '"':
        return ReadString(reader);
    case '\'':
        reader.next();
        SkipTrivia(reader, false);
        return Form("quote", {ReadTerm(reader)});
    default:
        if (IsDigit(reader.chr()) ||
            ((reader.chr() == '-' || reader.chr() == '+') &&
             IsDigit(Peek(reader, 1))))
            return ReadNumber(reader);
        return ReadSymbol(reader);
    }
}

Node ReadTerm(Reader &reader)
{
    if (!IsSymbolChar(reader.chr()) &&
        !std::string_view("([{\"'").contains(reader.chr()))
        Fail(reader, "expected an expression");
    auto expression = ReadPrimary(reader);
    while (reader.chr() == '.')
    {
        reader.next();
        if (reader.chr() == '[')
        {
            reader.next();
            expression = Form("[]", {std::move(expression),
                                     ReadDelimitedExpression(reader, ']')});
        }
        else
            expression = Form(".", {std::move(expression), ReadSymbol(reader)});
    }
    return expression;
}
} // namespace

Node ReadList(Reader &reader)
{
    if (reader.chr() != '(')
        Fail(reader, "expected '('");
    reader.next();
    auto terms = ReadTerms(reader, ')', true);
    if (reader.atEof())
        Fail(reader, "expected ')'");
    reader.next();
    return Combine(reader, std::move(terms), true);
}

Node ReadNumber(Reader &reader)
{
    const auto start = reader.index;
    if (reader.chr() == '-' || reader.chr() == '+')
        reader.next();
    if (!IsDigit(reader.chr()))
        Fail(reader, "expected a number");
    while (IsDigit(reader.chr()))
        reader.next();
    if (reader.chr() == '.' && IsDigit(Peek(reader, 1)))
    {
        reader.next();
        while (IsDigit(reader.chr()))
            reader.next();
    }
    if (IsSymbolChar(reader.chr()))
        Fail(reader, "expected a delimiter after number");
    return Atom(Type::Number,
                reader.source.substr(start, reader.index - start));
}

std::optional<Node> ReadExpr(Reader &reader)
{
    SkipTrivia(reader, true);
    if (reader.atEof())
        return std::nullopt;
    return ReadTerm(reader);
}

Node Read(std::string_view source)
{
    Reader reader{.source = source};
    return Read(reader);
}

Node Read(Reader &reader)
{
    return ReadSequence(reader, '\0', false);
}
