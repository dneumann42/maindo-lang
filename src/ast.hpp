#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct Type
{
    std::string name;
    std::vector<Type> subclass;
    bool operator==(const Type &) const = default;
};

inline const Type *self_parameter(const Type &type)
{
    if (type.name == "Self") return &type;
    if (type.name == "Type" && type.subclass.size() == 1 && type.subclass.front().name == "Self")
        return &type.subclass.front();
    return nullptr;
}

// Whether substituting Self would change the type. Substituting otherwise
// still builds a full copy of the type tree, which dispatch does per argument.
inline bool contains_self(const Type &type)
{
    if (type.name == "Self") return true;
    return std::any_of(type.subclass.begin(), type.subclass.end(), contains_self);
}

inline bool is_reference_type(std::string_view name)
{
    return name == "Ref" || name == "SharedRef" || name == "UniqueRef" || name == "WeakRef";
}

inline std::string_view reference_type_name(std::string_view op)
{
    if (op == "&") return "Ref";
    if (op == "&!") return "WeakRef";
    if (op == "&^") return "UniqueRef";
    if (op == "&+") return "SharedRef";
    return {};
}

inline std::string_view reference_type_operator(std::string_view name)
{
    if (name == "Ref") return "&";
    if (name == "WeakRef") return "&!";
    if (name == "UniqueRef") return "&^";
    if (name == "SharedRef") return "&+";
    return {};
}

inline std::string_view public_nominal_name(std::string_view name)
{
    return name.substr(0, name.find("#maindo-"));
}

inline std::string type_text(const Type &type)
{
    if (const auto op = reference_type_operator(type.name); !op.empty())
    {
        if (type.subclass.empty()) return "(" + std::string(op) + ")";
        if (type.subclass.size() == 1)
        {
            const auto element = type_text(type.subclass.front());
            return std::string(op) + (element.starts_with('&') ? "(" + element + ")" : element);
        }
    }
    if (type.subclass.empty()) return type.name;
    if (type.name == "Function")
    {
        std::string text = "(";
        for (std::size_t i = 0; i + 1 < type.subclass.size(); ++i)
            text += type_text(type.subclass[i]) + " ";
        return text + "-> " + type_text(type.subclass.back()) + ")";
    }
    std::string text = "(" + (type.name == "Intersection" ? "&" :
                              type.name == "Union" ? "|" : type.name == "Type" ? "type" : type.name);
    for (const auto &parameter : type.subclass)
        text += " " + type_text(parameter);
    return text + ")";
}

struct Node
{
    enum class Type
    {
        List,
        Number,
        Symbol,
        String,
        TypeLiteral,
        Char,
    };
    Node() = default;
    Node(Type type, std::string lexeme, std::vector<Node> children,
         std::uint32_t offset = UINT32_MAX)
        : type(type), offset(offset), lexeme(std::move(lexeme)), children(std::move(children)) {}

    Type type = Type::List;
    std::uint32_t offset = UINT32_MAX;
    std::string lexeme{};
    std::vector<Node> children;
    std::shared_ptr<const ::Type> annotation;
    bool operator==(const Node &other) const
    {
        return type == other.type && lexeme == other.lexeme && children == other.children &&
               (annotation == other.annotation ||
                (annotation && other.annotation && *annotation == *other.annotation));
    }
};

inline const Node &parameter_binding(const Node &node)
{
    if (node.type == Node::Type::List && node.lexeme == "=" && node.children.size() == 3)
        return node.children[1];
    return node;
}

inline std::optional<Type> type_from_node(const Node &node)
{
    if (node.type == Node::Type::TypeLiteral && node.annotation)
        return *node.annotation;
    return std::nullopt;
}

inline bool is_type_node(const Node &node)
{
    return node.type == Node::Type::TypeLiteral && bool(node.annotation);
}

// A field of a class declaration is a name, optionally followed by a type
// term or carrying an annotation: the node that names it, and its type.
inline std::pair<const Node *, std::optional<Type>> field_parts(const Node &field)
{
    if (field.type == Node::Type::List && field.lexeme.empty() && field.children.size() == 2 &&
        is_type_node(field.children[1]))
        return {&field.children[0], *field.children[1].annotation};
    const auto &binding = parameter_binding(field);
    return {&binding, binding.annotation ? std::optional<Type>(*binding.annotation) : std::nullopt};
}

inline bool is_command_declaration(std::string_view name)
{
    return name == "command" || name == "postfix-command";
}

// Return name for a qualified maindo.Core.name call, or an empty view.
// Commands use this spelling for primitives and core generics to avoid
// shadowing by call-site bindings. Parsed module names are type literals.
// Generated module names can also be symbols.
inline std::string_view core_member(const Node &call)
{
    const auto named = [](const Node &node, std::string_view name) {
        return (node.type == Node::Type::Symbol && node.lexeme == name) ||
               (node.type == Node::Type::TypeLiteral && node.annotation && node.annotation->name == name);
    };
    const auto dotted = [&](const Node &node) {
        return node.type == Node::Type::List && node.children.size() == 3 && named(node.children[0], ".");
    };
    if (call.type != Node::Type::List || call.children.empty()) return {};
    const auto &path = call.children.front();
    if (!dotted(path) || !dotted(path.children[1]) || !named(path.children[1].children[1], "maindo") ||
        !named(path.children[1].children[2], "Core") || path.children[2].type != Node::Type::Symbol)
        return {};
    return path.children[2].lexeme;
}

// A list literal [a b] reads as (maindo.Core.list a b), so no local
// definition named list replaces it.
inline Node list_form(std::vector<Node> items, std::uint32_t offset = UINT32_MAX)
{
    const auto atom = [&](std::string_view name) { return Node{Node::Type::Symbol, std::string(name), {}, offset}; };
    Node core{Node::Type::List, {}, {atom("."), atom("maindo"), atom("Core")}, offset};
    items.insert(items.begin(), Node{Node::Type::List, {}, {atom("."), std::move(core), atom("list")}, offset});
    return {Node::Type::List, {}, std::move(items), offset};
}

// Code may also spell a list form (list a b).
inline bool is_list_form(const Node &node)
{
    return core_member(node) == "list" ||
           (node.type == Node::Type::List && !node.children.empty() &&
            node.children.front().type == Node::Type::Symbol && node.children.front().lexeme == "list");
}
