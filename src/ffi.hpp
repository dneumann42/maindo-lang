#pragma once

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace maindo { int ffi_errno() noexcept; }

namespace maindo::ffi
{
// Kept at the start of emitted IR so --link-ir uses the same dependencies.
inline constexpr std::string_view native_library_prefix = "; maindo native-library: ";
inline bool valid_library_name(std::string_view name)
{
    constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    return !name.empty() && letters.find(name.front()) != std::string_view::npos &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+.-") ==
            std::string_view::npos;
}

// The C types a foreign signature can name.
enum class Kind
{
    Void,       // no value
    Int32,      // int32_t or C int
    UInt32,     // uint32_t or C unsigned int
    Int64,      // int64_t or C long
    UInt64,     // uint64_t or C size_t
    Pointer,    // void*
    Text,       // const char*, from a Maindo String
    Bytes,      // a const void* and its size_t length, from one Maindo String
    Bool,       // C bool, returned as 0 or 1
    Float,      // float
    Real,       // double
    Borrowed,   // char*, copied into a String; the caller keeps ownership
    Owned,      // malloc'd char*, copied into a String and then freed
};

struct Signature
{
    std::vector<Kind> arguments;
    Kind result = Kind::Void;
};

// The kind of an argument word. int and size names have C spellings too, so
// a signature can read like the function it describes.
inline std::optional<Kind> argument_kind(std::string_view word)
{
    while (!word.empty() && word.front() == ' ') word.remove_prefix(1);
    while (!word.empty() && word.back() == ' ') word.remove_suffix(1);
    if (word == "int" || word == "i32") return Kind::Int32;
    if (word == "uint" || word == "u32" || word == "mode" || word == "flag") return Kind::UInt32;
    if (word == "long" || word == "i64" || word == "off" || word == "ssize" || word == "time")
        return Kind::Int64;
    if (word == "size" || word == "u64" || word == "ulong") return Kind::UInt64;
    if (word == "ptr" || word == "pointer") return Kind::Pointer;
    if (word == "cstr" || word == "string") return Kind::Text;
    if (word == "bytes") return Kind::Bytes;
    if (word == "float") return Kind::Float;
    if (word == "double") return Kind::Real;
    return {};
}

// The kind of a result word.
inline std::optional<Kind> result_kind(std::string_view word)
{
    while (!word.empty() && word.front() == ' ') word.remove_prefix(1);
    while (!word.empty() && word.back() == ' ') word.remove_suffix(1);
    if (word == "void" || word == "none") return Kind::Void;
    if (word == "cstr" || word == "text") return Kind::Borrowed;
    if (word == "owned" || word == "owned-string") return Kind::Owned;
    if (word == "bool") return Kind::Bool;
    const auto numeric = argument_kind(word);
    // The borrowed cstr result is handled above.
    if (!numeric || *numeric == Kind::Text || *numeric == Kind::Bytes) return {};
    return numeric;
}

// "cstr,int->int" or "->long". The lowering resolves a symbol at run
// time, so every signature arrives here as a literal string.
inline std::optional<Signature> parse(std::string_view spec)
{
    const auto arrow = spec.find("->");
    if (arrow == std::string_view::npos) return {};
    Signature result;
    auto head = spec.substr(0, arrow);
    while (!head.empty() && head.back() == ' ') head.remove_suffix(1);
    if (!head.empty() && head.back() == ',') return {};
    std::size_t at = 0;
    while (at < head.size())
    {
        const auto comma = head.find(',', at);
        const auto word = head.substr(at, comma == std::string_view::npos ? std::string_view::npos
                                                                         : comma - at);
        const auto kind = argument_kind(word);
        if (!kind) return {};
        result.arguments.push_back(*kind);
        if (comma == std::string_view::npos) break;
        at = comma + 1;
    }
    const auto kind = result_kind(spec.substr(arrow + 2));
    if (!kind) return {};
    result.result = *kind;
    return result;
}

inline bool accepts_text(Kind kind)
{
    return kind == Kind::Text || kind == Kind::Bytes;
}
}
