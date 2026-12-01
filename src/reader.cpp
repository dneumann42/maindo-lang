#include "reader.hpp"
#include "utf8.hpp"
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

[[noreturn]] void Fail(const Reader &reader, std::size_t at, const std::string &message)
{
    const auto offset = static_cast<std::uint32_t>(std::min<std::size_t>(at, UINT32_MAX - 1));
    throw maindo::Diagnostic(maindo::source_position(reader.source, offset) + ": " + message,
                             maindo::source_trace(reader.filename, reader.source, offset, "parse"));
}

[[noreturn]] void Fail(const Reader &reader, const std::string &message)
{
    Fail(reader, reader.index, message);
}

class Nesting
{
public:
    explicit Nesting(Reader &reader) : reader(reader), previous(reader.nesting)
    {
        descend();
    }
    ~Nesting() { reader.nesting = previous; }

    void descend()
    {
        if (reader.nesting >= 512) Fail(reader, "syntax nesting limit exceeded");
        ++reader.nesting;
    }

private:
    Reader &reader;
    unsigned previous;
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
    const auto next = static_cast<unsigned char>(Peek(reader, 0));
    return next >= 'A' && next <= 'Z';
}

Node ReadSymbol(Reader &reader)
{
    const auto start = reader.index;
    while (IsSymbolChar(reader.chr()))
        reader.next();
    if (reader.index == start)
        Fail(reader, "expected a symbol");
    return {Type::Symbol, std::string(reader.source.substr(start, reader.index - start)), {},
            static_cast<std::uint32_t>(start)};
}

Node TypeNode(::Type type, std::uint32_t offset)
{
    Node literal{Type::TypeLiteral, {}, {}, offset};
    literal.annotation = std::make_shared<const ::Type>(std::move(type));
    return literal;
}

Node ReadTypeLiteral(Reader &reader)
{
    auto name = ReadSymbol(reader);
    if (name.lexeme == "Bool") name.lexeme = "Boolean";
    return TypeNode({std::move(name.lexeme), {}}, name.offset);
}

bool IsNamed(const Node &node, std::string_view name)
{
    return node.type == Type::Symbol && node.lexeme == name;
}

bool IsPostfix(const Reader &reader, const Node &node)
{
    return node.type == Type::Symbol && !node.annotation &&
           std::ranges::find(reader.postfixCommands, node.lexeme) != reader.postfixCommands.end();
}

bool HasPostfix(const Reader &reader, const std::vector<Node> &terms)
{
    return terms.size() >= 2 && IsPostfix(reader, terms[1]) &&
           !(terms.front().type == Type::Symbol && is_command_declaration(terms.front().lexeme));
}

bool HasTypedPostfix(const Reader &reader, const std::vector<Node> &terms)
{
    return terms.size() >= 3 && is_type_node(terms[1]) && IsPostfix(reader, terms[2]);
}

// The reader marks ~x as ($insert x) and ~@xs as ($splice xs).
bool IsMarker(const Node &node, std::string_view name)
{
    return node.type == Type::List && node.lexeme.empty() && node.children.size() == 2 &&
           IsNamed(node.children[0], name);
}

void FoldTypeOperator(std::vector<Node> &terms, std::string_view op, std::string_view name)
{
    std::size_t output = 0;
    for (std::size_t i = 0; i < terms.size();)
    {
        const auto first = i++;
        if (i + 1 < terms.size() && IsNamed(terms[i], op) &&
            is_type_node(terms[first]) && is_type_node(terms[i + 1]))
        {
            ::Type compound{std::string(name), {}};
            const auto append = [&](const ::Type &operand) {
                if (operand.name == name)
                    compound.subclass.insert(compound.subclass.end(), operand.subclass.begin(),
                                             operand.subclass.end());
                else
                    compound.subclass.push_back(operand);
            };
            append(*terms[first].annotation);
            do
            {
                append(*terms[i + 1].annotation);
                i += 2;
            } while (i + 1 < terms.size() && IsNamed(terms[i], op) && is_type_node(terms[i + 1]));
            terms[output] = TypeNode(std::move(compound), terms[first].offset);
        }
        else if (output != first)
            terms[output] = std::move(terms[first]);
        ++output;
    }
    terms.resize(output);
}

