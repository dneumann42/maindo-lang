#pragma once

#include "objects.hpp"
#include "reader.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string_view>

namespace maindo
{
template<class T>
const T &as(const Object &value)
{
    if (const auto *entry = value.get_if<T>())
        return *entry;
    throw std::runtime_error("unexpected object type");
}

inline bool truth(const Object &value)
{
    const auto *flag = value.get_if<Boolean>();
    return flag ? flag->truthy : !value.get_if<Nothing>();
}

inline std::string string_literal(std::string_view value)
{
    std::string text = "\"";
    for (char ch : value)
    {
        switch (ch)
        {
            case '\n': text += "\\n"; break;
            case '\r': text += "\\r"; break;
            case '\t': text += "\\t"; break;
            case '"': text += "\\\""; break;
            case '\\': text += "\\\\"; break;
            default: text += ch;
        }
    }
    return text + '"';
}

inline std::string syntax_text(const Node &node, bool source = false)
{
    if (node.type == Node::Type::String)
        return string_literal(node.lexeme);
    if (node.type != Node::Type::List)
        return node.lexeme;
    const auto &parts = node.children;
    if (source && !parts.empty() && parts.front().type == Node::Type::Symbol)
    {
        const auto &op = parts.front().lexeme;
        if (op == "list" || op == "do")
        {
            std::string text = op == "list" ? "[" : "{";
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                if (i > 1) text += ", ";
                text += syntax_text(parts[i], true);
            }
            return text + (op == "list" ? ']' : '}');
        }
    }
    if (source && parts.size() == 3 && parts[0].type == Node::Type::Symbol)
    {
        const auto &op = parts[0].lexeme;
        if (op == "[]")
            return syntax_text(parts[1], true) + ".[" + syntax_text(parts[2], true) + ']';
        if (op == ".")
            return syntax_text(parts[1], true) + "." + syntax_text(parts[2], true);
        if (op == "::" || op == ":=" || (op == "=" && node.lexeme == "="))
            return "(" + syntax_text(parts[1], true) + " " + op + " " +
                   syntax_text(parts[2], true) + ')';
    }
    std::string text = "(";
    for (const auto &child : parts)
    {
        if (text.size() > 1)
            text += ' ';
        text += syntax_text(child, source);
    }
    return text + ')';
}

inline bool reads_as(std::string_view text, const Node &node)
{
    Reader reader{.source = text};
    try
    {
        return ReadExpr(reader) == node && reader.atEof();
    }
    catch (const std::runtime_error &)
    {
        return false;
    }
}

inline std::string number_literal(double value)
{
    if (std::isnan(value)) return "(/ 0 0)";
    if (std::isinf(value)) return value < 0 ? "(/ -1 0)" : "(/ 1 0)";
    // Fixed notation is accepted by the reader, including for subnormal values.
    std::array<char, 512> buffer;
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                      value, std::chars_format::fixed);
    if (result.ec != std::errc{})
        throw std::runtime_error("cannot print number as Maindo source");
    return {buffer.data(), result.ptr};
}

inline std::string display(const Object &value);

inline std::string pair_text(const Object &key, const Object &value)
{
    if (const auto *symbol = key.get_if<Symbol>();
        symbol && reads_as(symbol->name, Node{Node::Type::Symbol, symbol->name, {}}))
        return "(" + symbol->name + " :: " + display(value) + ')';
    return "(" + display(key) + " :: " + display(value) + ')';
}

