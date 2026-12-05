#pragma once

#include <span>
#include <string_view>

namespace maindo
{
struct BuiltinSource
{
    std::string_view library;
    std::string_view filename;
    std::string_view text;
};

const BuiltinSource &builtin_base_source();
std::span<const BuiltinSource> builtin_module_sources();
}