Node Combine(Reader &reader, std::vector<Node> terms,
             bool parenthesized = false)
{
    const Nesting nesting(reader);
    const auto offset = terms.empty() ? maindo::no_offset : terms.front().offset;
    FoldTypeOperator(terms, "&", "Intersection");
    FoldTypeOperator(terms, "|", "Union");
    if (parenthesized && !terms.empty() && terms.front().type == Type::Symbol)
    {
        const auto reference = reference_type_name(terms.front().lexeme);
        if (!reference.empty())
        {
            if (terms.size() == 1) return TypeNode({std::string(reference), {}}, offset);
            if (terms.size() == 2)
                if (auto element = type_from_node(terms[1]))
                    return TypeNode({std::string(reference), {std::move(*element)}}, offset);
        }
    }
    if (parenthesized && terms.size() >= 2)
    {
        const bool arrow = IsNamed(terms[terms.size() - 2], "->");
        const bool intersection = terms.size() >= 3 && IsNamed(terms.front(), "&");
        const bool union_type = IsNamed(terms.front(), "|");
        const auto &constructor = terms.front();
        // (type T) is the metatype of T; (type Name definition) declares a type.
        const bool metatype = IsNamed(constructor, "type") && terms.size() == 2;
        const bool application = is_type_node(constructor) && constructor.annotation->subclass.empty() &&
            (constructor.annotation->name == "List" || constructor.annotation->name == "Record" ||
             is_reference_type(constructor.annotation->name));
        if (arrow || intersection || union_type || metatype || application)
        {
            ::Type compound{arrow ? "Function" : intersection ? "Intersection" :
                            union_type ? "Union" : metatype ? "Type" : constructor.annotation->name, {}};
            for (std::size_t i = arrow ? 0 : 1; i < terms.size(); ++i)
            {
                if (arrow && i == terms.size() - 2) continue;
                auto type = type_from_node(terms[i]);
                if (!type) Fail(reader, terms[i].offset, "expected a type argument in " + compound.name);
                compound.subclass.push_back(std::move(*type));
            }
            return TypeNode(std::move(compound), offset);
        }
    }
    // A type term directly before a binding command annotates the binding,
    // as in `x (List Number) := ...` or `(x Number = 5)`.
    if (HasTypedPostfix(reader, terms))
    {
        terms[0].annotation = terms[1].annotation;
        terms.erase(terms.begin() + 1);
    }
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
    if (HasPostfix(reader, terms))
    {
        if (terms.size() == 2)
            Fail(reader,
                 "expected an expression after '" + terms[1].lexeme + "'");
        Node left = std::move(terms[0]);
        Node command = std::move(terms[1]);
        // The marker distinguishes infix pairs from a prefix call to '='.
        if (IsNamed(command, "=")) postfix = "=";
        terms.erase(terms.begin(), terms.begin() + 2);
        Node right = Combine(reader, std::move(terms));
        terms.clear();
        terms.emplace_back(std::move(command));
        terms.emplace_back(std::move(left));
        terms.emplace_back(std::move(right));
    }
    // (~f) calls the inserted value, just as (f) calls f.
    const bool inserted = terms.size() == 1 &&
        (IsMarker(terms.front(), "$insert") || IsMarker(terms.front(), "$splice"));
    if (terms.size() == 1 && !(parenthesized && inserted) &&
        (!parenthesized || terms.front().type == Type::List ||
         (terms.front().annotation && terms.front().type == Type::TypeLiteral &&
          !terms.front().annotation->subclass.empty())))
        return std::move(terms.front());
    return {Type::List, std::move(postfix), std::move(terms), offset};
}

Node ReadTerm(Reader &reader);

