#pragma once

#include <string>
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
    Type type;
    std::string lexeme{};
    std::vector<Node> children;
    bool operator==(const Node &) const = default;
};
