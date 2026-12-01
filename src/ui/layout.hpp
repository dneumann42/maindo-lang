#pragma once

#include "../objects.hpp"

#include <array>

namespace maindo
{
inline constexpr std::array<std::string_view, 6> layout_operators{"+", "-", "*", "/", "<=", ">="};
Object native_layout(const Object &root, const Object &viewport, const List &bindings);
bool native_mounted_has_key(const Object &root, const Object &key);
}
