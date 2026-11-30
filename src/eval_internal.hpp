#pragma once

#include "evaluator.hpp"
#include "libraries.hpp"

namespace maindo
{
struct Raised final : std::runtime_error
{
    Raised(Object value, const char *diagnostic);
    Object value;
    std::string details;
};

class EvalCache;
std::shared_ptr<EvalCache> &execution_eval_cache();

using Bindings = std::vector<std::pair<std::string, void *>>;
std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings);
std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay = nullptr, const SourceText *overlay_source = nullptr,
                       const Bindings *environment = nullptr);
Object eval_library(const SourceLibrary &library);
Object run_program(void *(*entry)(void *), int argc, char **argv);
}

void *md_box(Object &&value);
Object md_take(void *value);
Object md_run_eval(void *(*entry)(void *), maindo::Bindings &bindings, std::shared_ptr<void> code);
maindo::Bindings md_bindings(void *value);
// The active eval environment is a stack so nested evaluations keep their own.
void push_eval_environment(std::shared_ptr<Environment> scope);
void pop_eval_environment();
extern "C" void md_run(void *(*entry)(void *), int argc, char **argv);