// A ` template reads as ordinary calls that build syntax when they run:
// literal parts are quoted, ~x inserts a value, ~@xs splices a list.
Node Template(const Reader &reader, const Node &node)
{
    Node result;
    if (IsMarker(node, "$insert"))
        result = node.children[1];
    else if (IsMarker(node, "$splice"))
        Fail(reader, "~@ splices into a list template");
    else if (node.type != Type::List)
    {
        auto literal = node;
        result = Form("quote", {std::move(literal)});
        result.offset = node.offset;
        return result;
    }
    else
    {
        std::vector<Node> parts, run;
        const auto flush = [&] {
            if (!run.empty()) parts.push_back(list_form(std::move(run), node.offset));
            run.clear();
        };
        for (const auto &child : node.children)
        {
            if (IsMarker(child, "$splice"))
            {
                flush();
                parts.push_back(child.children[1]);
            }
            else
                run.push_back(Template(reader, child));
        }
        flush();
        result = Form(node.lexeme == "=" ? "syntax-pair" : "syntax-form", {list_form(std::move(parts), node.offset)});
    }
    result.offset = node.offset;
    if (node.annotation)
    {
        result = Form("syntax-annotate", {std::move(result), Form("quote", {TypeNode(*node.annotation, node.offset)})});
        result.offset = node.offset;
    }
    return result;
}

std::optional<::Type> ReadBlockType(Reader &reader)
{
    reader.next(2);
    std::vector<Node> terms;
    while (true)
    {
        SkipTrivia(reader, false);
        if (!StartsType(reader) && reader.chr() != '(' && reader.chr() != '&') return std::nullopt;
        terms.push_back(ReadTerm(reader));
        if (!is_type_node(terms.back())) return std::nullopt;
        const auto end = reader.index;
        SkipTrivia(reader, false);
        if (reader.chr() == '{')
        {
            reader.index = end;
            return type_from_node(Combine(reader, std::move(terms)));
        }
        if ((reader.chr() != '|' && reader.chr() != '&') ||
            IsSymbolChar(Peek(reader, 1)))
            return std::nullopt;
        terms.push_back(ReadSymbol(reader));
    }
}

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

// Reads the terms after the opener at `opener` through `closing`. Parentheses
// may be empty and read type forms; \( and .[ hold one expression.
Node ReadGroup(Reader &reader, std::size_t opener, char closing, bool parenthesized)
{
    reader.readPath = false;
    auto terms = ReadTerms(reader, closing, true);
    if (reader.atEof())
        Fail(reader, opener, std::string("expected '") + closing + "'");
    if (!parenthesized && terms.empty())
        Fail(reader, "expected an expression");
    // (m.name) calls the value at the path, just as (name) calls name.
    const bool call_path = parenthesized && terms.size() == 1 && reader.readPath;
    const auto offset = terms.empty() ? maindo::no_offset : terms.front().offset;
    auto expression = call_path ? Node{Type::List, {}, std::move(terms), offset}
                                : Combine(reader, std::move(terms), parenthesized);
    reader.next();
    return expression;
}

