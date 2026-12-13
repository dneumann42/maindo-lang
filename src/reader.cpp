#include "reader.hpp"
#include "builtin_sources.hpp"
#include "diagnostics.hpp"
#include "profile.hpp"

#include <algorithm>
#include <optional>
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

Node Form(std::string_view name, std::vector<Node> args, std::uint32_t offset = owl::no_offset)
{
    args.insert(args.begin(), Atom(Type::Symbol, name));
    return {Type::List, {}, std::move(args), offset};
}

[[noreturn]] void Fail(const Reader &reader, std::size_t at, const std::string &message)
{
    const auto offset = static_cast<std::uint32_t>(std::min<std::size_t>(at, UINT32_MAX - 1));
    throw owl::Diagnostic(owl::source_position(reader.source, offset) + ": " + message,
                             owl::source_trace(reader.filename, reader.source, offset, "parse"));
}

[[noreturn]] void Fail(const Reader &reader, const std::string &message)
{
    Fail(reader, reader.index, message);
}

// Points at a term when it has a source offset, else at the reader.
[[noreturn]] void Fail(const Reader &reader, const Node &term, const std::string &message)
{
    Fail(reader, term.offset == owl::no_offset ? reader.index : term.offset, message);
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

// Sets the template depth for a scope and restores it even when reading fails.
class TemplateDepth
{
public:
    TemplateDepth(Reader &reader, unsigned depth) : reader(reader), previous(reader.templates)
    {
        reader.templates = depth;
    }
    ~TemplateDepth() { reader.templates = previous; }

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

const ReaderCommand *FindReaderCommand(const Reader &reader, char marker)
{
    const auto command = std::ranges::find(reader.readerCommands, marker, &ReaderCommand::marker);
    return command == reader.readerCommands.end() ? nullptr : &*command;
}

const ReaderCommand *ExpressionCommand(const Reader &reader, char marker)
{
    const auto *command = FindReaderCommand(reader, marker);
    return command && command->mode == ReaderCommandMode::Expression ? command : nullptr;
}

bool IsSymbolChar(const Reader &reader, char chr)
{
    return chr != '\0' && !IsWhitespace(chr) && !SpecialChars.contains(chr) &&
           !ExpressionCommand(reader, chr);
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

Node Token(const Reader &reader, Type type, std::size_t start)
{
    return {type, std::string(reader.source.substr(start, reader.index - start)), {},
            static_cast<std::uint32_t>(start)};
}

// Index segments are unsigned integers. Ordinary numbers may be signed and
// may have a fractional part.
Node ReadNumericToken(Reader &reader, bool index)
{
    const auto start = reader.index;
    if (!index && (reader.chr() == '-' || reader.chr() == '+'))
        reader.next();
    if (!IsDigit(reader.chr()))
        Fail(reader, "expected a number");
    while (IsDigit(reader.chr()))
        reader.next();
    if (!index && reader.chr() == '.' && IsDigit(Peek(reader, 1)))
    {
        reader.next();
        while (IsDigit(reader.chr()))
            reader.next();
    }
    if (IsSymbolChar(reader, reader.chr()))
        Fail(reader, index ? "expected a delimiter after index" : "expected a delimiter after number");
    return Token(reader, Type::Number, start);
}

Node ReadSymbol(Reader &reader)
{
    const auto start = reader.index;
    while (IsSymbolChar(reader, reader.chr()))
        reader.next();
    if (reader.index == start)
        Fail(reader, "expected a symbol");
    return Token(reader, Type::Symbol, start);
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

// An optional type between the left operand and command annotates the binding.
std::size_t PostfixPosition(std::span<const Node> terms)
{
    return terms.size() >= 2 && is_type_node(terms[1]) ? 2 : 1;
}

enum class Grouping { Plain, ReaderPrefix, Postfix, TypedPostfix };

Grouping GroupTerms(const Reader &reader, const std::vector<Node> &terms)
{
    if (terms.empty()) return Grouping::Plain;
    if (PostfixPosition(terms) == 2 && terms.size() > 2 && IsPostfix(reader, terms[2]))
        return Grouping::TypedPostfix;
    const auto &head = terms.front();
    if (head.type == Type::Symbol && head.lexeme.size() == 1 &&
        ExpressionCommand(reader, head.lexeme.front()))
        return Grouping::ReaderPrefix;
    if (terms.size() >= 2 && IsPostfix(reader, terms[1]) &&
        !(terms.front().type == Type::Symbol && is_command_declaration(terms.front().lexeme)))
        return Grouping::Postfix;
    return Grouping::Plain;
}

// The reader marks ~x and ~@xs as one-child lists tagged by lexeme. Source
// syntax never gives a list these lexemes, so ($insert x) stays literal.
constexpr std::string_view InsertMarker = "~";
constexpr std::string_view SpliceMarker = "~@";

bool IsMarker(const Node &node, std::string_view marker)
{
    return node.type == Type::List && node.lexeme == marker && node.children.size() == 1;
}

Node Combine(Reader &reader, std::vector<Node> terms, bool parenthesized = false)
{
    const Nesting nesting(reader);
    const auto offset = terms.empty() ? owl::no_offset : terms.front().offset;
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
        // (type T) is the metatype of T.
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
    auto grouping = GroupTerms(reader, terms);
    if (grouping == Grouping::TypedPostfix)
    {
        terms[0].annotation = terms[1].annotation;
        terms.erase(terms.begin() + 1);
        grouping = GroupTerms(reader, terms);
    }
    if (grouping == Grouping::ReaderPrefix)
    {
        const auto &marker = terms.front().lexeme;
        const auto &command = *ExpressionCommand(reader, marker.front());
        if (terms.size() == 1)
            Fail(reader, terms.front(), "expected an expression after '" + marker + "'");
        terms.erase(terms.begin());
        return Form(command.target, {Combine(reader, std::move(terms))}, offset);
    }
    if (!terms.empty() && (IsNamed(terms.front(), "=") || IsNamed(terms.front(), "@@=")))
        Fail(reader, terms.front(), "assignment operator requires a left operand");
    if (grouping == Grouping::Postfix)
    {
        if (terms.size() == 2)
            Fail(reader, terms[1], "expected an expression after '" + terms[1].lexeme + "'");
        Node left = std::move(terms[0]);
        Node command = std::move(terms[1]);
        // Keep the postfix origin of a pair for syntax consumers.
        const auto marker = IsNamed(command, ":") ? ":" : "";
        terms.erase(terms.begin(), terms.begin() + 2);
        Node right = Combine(reader, std::move(terms));
        terms.clear();
        terms.emplace_back(std::move(command));
        terms.emplace_back(std::move(left));
        terms.emplace_back(std::move(right));
        return {Type::List, marker, std::move(terms), offset};
    }
    // Parentheses always call: (f), ((f)), (m.name) and (~f) call what they
    // hold. Only a compound type such as ((List Int)) stays the type.
    if (terms.size() == 1 &&
        (!parenthesized || (terms.front().annotation && terms.front().type == Type::TypeLiteral &&
                            !terms.front().annotation->subclass.empty())))
        return std::move(terms.front());
    return {Type::List, {}, std::move(terms), offset};
}

Node ReadTerm(Reader &reader);

// A ` template reads as ordinary calls that build syntax when they run:
// literal parts are quoted, ~x inserts a value, ~@xs splices a list.
Node Template(const Reader &reader, const Node &node)
{
    Node result;
    if (IsMarker(node, InsertMarker))
        result = node.children[0];
    else if (IsMarker(node, SpliceMarker))
        Fail(reader, "~@ splices into a list template");
    else if (node.type != Type::List)
    {
        return Form("quote", {node}, node.offset);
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
            if (IsMarker(child, SpliceMarker))
            {
                flush();
                parts.push_back(child.children[0]);
            }
            else
                run.push_back(Template(reader, child));
        }
        flush();
        result = Form(node.lexeme == ":" ? "syntax-pair" : "syntax-form", {list_form(std::move(parts), node.offset)});
    }
    result.offset = node.offset;
    if (node.annotation)
    {
        return Form("syntax-annotate",
                    {std::move(result), Form("quote", {TypeNode(*node.annotation, node.offset)})},
                    node.offset);
    }
    return result;
}

std::optional<::Type> ReadBlockType(Reader &reader)
{
    reader.next(2);
    SkipTrivia(reader, false);
    if (!StartsType(reader) && reader.chr() != '(' && reader.chr() != '&')
        return std::nullopt;
    auto type = type_from_node(ReadTerm(reader));
    if (!type) return std::nullopt;
    const auto end = reader.index;
    SkipTrivia(reader, false);
    if (reader.chr() != '{') return std::nullopt;
    reader.index = end;
    return type;
}

const ReaderCommand *TermsCommand(Reader &reader)
{
    const auto *command = FindReaderCommand(reader, reader.chr());
    return command && command->mode == ReaderCommandMode::Terms &&
           !IsSymbolChar(reader, Peek(reader, 1)) ? command : nullptr;
}

Node ReadTermsCommand(Reader &reader, const ReaderCommand &command, char closing, bool multiline);

std::vector<Node> ReadTerms(Reader &reader, char closing, bool multiline,
                            bool *wholeCommand = nullptr)
{
    std::vector<Node> terms;
    while (true)
    {
        SkipTrivia(reader, multiline);
        const char chr = reader.chr();
        if (reader.atEof() || (closing && chr == closing) ||
            (!multiline && (IsNewline(chr) || chr == ',')))
            return terms;
        if (const auto *command = TermsCommand(reader))
        {
            if (wholeCommand && terms.empty()) *wholeCommand = true;
            terms.push_back(ReadTermsCommand(reader, *command, closing, multiline));
            return terms;
        }
        if (terms.empty() && ExpressionCommand(reader, chr))
        {
            Capture marker(reader, "term");
            terms.emplace_back(Type::Symbol, std::string(1, chr), std::vector<Node>{}, static_cast<std::uint32_t>(reader.index));
            reader.next();
            marker.finish();
        }
        else
            terms.emplace_back(ReadTerm(reader));
    }
}

Node ReadTermsCommand(Reader &reader, const ReaderCommand &command, char closing, bool multiline)
{
    const Nesting nesting(reader);
    const auto start = static_cast<std::uint32_t>(reader.index);
    {
        Capture marker(reader, "term");
        reader.next();
        marker.finish();
    }
    return Form(command.target, ReadTerms(reader, closing, multiline), start);
}

// A call can be empty or represent a type. Interpolation, indexing and
// template inserts hold one expression.
Node ReadGroup(Reader &reader, std::size_t opener, bool parenthesized = false)
{
    reader.next();
    bool wholeCommand = false;
    auto terms = ReadTerms(reader, ')', true, &wholeCommand);
    if (reader.atEof())
        Fail(reader, opener, "expected ')'");
    if (!parenthesized && terms.empty())
        Fail(reader, "expected an expression");
    auto expression = Combine(reader, std::move(terms), parenthesized && !wholeCommand);
    reader.next();
    return expression;
}

// Lists hold terms, postfix pairs, and line forms ending in a brace block.
Node ReadListItems(Reader &reader, std::size_t opener)
{
    std::vector<Node> items;
    std::vector<Node> pending;
    const auto take = [&](std::size_t count) {
        const auto end = pending.begin() + static_cast<std::ptrdiff_t>(count);
        std::vector<Node> terms(std::make_move_iterator(pending.begin()), std::make_move_iterator(end));
        pending.erase(pending.begin(), end);
        items.push_back(Combine(reader, std::move(terms)));
    };
    // Settles every pending term that can no longer join a later one.
    const auto settle = [&](bool done) {
        while (!pending.empty())
        {
            if (IsPostfix(reader, pending.front()))
                Fail(reader, pending.front(), "expected an expression before '" + pending.front().lexeme + "'");
            const auto op = PostfixPosition(pending);
            if (pending.size() <= op && !done) return;
            const bool hasCommand = pending.size() > op && IsPostfix(reader, pending[op]);
            if (hasCommand && pending.size() == op + 1)
            {
                if (!done) return;
                Fail(reader, pending[op], "expected an expression after '" + pending[op].lexeme + "'");
            }
            take(hasCommand ? op + 2 : 1);
        }
    };
    std::vector<Node> line;
    bool bareHead = false;
    bool finalBlock = false;
    const auto finish_line = [&] {
        const auto op = PostfixPosition(pending);
        const bool awaitingOperand = pending.size() == op + 1 && IsPostfix(reader, pending[op]);
        if (!awaitingOperand && line.size() > 1 && bareHead && finalBlock &&
            GroupTerms(reader, line) == Grouping::Plain && !IsPostfix(reader, line.front()))
        {
            pending.push_back(Combine(reader, std::move(line)));
        }
        else
        {
            for (auto &term : line)
            {
                pending.push_back(std::move(term));
                settle(false);
            }
        }
        line.clear();
        bareHead = false;
        finalBlock = false;
        settle(false);
    };
    // The terms of each source line stay one "form" part, so tools keep the
    // author's layout. The parts do not change what the list holds.
    std::optional<Capture> form;
    const auto close_form = [&] {
        if (!form) return;
        form->finish();
        form.reset();
    };
    while (true)
    {
        SkipTrivia(reader, false);
        const char chr = reader.chr();
        if (IsNewline(chr) || chr == ',')
        {
            finish_line();
            close_form();
            reader.next();
            continue;
        }
        if (reader.atEof())
            Fail(reader, opener, "expected ']'");
        if (chr == ']')
        {
            finish_line();
            close_form();
            reader.next();
            break;
        }
        if (ExpressionCommand(reader, chr))
            Fail(reader, "'" + std::string(1, chr) + "' belongs in a block, not a list");
        if (!form) form.emplace(reader, "form");
        if (const auto *command = TermsCommand(reader))
        {
            line.push_back(ReadTermsCommand(reader, *command, ']', false));
            finalBlock = false;
        }
        else
        {
            auto term = ReadTerm(reader);
            if (line.empty())
                bareHead = IsSymbolChar(reader, chr) && term.type == Type::Symbol;
            finalBlock = chr == '{' && term.type == Type::List && !term.children.empty() &&
                         IsNamed(term.children.front(), "do");
            line.push_back(std::move(term));
        }
    }
    settle(true);
    return list_form(std::move(items), static_cast<std::uint32_t>(opener));
}

void DeclareReaderCommand(Reader &reader, const std::vector<Node> &terms,
                          std::vector<ReaderCommand> &commands)
{
    if (terms.size() != 4 || terms[1].type != Type::String || terms[1].lexeme.size() != 1 ||
        terms[3].type != Type::Symbol || terms[3].annotation)
        Fail(reader, terms.front(), "expected reader-command \"marker\" expression|block|terms target");
    const char marker = terms[1].lexeme.front();
    if (marker <= 0 || marker > '~' || !std::ispunct(static_cast<unsigned char>(marker)) ||
        SpecialChars.contains(marker) || std::string_view("&+-").contains(marker))
        Fail(reader, terms[1], "expected a single reader command punctuation character");
    ReaderCommandMode mode;
    if (IsNamed(terms[2], "expression"))
        mode = ReaderCommandMode::Expression;
    else if (IsNamed(terms[2], "block"))
        mode = ReaderCommandMode::Block;
    else if (IsNamed(terms[2], "terms"))
        mode = ReaderCommandMode::Terms;
    else
        Fail(reader, terms[2], "expected reader command mode 'expression', 'block', or 'terms'");
    if (const auto *existing = FindReaderCommand(reader, marker))
    {
        if (existing->mode != mode || existing->target != terms[3].lexeme)
            Fail(reader, terms[1], "conflicting reader command for '" + std::string(1, marker) + "'");
        return;
    }
    commands.push_back({marker, mode, terms[3].lexeme});
    reader.readerCommands = commands;
}

Node ReadSequence(Reader &reader, char closing, std::size_t opener = 0,
                  std::vector<ReaderCommand> *commands = nullptr)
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
        if (IsNamed(terms.front(), "reader-command"))
        {
            if (!commands) Fail(reader, terms.front(), "reader-command belongs at file scope");
            DeclareReaderCommand(reader, terms, *commands);
        }
        else
            items.push_back(Combine(reader, std::move(terms)));
        if (reader.chr() == ',')
            reader.next();
    }
    return Form("do", std::move(items));
}

Node ReadDelimitedSequence(Reader &reader)
{
    const auto opener = reader.index;
    const bool list = reader.chr() == '[';
    reader.next();
    return list ? ReadListItems(reader, opener) : ReadSequence(reader, '}', opener);
}

Node ReadString(Reader &reader)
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
        if (reader.chr() == '(')
        {
            if (!literal.empty())
                parts.emplace_back(Atom(Type::String, literal));
            literal.clear();
            Capture interpolation(reader, "interpolation");
            parts.emplace_back(ReadGroup(reader, reader.index - 1));
            interpolation.finish();
            continue;
        }
        constexpr std::string_view escapes = "0nrt\"\\";
        constexpr char values[] = "\0\n\r\t\"\\";
        const auto escape = escapes.find(reader.chr());
        if (escape == std::string_view::npos)
            Fail(reader, "invalid string escape");
        literal += values[escape];
        reader.next();
    }
    Fail(reader, opener, "unterminated string");
}

