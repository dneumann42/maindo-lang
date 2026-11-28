#pragma once

#include "objects.hpp"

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

inline std::string display(const Object &value);

inline std::string syntax_text(const Node &node)
{
    if (node.type == Node::Type::String)
    {
        std::string text = "\"";
        for (char ch : node.lexeme)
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
    if (node.type != Node::Type::List)
        return node.lexeme;
    std::string text = "(";
    for (const auto &child : node.children)
    {
        if (text.size() > 1)
            text += ' ';
        text += syntax_text(child);
    }
    return text + ')';
}

inline std::string display(const Object &value)
{
    if (auto *s = value.get_if<String>()) return s->text;
    if (auto *s = value.get_if<Symbol>()) return s->name;
    if (auto *b = value.get_if<Boolean>()) return b->truthy ? "true" : "false";
    if (auto *n = value.get_if<Number>())
    {
        std::ostringstream out;
        out << std::setprecision(std::numeric_limits<double>::max_digits10) << n->value;
        return out.str();
    }
    if (auto *node = value.get_if<Node>()) return syntax_text(*node);
    if (auto *list = value.get_if<List>())
    {
        std::string text = "[";
        for (std::size_t i = 0; i < list->items.size(); ++i)
        {
            if (i) text += ' ';
            text += display(list->items[i]);
        }
        return text + ']';
    }
    if (value.get_if<Nothing>()) return "nothing";
    if (value.get_if<Record>()) return "<record>";
    if (value.get_if<Callable>()) return "<function>";
    return "<object>";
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

inline Object invoke(const Object &callable, std::vector<Object> args)
{
    return (*as<Callable>(callable).value)(std::move(args));
}

inline Object builtin(std::string_view name, std::vector<Object> args)
{
    if (name == "list") return List{std::move(args)};
    if (name == "to-text") return String{display(args[0])};
    if (name == "join-text") return String{as<String>(args[0]).text + as<String>(args[1]).text};
    if (name == "write")
    {
        std::cout << as<String>(args[0]).text;
        std::cout.flush();
        return Nothing{};
    }
    if (name == "read-line")
    {
        std::string line;
        if (!std::getline(std::cin, line)) return Nothing{};
        return String{std::move(line)};
    }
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
    if (name == "fail") throw std::runtime_error(as<String>(args[0]).text);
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
        auto &list = as<List>(args[0]);
        List result = list;
        result.items.push_back(std::move(args[1]));
        return result;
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
        return {Node::Type::Number, display(*number), {}};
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