Node ReadSequence(Reader &reader, char closing, bool literalList, std::size_t opener = 0)
{
    std::vector<Node> items;
    while (true)
    {
        SkipTrivia(reader, true);
        if (reader.atEof())
        {
            if (closing)
                Fail(reader, opener, std::string("expected '") + closing + "'");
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
        if (literalList)
        {
            FoldTypeOperator(terms, "&", "Intersection");
            FoldTypeOperator(terms, "|", "Union");
        }
        if (literalList && !HasPostfix(reader, terms) && !HasTypedPostfix(reader, terms) &&
            !IsNamed(terms.front(), "^"))
        {
            for (auto &term : terms)
                items.emplace_back(std::move(term));
        }
        else
            items.push_back(Combine(reader, std::move(terms)));
        if (reader.chr() == ',')
            reader.next();
    }
    if (literalList) return list_form(std::move(items), static_cast<std::uint32_t>(opener));
    return Form("do", std::move(items));
}

Node ReadString(Reader &reader, bool interpolate = true)
{
    const auto opener = reader.index;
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
            if (!interpolate) Fail(reader, "Char literals cannot contain interpolation");
            if (!literal.empty())
                parts.emplace_back(Atom(Type::String, literal));
            literal.clear();
            {
                Capture interpolation(reader, "interpolation");
                const auto start = reader.index - 1;
                reader.next();
                parts.emplace_back(ReadGroup(reader, start, ')', false));
                interpolation.finish();
            }
            continue;
        case '0':
            literal += '\0';
            break;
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
    Fail(reader, opener, "unterminated string");
}

Node ReadPrimary(Reader &reader)
{
    if (reader.chr() == '&')
    {
        const auto modifier = Peek(reader, 1);
        const std::size_t width = std::string_view("!^+").contains(modifier) ? 2 : 1;
        const auto element_start = Peek(reader, width);
        if ((element_start >= 'A' && element_start <= 'Z') || element_start == '(')
        {
            const auto offset = static_cast<std::uint32_t>(reader.index);
            const auto name = reference_type_name(reader.source.substr(reader.index, width));
            reader.next(width);
            const auto element = element_start == '(' ? ReadList(reader) : ReadTypeLiteral(reader);
            auto type = type_from_node(element);
            if (!type && element.type == Type::List && element.children.size() == 1)
                type = type_from_node(element.children.front());
            if (!type) Fail(reader, "expected a reference element type");
            return TypeNode({std::string(name), {std::move(*type)}}, offset);
        }
        if (modifier == '^')
        {
            reader.next(2);
            return Atom(Type::Symbol, "&^");
        }
    }
    if (reader.allowBlockTypes && reader.chr() == '-' && Peek(reader, 1) == '>' &&
        !IsSymbolChar(Peek(reader, 2)))
    {
        // In a function type, the same arrow remains an ordinary symbol.
        auto probe = reader;
        probe.parts = nullptr;
        probe.allowBlockTypes = false;
        if (auto type = ReadBlockType(probe))
        {
            Capture group(reader, "block");
            {
                Capture prefix(reader, "block-type");
                reader.index = probe.index;
                prefix.finish();
            }
            SkipTrivia(reader, false);
            reader.next();
            auto body = ReadSequence(reader, '}', false);
            body.annotation = std::make_shared<const ::Type>(std::move(*type));
            group.finish();
            return body;
        }
    }
    if (reader.chr() == '.')
    {
        const auto start = reader.index;
        reader.next();
        auto name = ReadSymbol(reader);
        name.lexeme.insert(0, 1, '.');
        name.offset = static_cast<std::uint32_t>(start);
        return name;
    }
    if (reader.chr() == '#' && Peek(reader, 1) == '"')
    {
        const auto start = reader.index;
        reader.next();
        auto literal = ReadString(reader, false);
        const auto rune = literal.lexeme.empty() ? maindo::utf8::Rune{0, 0, false}
                                                 : maindo::utf8::decode(literal.lexeme);
        if (!rune.valid || rune.size != literal.lexeme.size())
            Fail(reader, start, "Char literal expects one Unicode scalar value");
        literal.type = Type::Char;
        return literal;
    }
    if (StartsType(reader))
        return ReadTypeLiteral(reader);
    switch (reader.chr())
    {
    case '(':
        return ReadList(reader);
    case '[':
    case '{':
    {
        const bool list = reader.chr() == '[';
        Capture group(reader, list ? "list" : "block");
        const auto opener = reader.index;
        reader.next();
        auto result = ReadSequence(reader, list ? ']' : '}', list, opener);
        group.finish();
        return result;
    }
    case '"':
        return ReadString(reader);
    case '\'':
        reader.next();
        SkipTrivia(reader, false);
        return Form("quote", {ReadTerm(reader)});
    case '`':
    {
        if (reader.templates) Fail(reader, "templates cannot be nested");
        reader.next();
        SkipTrivia(reader, false);
        ++reader.templates;
        auto body = ReadTerm(reader);
        --reader.templates;
        return Template(reader, body);
    }
    case '~':
    {
        if (!reader.templates) Fail(reader, "~ belongs inside a ` template");
        // ~ inserts one name, or the expression between parentheses as \( does
        // in a string; a .field or .[i] after it belongs to the template.
        const bool splice = Peek(reader, 1) == '@';
        reader.next(splice ? 2 : 1);
        --reader.templates;
        const auto opener = reader.index;
        auto value = reader.chr() == '('
            ? (reader.next(), ReadGroup(reader, opener, ')', false))
            : ReadPrimary(reader);
        ++reader.templates;
        return Form(splice ? "$splice" : "$insert", {std::move(value)});
    }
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
    Nesting nesting(reader);
    const auto next = Peek(reader, 1);
    const bool leadingDot = reader.chr() == '.' && IsSymbolChar(next) && !IsDigit(next);
    if (!IsSymbolChar(reader.chr()) &&
        !std::string_view("([{\"'`~").contains(reader.chr()) && !leadingDot)
        Fail(reader, "expected an expression");
    const auto start = static_cast<std::uint32_t>(reader.index);
    Capture term(reader, "term");
    auto expression = ReadPrimary(reader);
    expression.offset = start;
    // A trailing ... marks a command parameter that collects the remaining forms.
    if (expression.type == Type::Symbol && reader.chr() == '.' && Peek(reader, 1) == '.' &&
        Peek(reader, 2) == '.' && !IsSymbolChar(Peek(reader, 3)))
    {
        reader.next(3);
        expression.lexeme += "...";
    }
    reader.readPath = false;
    while (reader.chr() == '.')
    {
        reader.readPath = true;
        nesting.descend();
        std::vector<Node> operands;
        operands.reserve(3);
        operands.push_back(std::move(expression));
        if (Peek(reader, 1) == '[')
        {
            Capture index(reader, "index");
            const auto opener = reader.index + 1;
            reader.next(2);
            operands.push_back(ReadGroup(reader, opener, ']', false));
            expression = Form("[]", std::move(operands));
            index.finish();
        }
        else
        {
            reader.next();
            operands.push_back(ReadSymbol(reader));
            expression = Form(".", std::move(operands));
        }
    }
    expression.offset = start;
    term.finish();
    return expression;
}
} // namespace

void CollectPostfixCommands(const Node &program, std::vector<std::string_view> &commands)
{
    for (const auto &form : program.children)
    {
        const auto &parts = form.children;
        if (parts.size() >= 3 && IsNamed(parts.front(), "postfix-command") &&
            parts[1].type == Node::Type::Symbol)
            commands.push_back(parts[1].lexeme);
    }
}

std::span<const std::string_view> BuiltinPostfixCommands()
{
    static const auto base = [] {
        Node program;
        const auto add_builtin = [&](const char *, const char *filename,
                                     std::initializer_list<unsigned char> bytes) {
            const std::string source(bytes.begin(), bytes.end());
            // Base declares every postfix name, including := and =. Reading only
            // has to find the top-level declarations, so no names are needed yet.
            Reader reader{.source = source, .postfixCommands = {}, .filename = filename};
            program = ReadSequence(reader, '\0', false);
        };
#include "builtin_base.inc"
        return program;
    }();
    static const auto commands = [] {
        std::vector<std::string_view> names;
        CollectPostfixCommands(base, names);
        return names;
    }();
    return commands;
}

Node ReadList(Reader &reader)
{
    if (reader.chr() != '(')
        Fail(reader, "expected '('");
    Capture group(reader, "parens");
    const auto opener = reader.index;
    reader.next();
    auto list = ReadGroup(reader, opener, ')', true);
    group.finish();
    return list;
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
    // Skip a UTF-8 byte order mark.
    if (reader.index == 0 && reader.source.starts_with("\xEF\xBB\xBF"))
        reader.index = 3;
    // Discover file-scope declarations before grouping expressions, including
    // uses in earlier forms and inside command bodies.
    auto parser = reader;
    Node declarations;
    std::vector<std::string_view> commands;
    if (parser.source.substr(parser.index).find("postfix-command") != std::string_view::npos)
    {
        auto discovery = parser;
        discovery.parts = nullptr;
        declarations = ReadSequence(discovery, '\0', false);
        commands.assign(parser.postfixCommands.begin(), parser.postfixCommands.end());
        CollectPostfixCommands(declarations, commands);
        parser.postfixCommands = commands;
    }
    auto program = ReadSequence(parser, '\0', false);
    reader.index = parser.index;
    program.offset = 0;
    return program;
}
