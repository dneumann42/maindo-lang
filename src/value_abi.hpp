#pragma once

#include <bit>
#include <cstdint>
#include <string_view>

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
inline constexpr std::uintptr_t real_zero = 0x110003;
inline constexpr std::uintptr_t real_first = real_zero + 4;
inline constexpr std::uint64_t real_sign = std::uint64_t{1} << 63;
inline constexpr std::uint64_t real_fraction = (std::uint64_t{1} << 52) - 1;
inline constexpr std::uint64_t real_infinity = std::uint64_t{2047} << 52;
inline constexpr std::uint64_t first_exponent = 768;
inline constexpr std::uint64_t text_base = (std::uint64_t{1} << 62) - (std::uint64_t{1} << 52);
inline constexpr unsigned text_size_shift = 48;
inline constexpr unsigned text_symbol_shift = 51;

inline constexpr std::uintptr_t integer(std::int64_t value)
{
    if (value < -integer_limit || value >= integer_limit) return 0;
    return (static_cast<std::uintptr_t>(value) << tag_bits) | integer_tag;
}

inline constexpr std::uintptr_t real(double value)
{
    if constexpr (sizeof(std::uintptr_t) == sizeof(double))
    {
        const auto word = std::bit_cast<std::uint64_t>(value);
        const auto magnitude = word & ~real_sign;
        const auto sign = word >> 63;
        if (!magnitude || magnitude == real_infinity)
            return small(real_zero + (magnitude ? 2 : 0) + sign);
        const auto exponent = magnitude >> 52;
        // Keep all 52 fraction bits. The tag can encode 510 exponents,
        // including the full range of ordinary layout coordinates.
        if (exponent >= first_exponent && exponent < first_exponent + 510)
        {
            const auto payload = (sign << 61) | ((exponent - first_exponent) << 52) |
                                 (word & real_fraction);
            return small(payload + real_first);
        }
    }
    return 0;
}

inline constexpr std::uintptr_t text(std::string_view value, bool symbol)
{
    if constexpr (sizeof(std::uintptr_t) >= 8)
    {
        if (value.size() > 6) return 0;
        const auto category = static_cast<std::uint64_t>(symbol) << text_symbol_shift;
        auto payload = text_base | category | (value.size() << text_size_shift);
        for (std::size_t i = 0; i < value.size(); ++i)
            payload |= std::uint64_t{static_cast<unsigned char>(value[i])} << (i * 8);
        return small(payload);
    }
    return 0;
}

inline constexpr double unbox_real(std::uint64_t payload)
{
    if (payload < real_first)
    {
        const auto special = payload - real_zero;
        return std::bit_cast<double>(((special & 1) << 63) | (special & 2 ? real_infinity : 0));
    }
    payload -= real_first;
    const auto word = ((payload >> 61) << 63) |
                      ((((payload >> 52) & 511) + first_exponent) << 52) |
                      (payload & real_fraction);
    return std::bit_cast<double>(word);
}
}