bool IsForm(const Node &node, std::string_view head)
{
    return node.type == Type::List && node.lexeme.empty() && !node.children.empty() &&
           IsNamed(node.children.front(), head);
}

// The leading terms stay on the marker's line. The block ends the command,
// so later terms belong to the enclosing form.
Node ReadBlockCommand(Reader &reader, const ReaderCommand &command)
{
    const auto start = reader.index;
    Capture capture(reader, command.target == "lambda" ? "lambda" : "reader-command");
    const auto missingBlock = "expected '{' to finish the " + std::string(1, command.marker) +
                              " " + command.target;
    reader.next();
    std::vector<Node> parts;
    while (true)
    {
        SkipTrivia(reader, false);
        const char chr = reader.chr();
        if (reader.atEof() || IsNewline(chr) || std::string_view(",)]}").contains(chr))
            Fail(reader, start, missingBlock);
        const bool arrow = chr == '-' && Peek(reader, 1) == '>' && !IsSymbolChar(reader, Peek(reader, 2));
        const bool body = chr == '{' || chr == '[' || arrow;
        // A braced or bracketed body is read itself, not as a term, so a
        // following .field suffix belongs to the marker's form, not the body.
        std::optional<Node> parsed;
        if (chr == '{' || chr == '[')
        {
            Capture group(reader, chr == '{' ? "block" : "list");
            parsed = ReadDelimitedSequence(reader);
            group.finish();
        }
        auto term = parsed ? std::move(*parsed) : ReadTerm(reader);
        if (!body)
        {
            parts.push_back(std::move(term));
            continue;
        }
        if (!IsForm(term, "do") && !is_list_form(term))
            Fail(reader, term, arrow ? "expected a class and '{' after '->'"
                                     : missingBlock);
        parts.push_back(std::move(term));
        break;
    }
    capture.finish();
    return Form(command.target, std::move(parts), static_cast<std::uint32_t>(start));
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
        !IsSymbolChar(reader, Peek(reader, 2)))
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
            auto body = ReadDelimitedSequence(reader);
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
    if (const auto *command = FindReaderCommand(reader, reader.chr());
        command && command->mode == ReaderCommandMode::Block)
    {
        if (command->marker == '#' && command->target == "lambda" && Peek(reader, 1) == '"')
            Fail(reader, "a Char is written (char \"a\")");
        // Block markers other than lambda start only at a { or [ on the
        // same line, so (@ x) and (% a b) keep their ordinary symbol reading.
        bool bracket = command->target == "lambda";
        if (!bracket)
        {
            auto index = reader.index + 1;
            while (index < reader.source.size() &&
                   (reader.source[index] == ' ' || reader.source[index] == '\t'))
                ++index;
            bracket = index < reader.source.size() &&
                      (reader.source[index] == '{' || reader.source[index] == '[');
        }
        if (bracket) return ReadBlockCommand(reader, *command);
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
        Capture group(reader, reader.chr() == '[' ? "list" : "block");
        auto result = ReadDelimitedSequence(reader);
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
        auto body = [&] {
            const TemplateDepth depth(reader, reader.templates + 1);
            return ReadTerm(reader);
        }();
        return Template(reader, body);
    }
    case '~':
    {
        if (!reader.templates) Fail(reader, "~ belongs inside a ` template");
        // ~ inserts one name, or the expression between parentheses as \( does
        // in a string; a .field or .[i] after it belongs to the template.
        const bool splice = Peek(reader, 1) == '@';
        reader.next(splice ? 2 : 1);
        const TemplateDepth depth(reader, reader.templates - 1);
        auto value = reader.chr() == '('
            ? ReadGroup(reader, reader.index)
            : ReadPrimary(reader);
        return {Type::List, std::string(splice ? SpliceMarker : InsertMarker), {std::move(value)}};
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
    const bool leadingDot = reader.chr() == '.' && IsSymbolChar(reader, next) && !IsDigit(next);
    if (!IsSymbolChar(reader, reader.chr()) &&
        !std::string_view("([{\"'`~").contains(reader.chr()) && !leadingDot)
        Fail(reader, "expected an expression");
    const auto start = static_cast<std::uint32_t>(reader.index);
    Capture term(reader, "term");
    auto expression = ReadPrimary(reader);
    expression.offset = start;
    // A trailing ... marks a command parameter that collects the remaining forms.
    if (expression.type == Type::Symbol && reader.chr() == '.' && Peek(reader, 1) == '.' &&
        Peek(reader, 2) == '.' && !IsSymbolChar(reader, Peek(reader, 3)))
    {
        reader.next(3);
        expression.lexeme += "...";
    }
    // xs.0 and xs.(i) index, and a.b reads a field.
    while (reader.chr() == '.')
    {
        nesting.descend();
        std::vector<Node> operands;
        operands.reserve(3);
        operands.push_back(std::move(expression));
        if (Peek(reader, 1) == '[')
            Fail(reader, "index with xs.0 or xs.(i)");
        if (Peek(reader, 1) == '(' || IsDigit(Peek(reader, 1)))
        {
            Capture index(reader, "index");
            reader.next();
            operands.push_back(reader.chr() == '(' ? ReadGroup(reader, reader.index)
                                                   : ReadNumericToken(reader, true));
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

namespace
{
struct BuiltinSyntax
{
    Node base;
    std::vector<std::string_view> postfix;
    std::vector<ReaderCommand> commands;
};

const BuiltinSyntax &GetBuiltinSyntax()
{
    static const auto syntax = [] {
        BuiltinSyntax result;
        const auto &base = owl::builtin_base_source();
        Reader reader{.source = base.text, .postfixCommands = {}, .filename = base.filename,
                      .readerCommands = {}};
        result.base = ReadSequence(reader, '\0', 0, &result.commands);
        CollectPostfixCommands(result.base, result.postfix);
        return result;
    }();
    return syntax;
}
} // namespace

std::span<const std::string_view> BuiltinPostfixCommands()
{
    return GetBuiltinSyntax().postfix;
}

std::span<const ReaderCommand> BuiltinReaderCommands()
{
    return GetBuiltinSyntax().commands;
}

Node ReadList(Reader &reader)
{
    if (reader.chr() != '(')
        Fail(reader, "expected '('");
    Capture group(reader, "parens");
    auto list = ReadGroup(reader, reader.index, true);
    group.finish();
    return list;
}

Node ReadNumber(Reader &reader)
{
    return ReadNumericToken(reader, false);
}

std::optional<Node> ReadExpr(Reader &reader)
{
    SkipTrivia(reader, true);
    if (reader.atEof())
        return std::nullopt;
    if (const auto *command = TermsCommand(reader))
        return ReadTermsCommand(reader, *command, '\0', false);
    return ReadTerm(reader);
}

Node Read(std::string_view source, std::string_view filename)
{
    Reader reader{.source = source, .filename = filename};
    return Read(reader);
}

Node Read(Reader &reader)
{
    owl::profile::Stage read_stage("read");
    if (reader.source.size() >= owl::no_offset)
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
        owl::profile::Stage scan_stage("read: declaration scan");
        auto discovery = parser;
        discovery.parts = nullptr;
        std::vector<ReaderCommand> syntax(discovery.readerCommands.begin(), discovery.readerCommands.end());
        declarations = ReadSequence(discovery, '\0', 0, &syntax);
        commands.assign(parser.postfixCommands.begin(), parser.postfixCommands.end());
        CollectPostfixCommands(declarations, commands);
        parser.postfixCommands = commands;
    }
    std::vector<ReaderCommand> syntax(parser.readerCommands.begin(), parser.readerCommands.end());
    Node program;
    {
        owl::profile::Stage parse_stage("read: parse");
        program = ReadSequence(parser, '\0', 0, &syntax);
    }
    reader.index = parser.index;
    program.offset = 0;
    return program;
}
