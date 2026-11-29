#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace maindo::utf8
{
constexpr bool is_scalar(char32_t value)
{
    return value <= 0x10ffff && (value < 0xd800 || value > 0xdfff);
}

struct Rune
{
    char32_t value;
    std::size_t size;
    bool valid;
};

// The caller supplies a nonempty view. Preserve progress on arbitrary byte
// strings by consuming one byte per decoding error.
inline Rune decode(std::string_view text)
{
    constexpr Rune invalid{0xfffd, 1, false};
    const auto lead = static_cast<unsigned char>(text.front());
    if (lead < 0x80) return {lead, 1, true};
    if (lead < 0xc2 || lead > 0xf4) return invalid;

    const std::size_t size = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (text.size() < size) return invalid;
    char32_t value = lead & (0x7f >> size);
    for (std::size_t i = 1; i < size; ++i)
    {
        const auto byte = static_cast<unsigned char>(text[i]);
        if ((byte & 0xc0) != 0x80) return invalid;
        value = (value << 6) | (byte & 0x3f);
    }
    if ((size == 3 && value < 0x800) || (size == 4 && value < 0x10000) || !is_scalar(value))
        return invalid;
    return {value, size, true};
}

// The caller supplies an offset within the view, including its end.
inline bool is_boundary(std::string_view text, std::size_t offset)
{
    if (offset == text.size() || (static_cast<unsigned char>(text[offset]) & 0xc0) != 0x80)
        return true;
    for (std::size_t distance = 1; distance <= 3 && distance <= offset; ++distance)
        if (decode(text.substr(offset - distance)).size > distance) return false;
    return true;
}

inline std::size_t length(std::string_view text)
{
    std::size_t count = 0;
    while (!text.empty())
    {
        text.remove_prefix(decode(text).size);
        ++count;
    }
    return count;
}

// value must be a Unicode scalar.
inline std::string encode(char32_t value)
{
    if (value < 0x80) return std::string(1, static_cast<char>(value));

    const int size = value < 0x800 ? 2 : value < 0x10000 ? 3 : 4;
    std::string text(size, '\0');
    for (int i = size - 1; i > 0; --i)
    {
        text[i] = static_cast<char>(0x80 | (value & 0x3f));
        value >>= 6;
    }
    text[0] = static_cast<char>((size == 2 ? 0xc0 : size == 3 ? 0xe0 : 0xf0) | value);
    return text;
}
}
