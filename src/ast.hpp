#pragma once

#include <memory>
#include <string_view>
#include <vector>

struct Node
{
    enum class Type
    {
        List,
        Number,
        Symbol,
    };
    Type type;
    std::string_view lexeme;
    std::vector<Node> children;
};
