#include "runtime.hpp"
#include "diagnostics.hpp"

#include <bit>

namespace maindo
{
namespace
{
void render_location(Node &node, std::string &text)
{
    if (text.size() >= no_offset) throw std::runtime_error("source exceeds the 32-bit location range");
    node.offset = static_cast<std::uint32_t>(text.size());
    if (node.type == Node::Type::Char)
        text += "(char " + string_literal(node.lexeme) + ')';
    else if (node.type == Node::Type::String)
        text += string_literal(node.lexeme);
    else if (node.type == Node::Type::List)
    {
        text += '(';
        for (auto &child : node.children)
        {
            if (&child != &node.children.front()) text += ' ';
            render_location(child, text);
        }
        text += ')';
    }
    else text += node.lexeme;
    if (node.annotation)
    {
        if (node.type != Node::Type::TypeLiteral) text += ' ';
        text += type_text(*node.annotation);
    }

}

void write_type(std::ostream &out, const Type &type)
{
    out << std::quoted(type.name) << ' ' << type.subclass.size() << ' ';
    for (const auto &parameter : type.subclass) write_type(out, parameter);
}

Type read_type(std::istream &in)
{
    Type type;
    std::size_t size;
    if (!(in >> std::quoted(type.name) >> size))
        throw std::runtime_error("invalid serialized type");
    while (size--) type.subclass.push_back(read_type(in));
    return type;
}

void write_node(std::ostream &out, const Node &node)
{
    out << (static_cast<int>(node.type) + (node.annotation ? 8 : 0)) << ' ' << std::quoted(node.lexeme)
        << ' ' << node.children.size() << ' ' << node.offset << ' ';
    if (node.annotation) write_type(out, *node.annotation);
    for (const Node &child : node.children)
        write_node(out, child);
}

Node read_node(std::istream &in)
{
    int kind;
    std::string text;
    std::size_t size;
    std::uint32_t offset;
    constexpr int char_kind = static_cast<int>(Node::Type::Char);
    if (!(in >> kind >> std::quoted(text) >> size >> offset) || kind < 0 ||
        (kind > 3 && kind != char_kind && (kind < 8 || kind > 8 + char_kind)))
        throw std::runtime_error("invalid serialized syntax");
    Node node{static_cast<Node::Type>(kind % 8), std::move(text), {}, offset};
    if (kind >= 8) node.annotation = std::make_shared<const Type>(read_type(in));
    while (size--)
        node.children.push_back(read_node(in));
    return node;
}
}

SourceText generated_source(Node &program)
{
    SourceText source{"<generated>", {}};
    auto &parts = program.children;
    if (program.type == Node::Type::List && !parts.empty() &&
        parts.front().type == Node::Type::Symbol && parts.front().lexeme == "do")
    {
        // The do head has no text, as when the reader makes it.
        program.offset = 0;
        parts.front().offset = no_offset;
        for (std::size_t i = 1; i < parts.size(); ++i)
        {
            render_location(parts[i], source.text);
            source.text += '\n';
        }
    }
    else render_location(program, source.text);
    return source;
}

void encode(std::ostream &out, const Object &value)
{
    if (value.diagnostics)
        out << "e " << std::quoted(value.diagnostics->message) << ' '
            << std::quoted(value.diagnostics->trace) << ' ';
    if (value.get_if<Nothing>()) out << "n ";
    else if (auto *b = value.get_if<Boolean>()) out << "b " << int(b->truthy) << ' ';
    else if (auto *n = value.get_if<Int>()) out << "i " << n->value << ' ';
    else if (auto *n = value.get_if<Real>()) out << "d " << std::bit_cast<std::uint64_t>(n->value) << ' ';
    else if (auto *c = value.get_if<Char>()) out << "c " << static_cast<std::uint32_t>(c->value) << ' ';
    else if (auto *s = value.get_if<String>()) out << "s " << std::quoted(s->text) << ' ';
    else if (auto *s = value.get_if<Symbol>()) out << "y " << std::quoted(s->name) << ' ';
    else if (auto *node = value.get_if<Node>())
    {
        if (auto source = value.syntax_source())
            out << "Q " << std::quoted(source->name) << ' ' << std::quoted(source->text) << ' ';
        else out << "q ";
        write_node(out, *node);
    }
    else if (auto *type = value.get_if<Type>()) { out << "t "; write_type(out, *type); }
    else if (auto *list = value.get_if<List>())
    {
        out << "l " << list->items.size() << ' ';
        for (const auto &item : list->items) encode(out, item);
    }
    else if (auto *apply = value.get_if<Apply>())
    {
        out << "a " << std::quoted(apply->ident) << ' ' << apply->arguments.size() << ' ';
        for (const auto &arg : apply->arguments) encode(out, arg);
    }
    else if (auto *record = value.get_if<Record>())
    {
        out << (record->namespace_record ? 'm' : 'r') << ' ' << record->values.size() << ' ';
        for (const auto &[key, entry] : record->values)
        {
            encode(out, key);
            encode(out, entry);
        }
    }
    else throw std::runtime_error("value cannot cross the eval boundary");
}

Object decode(std::istream &in)
{
    char tag;
    std::string text;
    std::size_t size;
    switch (in >> tag ? tag : '\0')
    {
        case 'n': return Nothing{};
        case 'b': if (in >> size && size <= 1) return Boolean{size != 0}; break;
        case 'i':
        {
            std::int64_t value;
            if (in >> value) return Int{value};
            break;
        }
        case 'd':
        {
            std::uint64_t bits;
            if (in >> bits) return Real{std::bit_cast<double>(bits)};
            break;
        }
        case 'c':
        {
            if (in >> size && size <= 0x10ffff)
            {
                const auto value = static_cast<char32_t>(size);
                if (utf8::is_scalar(value)) return Char{value};
            }
            break;
        }
        case 's': if (in >> std::quoted(text)) return String{std::move(text)}; break;
        case 'y': if (in >> std::quoted(text)) return Symbol{std::move(text)}; break;
        case 't': return read_type(in);
        case 'q': return read_node(in);
        case 'Q':
        {
            auto source = std::make_shared<SourceText>();
            if (!(in >> std::quoted(source->name) >> std::quoted(source->text))) break;
            return Object(read_node(in), std::move(source));
        }
        case 'e':
        {
            auto error = std::make_shared<ErrorDetails>();
            if (!(in >> std::quoted(error->message) >> std::quoted(error->trace))) break;
            auto value = decode(in);
            value.diagnostics = std::move(error);
            return value;
        }
        case 'l':
        case 'a':
        {
            if (tag == 'a' && !(in >> std::quoted(text))) break;
            if (!(in >> size)) break;
            std::vector<Object> items;
            while (size--) items.push_back(decode(in));
            if (tag == 'a') return Apply{std::move(text), std::move(items)};
            return List{std::move(items)};
        }
        case 'r':
        case 'm':
        {
            if (!(in >> size)) break;
            Record record;
            record.namespace_record = tag == 'm';
            while (size--)
            {
                auto key = decode(in);
                record.values.insert_or_assign(std::move(key), decode(in));
            }
            return record;
        }
    }
    throw std::runtime_error("invalid serialized value");
}
}
