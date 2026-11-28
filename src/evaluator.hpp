#pragma once

#include "objects.hpp"

#include <filesystem>
#include <string_view>

namespace maindo
{
std::string compile_ir(const Node &program, bool enable_eval = true);
std::string compile_file(const std::filesystem::path &file, bool enable_eval = true);
void build(const std::filesystem::path &ir, const std::filesystem::path &output,
           bool enable_eval = true);

void build_ir(std::string_view text, const std::filesystem::path &output,
              bool enable_eval, const std::filesystem::path &source);
int run_ir(std::string_view text, bool enable_eval, const std::filesystem::path &ir = {},
           const std::filesystem::path &source = {});
int run(const std::filesystem::path &binary);

Object eval(const Node &expression);
Object eval(std::string_view source);
Object eval(const Object &value);
}
