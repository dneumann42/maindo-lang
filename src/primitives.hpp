#pragma once

#include <cstdint>
#include <functional>
#include <iosfwd>
#include <optional>
#include <span>
#include <string_view>

struct Object;

namespace maindo
{
void with_captured_output(std::ostream &stream, const std::function<void()> &action);
// Writes text where the program's output currently goes, as write does.
void write_output(std::string_view text);

struct Primitive
{
    std::string_view name;
    int arity;
    std::uint32_t opcode;
    std::string_view type;  // its signature, or empty when the type checker types it
};

// A negative arity identifies a variadic primitive.
std::span<const Primitive> primitives();
const Primitive *find_primitive(std::string_view name);
Object execute_primitive(std::uint32_t id, std::span<Object *const> args);
std::optional<int> primitive_arity(std::string_view name);
// Sets the number the next fresh name takes on this thread and returns the
// previous one. Each compilation starts at zero, so its output is the same
// every time; nested compilations restore the outer count when they finish.
std::uint64_t exchange_fresh_names(std::uint64_t next);
}
