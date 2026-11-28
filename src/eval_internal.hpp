#pragma once

#include "evaluator.hpp"

#include <iosfwd>

namespace maindo
{
using Bindings = std::vector<std::pair<std::string, void *>>;
std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings);
}

void *md_box(Object &&value);
Object md_take(void *value);
maindo::Bindings md_bindings(void *value);
extern "C" void md_run(void *(*entry)(void *), std::ostream *output, void *bindings);
