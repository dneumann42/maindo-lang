#include "reader.hpp"
#include "diagnostics.hpp"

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
    return {type, std::string(lexeme), {}};
}

Node Form(std::string_view name, std::vector<Node> args = {})
{
    args.insert(args.begin(), Atom(Type::Symbol, name));
    return {Type::List, {}, std::move(args)};
}

[[noreturn]] void Fail(const Reader &reader, std::string message)
{
    const auto offset = static_cast<std::uint32_t>(std::min<std::size_t>(reader.index, UINT32_MAX - 1));
    const maindo::SourceText document{std::string(reader.filename), std::string(reader.source)};
    throw maindo::Diagnostic(maindo::source_position(reader.source, offset) + ": " + message,
                             maindo::source_trace(document, offset, "parse"));
}

class Nesting
{
public:
    explicit Nesting(Reader &reader) : reader(reader)
    {
        if (reader.nesting >= 512) Fail(reader, "syntax nesting limit exceeded");
        ++reader.nesting;
    }
    ~Nesting() { --reader.nesting; }

private:
    Reader &reader;
};

class Capture
{
public:
    Capture(Reader &reader, std::string_view kind)
        : reader(reader), parent(reader.parts), part{kind, reader.index, reader.index, {}}
    {
        if (parent) reader.parts = &part.children;
    }
    ~Capture() { reader.parts = parent; }

    void finish()
    {
        if (!parent) return;
        part.end = reader.index;
        parent->push_back(std::move(part));
    }

private:
    Reader &reader;
    std::vector<SourcePart> *parent;
    SourcePart part;
};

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
            const auto start = reader.index;
            while (!reader.atEof() && !IsNewline(reader.chr()))
                reader.next();
            if (reader.parts)
                reader.parts->push_back({"comment", start, reader.index, {}});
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

bool StartsType(const Reader &reader)
{
    const auto next = static_cast<unsigned char>(Peek(reader, 1));
    return Peek(reader, 0) == '<' && (std::isalpha(next) || next == '_');
}

::Type ReadType(Reader &reader);

::Type ReadTypeName(Reader &reader)
{
    const auto start = reader.index;
    while (IsSymbolChar(reader.chr()) && reader.chr() != '<' && reader.chr() != '>')
        reader.next();
    if (reader.index == start)
        Fail(reader, "expected a type name");
    return {std::string(reader.source.substr(start, reader.index - start)), {}};
}

::Type ReadType(Reader &reader)
{
    const Nesting nesting(reader);
    reader.next();
    auto type = ReadTypeName(reader);
    while (true)
    {
        const auto previous = reader.index;
        reader.skipWhitespace();
        if (reader.chr() == '>') break;
        if (reader.atEof()) Fail(reader, "expected '>' after type");
        if (previous == reader.index) Fail(reader, "expected whitespace between type parameters");
        type.subclass.push_back(reader.chr() == '<' ? ReadType(reader) : ReadTypeName(reader));
    }
    reader.next();
    return type;
}

Node ReadSymbol(Reader &reader)
{
    const auto start = reader.index;
    while (IsSymbolChar(reader.chr()) && (reader.index == start || !StartsType(reader)))
        reader.next();
    if (reader.index == start)
        Fail(reader, "expected a symbol");
    return {Type::Symbol, std::string(reader.source.substr(start, reader.index - start)), {},
            static_cast<std::uint32_t>(start)};
}

bool IsNamed(const Node &node, std::string_view name)
{
    return node.type == Type::Symbol && node.lexeme == name;
}

bool HasPostfix(const Reader &reader, const std::vector<Node> &terms,
                bool parenthesized = false)
{
    return terms.size() >= 2 && terms[1].type == Type::Symbol &&
           !terms[1].annotation && (parenthesized || !IsNamed(terms[1], "=")) &&
           std::ranges::find(reader.postfixCommands, terms[1].lexeme) !=
               reader.postfixCommands.end();
}

