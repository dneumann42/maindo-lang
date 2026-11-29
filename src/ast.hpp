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

inline bool is_command_declaration(std::string_view name)
{
    return name == "command" || name == "postfix-command";
}
