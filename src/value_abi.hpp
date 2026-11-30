#pragma once

#include <cstdint>

namespace maindo::value_abi
{
inline constexpr unsigned tag_bits = 2;
inline constexpr std::uintptr_t tag_mask = (1 << tag_bits) - 1;
inline constexpr std::uintptr_t integer_tag = 1;
inline constexpr auto integer_limit = std::int64_t{1} << (sizeof(std::uintptr_t) * 8 - 1 - tag_bits);
inline constexpr std::uintptr_t small_tag = 2;
inline constexpr std::uintptr_t arguments_tag = 3;
inline constexpr std::uintptr_t small(std::uintptr_t payload)
{
    return (payload << tag_bits) | small_tag;
}
}
