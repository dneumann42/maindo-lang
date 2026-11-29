#pragma once

#include <cstdint>
#include <memory>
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
    std::string text = "<" + type.name;
    for (const auto &parameter : type.subclass)
        text += " " + (parameter.subclass.empty() ? parameter.name : type_text(parameter));
    return text + ">";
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
