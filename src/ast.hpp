#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct Type
{
    std::string name;
    std::vector<Type> subclass;
    bool operator==(const Type &) const = default;
};

inline std::string type_text(const Type &type)
{
    if (type.subclass.empty()) return type.name;
    std::string text = type.name + ".[";
    for (const auto &parameter : type.subclass)
        text += (parameter.subclass.empty() ? parameter.name : type_text(parameter)) + " ";
    text.back() = ']';
    return text;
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
    if (node.type != Node::Type::List || !node.lexeme.empty() || node.children.size() != 3 ||
        node.children[0].type != Node::Type::Symbol || node.children[0].lexeme != "[]")
        return std::nullopt;
    const auto subject = type_from_node(node.children[1]);
    if (!subject || !subject->subclass.empty()) return std::nullopt;
    Type type{subject->name, {}};
    const auto &parameters = node.children[2];
    if (auto parameter = type_from_node(parameters))
        type.subclass.push_back(std::move(*parameter));
    else
    {
        if (parameters.type != Node::Type::List || parameters.children.empty())
            return std::nullopt;
        for (const auto &parameter : parameters.children)
        {
            auto item = type_from_node(parameter);
            if (!item) return std::nullopt;
            type.subclass.push_back(std::move(*item));
        }
    }
    return type;
}

inline bool is_type_node(const Node &node)
{
    return type_from_node(node).has_value();
}
