#pragma once

#include <optional>
#include <span>
#include <string_view>

namespace maindo
{
struct Primitive
{
    std::string_view name;
    int arity;
};

// A negative arity identifies a variadic primitive.
std::span<const Primitive> primitives();
std::optional<int> primitive_arity(std::string_view name);
}