Node Combine(Reader &reader, std::vector<Node> terms,
             bool parenthesized = false)
{
    const Nesting nesting(reader);
    const auto offset = terms.empty() ? maindo::no_offset : terms.front().offset;
    if (!terms.empty() && IsNamed(terms.front(), "^"))
    {
        if (terms.size() == 1)
            Fail(reader, "expected an expression after '^'");
        terms.erase(terms.begin());
        auto form = Form("return", {Combine(reader, std::move(terms))});
        form.offset = offset;
        return form;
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
    return {Type::List, std::move(postfix), std::move(terms), offset};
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
            Capture marker(reader, "term");
            terms.emplace_back(Type::Symbol, "^", std::vector<Node>{}, static_cast<std::uint32_t>(reader.index));
            reader.next();
            marker.finish();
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
        Capture form(reader, "form");
        auto terms = ReadTerms(reader, closing, false);
        form.finish();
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
            {
                Capture interpolation(reader, "interpolation");
                reader.next();
                parts.emplace_back(ReadDelimitedExpression(reader, ')'));
                interpolation.finish();
            }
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
    if (StartsType(reader))
    {
        Node literal{Type::TypeLiteral, {}, {}};
        literal.annotation = std::make_shared<const ::Type>(ReadType(reader));
        return literal;
    }
    switch (reader.chr())
    {
    case '(':
        return ReadList(reader);
    case '[':
    case '{':
    {
        const bool list = reader.chr() == '[';
        Capture group(reader, list ? "list" : "block");
        reader.next();
        std::shared_ptr<const ::Type> annotation;
        if (!list && StartsType(reader))
        {
            Capture tag(reader, "term");
            annotation = std::make_shared<const ::Type>(ReadType(reader));
            tag.finish();
        }
        auto result = ReadSequence(reader, list ? ']' : '}', list);
        if (annotation)
            result.annotation = std::move(annotation);
        group.finish();
        if (!list && StartsType(reader))
            Fail(reader, "block annotations go after the '{'");
        return result;
    }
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
    const Nesting nesting(reader);
    if (!IsSymbolChar(reader.chr()) &&
        !std::string_view("([{\"'").contains(reader.chr()))
        Fail(reader, "expected an expression");
    const auto start = static_cast<std::uint32_t>(reader.index);
    Capture term(reader, "term");
    auto expression = ReadPrimary(reader);
    expression.offset = start;
    while (reader.chr() == '.')
    {
        if (Peek(reader, 1) == '[')
        {
            Capture index(reader, "index");
            reader.next(2);
            expression = Form("[]", {std::move(expression),
                                     ReadDelimitedExpression(reader, ']')});
            index.finish();
        }
        else
        {
            reader.next();
            expression = Form(".", {std::move(expression), ReadSymbol(reader)});
        }
    }
    if (expression.type != Type::TypeLiteral && StartsType(reader))
        expression.annotation = std::make_shared<const ::Type>(ReadType(reader));
    expression.offset = start;
    term.finish();
    return expression;
}
} // namespace

Node ReadList(Reader &reader)
{
    if (reader.chr() != '(')
        Fail(reader, "expected '('");
    Capture group(reader, "parens");
    reader.next();
    auto terms = ReadTerms(reader, ')', true);
    if (reader.atEof())
        Fail(reader, "expected ')'");
    reader.next();
    group.finish();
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
    if (IsSymbolChar(reader.chr()) && !StartsType(reader))
        Fail(reader, "expected a delimiter after number");
    return {Node::Type::Number, std::string(reader.source.substr(start, reader.index - start)), {},
            static_cast<std::uint32_t>(start)};
}

std::optional<Node> ReadExpr(Reader &reader)
{
    SkipTrivia(reader, true);
    if (reader.atEof())
        return std::nullopt;
    return ReadTerm(reader);
}

Node Read(std::string_view source, std::string_view filename)
{
    Reader reader{.source = source, .filename = filename};
    return Read(reader);
}

Node Read(Reader &reader)
{
    if (reader.source.size() >= maindo::no_offset)
        throw std::runtime_error("source exceeds the 32-bit location range");
    auto program = ReadSequence(reader, '\0', false);
    program.offset = 0;
    return program;
}
