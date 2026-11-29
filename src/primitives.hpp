#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

struct Object;

namespace maindo
{
struct Primitive
{
    std::string_view name;
    int arity;
    std::uint32_t opcode;
};

// A negative arity identifies a variadic primitive.
std::span<const Primitive> primitives();
const Primitive *find_primitive(std::string_view name);
Object execute_primitive(std::uint32_t id, std::span<Object *const> args);
std::optional<int> primitive_arity(std::string_view name);
}
