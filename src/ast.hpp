#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct Node
{
    enum class Type
    {
        List,
        Number,
        Symbol,
        String,
    };
    Node() = default;
    Node(Type type, std::string lexeme, std::vector<Node> children,
         std::uint32_t offset = UINT32_MAX)
        : type(type), offset(offset), lexeme(std::move(lexeme)), children(std::move(children)) {}

    Type type = Type::List;
    std::uint32_t offset = UINT32_MAX;
    std::string lexeme{};
    std::vector<Node> children;
    bool operator==(const Node &other) const
    {
        return type == other.type && lexeme == other.lexeme && children == other.children;
    }
};