inline std::string display(const Object &value)
{
    if (auto *s = value.get_if<String>()) return string_literal(s->text);
    if (auto *s = value.get_if<Symbol>()) return "(symbol " + string_literal(s->name) + ')';
    if (auto *b = value.get_if<Boolean>()) return b->truthy ? "true" : "false";
    if (auto *n = value.get_if<Number>()) return number_literal(n->value);
    if (auto *node = value.get_if<Node>())
    {
        auto text = syntax_text(*node, true);
        if (reads_as(text, *node))
            return "'" + text;
    }
    if (auto *list = value.get_if<List>())
    {
        std::string text = "[";
        for (const auto &item : list->items)
        {
            if (text.size() > 1) text += ' ';
            text += display(item);
        }
        return text + ']';
    }
    if (auto *record = value.get_if<Record>(); record && !record->namespace_record)
    {
        std::vector<std::string> fields;
        for (const auto &[key, entry] : record->values)
            fields.push_back(pair_text(key, entry));
        std::ranges::sort(fields);
        std::string text = "(record [";
        for (const auto &field : fields)
        {
            if (text.back() != '[') text += ' ';
            text += field;
        }
        return text + "])";
    }
    if (auto *pair = value.get_if<Apply>(); pair && pair->ident == "::" && pair->arguments.size() == 2)
        return pair_text(pair->arguments[0], pair->arguments[1]);
    if (value.get_if<Nothing>()) return "nothing";
    throw std::runtime_error("value cannot be printed as Maindo source");
}

inline Object &referent(const Object &ref)
{
    if (const auto *shared = ref.get_if<SharedRef>(); shared && shared->value)
        return *shared->value;
    if (const auto *unique = ref.get_if<UniqueRef>(); unique && unique->value)
        return *unique->value;
    throw std::runtime_error("expected a live owning reference");
}

inline Object move_from(Object &value)
{
    Object result = std::move(value);
    value = Nothing{};
    return result;
}

// Positional arguments occupy the leading parameter slots. Named arguments
// can fill any other slot, regardless of their order at the call site.
inline std::vector<std::optional<std::size_t>>
bind_arguments(const std::vector<std::string_view> &parameters,
               const std::vector<std::string_view> &labels)
{
    std::vector<std::optional<std::size_t>> bound(parameters.size());
    std::size_t positional = 0;
    for (std::size_t i = 0; i < labels.size(); ++i)
    {
        std::size_t index;
        if (labels[i].empty())
        {
            index = positional++;
            if (index >= bound.size()) throw std::runtime_error("wrong function argument count");
        }
        else
        {
            const auto parameter = std::ranges::find(parameters, labels[i]);
            if (parameter == parameters.end())
                throw std::runtime_error("unknown named argument: " + std::string(labels[i]));
            index = parameter - parameters.begin();
        }
        if (bound[index])
            throw std::runtime_error("duplicate argument: " + std::string(parameters[index]));
        bound[index] = i;
    }
    return bound;
}

inline Object invoke(const Object &callable, std::vector<Object> args)
{
    return (*as<Callable>(callable).value)(std::move(args));
}

Object read_input_line(const std::string &prompt);
[[noreturn]] void raise_value(Object value, const char *diagnostic = nullptr);
Object file_stream_operations(const std::string &path, std::string_view mode);
Object string_stream_operations(const std::string &text);

