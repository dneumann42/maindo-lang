#pragma once

#include "evaluator.hpp"
#include "libraries.hpp"

#include <functional>
#include <memory>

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
// The static type of the value an eval binding's slot holds.
Type binding_type(void *slot);
std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings);
std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay = nullptr, const SourceText *overlay_source = nullptr,
                       const Bindings *environment = nullptr,
                       SourceDeclarations *declarations = nullptr);
Object eval_library(const SourceLibrary &library);

// Keeps a program state active while the compiler runs compiled commands.
// Nested scopes, and scopes inside a running program, reuse the active state.
class ProgramScope
{
public:
    ProgramScope();
    ~ProgramScope();
    ProgramScope(const ProgramScope &) = delete;
    ProgramScope &operator=(const ProgramScope &) = delete;

private:
    struct State;
    std::unique_ptr<State> state;
};

// Loads the compiled commands for `key`, compiling `ir()` with Clang only
// when no cached library exists. Returns the value the library's entry builds.
// A key is `what.version`: building one removes the cached libraries of
// other versions of the same `what`.
struct EvalTypeScope
{
    SourceDeclarations functions;
    std::map<std::string, Type, std::less<>> globals;
};
void save_eval_type_scope(std::uint64_t id, std::shared_ptr<const EvalTypeScope> scope);
std::shared_ptr<const EvalTypeScope> saved_eval_type_scope(std::uint64_t id);
void save_eval_command(std::uint64_t id, Object command);
Object saved_eval_command(std::uint64_t id);
Object load_commands(const std::string &key, const std::function<std::string()> &ir);
// What decides a built library besides its IR: which Clang builds it and how.
// Computed once per process.
const std::string &shared_library_identity();
// Build eval and command libraries in the project cache rather than the
// user's cache. The compiler does; a standalone program does not.
void use_project_cache();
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
