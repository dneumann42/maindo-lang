#pragma once

#include "../objects.hpp"

#include <filesystem>
#include <span>
#include <string_view>

namespace maindo
{
std::string compile_ir(const Node &program, bool enable_eval = true);
std::string compile_source(std::string_view source, std::string_view filename, bool enable_eval = true);
std::string compile_file(const std::filesystem::path &file, bool enable_eval = true);
int finish_build(std::string_view text, const std::filesystem::path &source,
                 const std::filesystem::path &ir_output, const std::filesystem::path &binary_output,
                 bool enable_eval, bool launch, bool keep_ir,
                 std::span<const std::string> arguments, const std::string &repl_port = {});

Object eval(const Node &expression);
Object eval(std::string_view source);
Object eval(const Object &value);
}