inline Object builtin(std::string_view name, std::vector<Object> args)
{
    if (name == "file-stream-operations")
        return file_stream_operations(as<String>(args[0]).text, as<String>(args[1]).text);
    if (name == "string-stream-operations")
        return string_stream_operations(as<String>(args[0]).text);
    if (name == "list") return List{std::move(args)};
    if (name == "to-source") return String{display(args[0])};
    if (name == "to-text")
    {
        if (const auto *text = args[0].get_if<String>()) return *text;
        return String{display(args[0])};
    }
    if (name == "symbol") return Symbol{as<String>(args[0]).text};
    if (name == "join-text") return String{as<String>(args[0]).text + as<String>(args[1]).text};
    if (name == "write")
    {
        std::cout << as<String>(args[0]).text;
        std::cout.flush();
        return Nothing{};
    }
    if (name == "read-input-line")
        return read_input_line(as<String>(args[0]).text);
    if (name == "number")
    {
        const auto &text = as<String>(args[0]).text;
        std::size_t end = 0;
        try
        {
            auto number = std::stod(text, &end);
            if (end == text.size() && std::isfinite(number)) return Number{number};
        }
        catch (const std::logic_error &)
        {
        }
        return Nothing{};
    }
    if (name == "fail") raise_value(as<String>(args[0]));
    if (name == "raise-value") raise_value(std::move(args[0]));
    if (name == "byte")
    {
        const double number = as<Number>(args[0]).value;
        if (!(number >= 0 && number <= 255 && number == std::floor(number)))
            throw std::runtime_error("byte expects an integer from 0 to 255");
        return String{std::string(1, static_cast<char>(static_cast<unsigned char>(number)))};
    }
    if (name == "=") return Boolean{args[0] == args[1]};
    if (name == "shared") return SharedRef{std::make_shared<Object>(std::move(args[0]))};
    if (name == "unique") return UniqueRef{std::make_unique<Object>(std::move(args[0]))};
    if (name == "weak")
    {
        if (args[0].get_if<Nothing>()) return WeakRef{};
        return WeakRef{as<SharedRef>(args[0]).value};
    }
    if (name == "lock")
    {
        if (args[0].get_if<Nothing>()) return Nothing{};
        auto owner = as<WeakRef>(args[0]).value.lock();
        if (!owner) return Nothing{};
        return SharedRef{std::move(owner)};
    }
    if (name == "length")
    {
        if (auto *list = args[0].get_if<List>()) return Number{double(list->items.size())};
        if (auto *node = args[0].get_if<Node>()) return Number{double(node->children.size())};
        return Number{double(as<String>(args[0]).text.size())};
    }
    if (name == "append")
    {
        auto *list = args[0].get_if<List>();
        if (!list) throw std::runtime_error("unexpected object type");
        list->items.push_back(std::move(args[1]));
        return std::move(*list);
    }
    if (name == "record")
    {
        Record record;
        const auto &items = as<List>(args[0]).items;
        for (std::size_t i = 0; i < items.size(); ++i)
        {
            if (const auto *pair = items[i].get_if<Apply>(); pair && pair->ident == "::")
                record.values.insert_or_assign(pair->arguments[0], pair->arguments[1]);
            else
                record.values.insert_or_assign(Number{double(i)}, items[i]);
        }
        return record;
    }
    if (name == "::") return Apply{"::", std::move(args)};
    if (name == "[]")
    {
        if (const auto *record = args[0].get_if<Record>())
            return record->values.at(args[1]);
        auto index = as<Number>(args[1]).value;
        if (!std::isfinite(index) || index < 0 || index != std::floor(index) ||
            index >= std::ldexp(1.0, std::numeric_limits<std::size_t>::digits))
            throw std::runtime_error("invalid index");
        if (const auto *node = args[0].get_if<Node>())
            return node->children.at(static_cast<std::size_t>(index));
        if (const auto *tuple = args[0].get_if<Apply>(); tuple && tuple->ident == "::")
            return tuple->arguments.at(static_cast<std::size_t>(index));
        return as<List>(args[0]).items.at(static_cast<std::size_t>(index));
    }
    const auto lhs = as<Number>(args[0]).value;
    const auto rhs = as<Number>(args[1]).value;
    if (name == "+") return Number{lhs + rhs};
    if (name == "-") return Number{lhs - rhs};
    if (name == "*") return Number{lhs * rhs};
    if (name == "/") return Number{lhs / rhs};
    if (name == "<") return Boolean{lhs < rhs};
    throw std::runtime_error("unknown primitive");
}

inline Node syntax_node(const Object &value)
{
    if (auto *node = value.get_if<Node>()) return *node;
    if (auto *symbol = value.get_if<Symbol>()) return {Node::Type::Symbol, symbol->name, {}};
    if (auto *text = value.get_if<String>()) return {Node::Type::String, text->text, {}};
    if (auto *number = value.get_if<Number>())
    {
        if (!std::isfinite(number->value))
            throw std::runtime_error("non-finite number cannot be used as syntax");
        return {Node::Type::Number, number_literal(number->value), {}};
    }
    if (auto *list = value.get_if<List>())
    {
        Node node{Node::Type::List, {}, {}};
        for (const auto &item : list->items) node.children.push_back(syntax_node(item));
        return node;
    }
    if (value.get_if<Boolean>() || value.get_if<Nothing>())
        return {Node::Type::Symbol, display(value), {}};
    throw std::runtime_error("value cannot be used as syntax");
}

void encode(std::ostream &out, const Object &value);
Object decode(std::istream &in);
}
