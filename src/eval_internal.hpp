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
void publish_repl_ir(std::shared_ptr<const std::string> ir);
std::string repl_module_argument(std::string_view name);
std::string ir_source_note(const SourceText *document, const Node &node);

using Bindings = std::vector<std::pair<std::string, void *>>;
// The static type of the value an eval binding's slot holds.
Type binding_type(void *slot, bool preserve_callable_signature = false);
std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings);
struct NativeEmission
{
    using ModuleKey = std::pair<std::string, std::string>;
    using Generations = std::map<ModuleKey, std::uint64_t>;
    struct Module
    {
        std::uint64_t generation;
        bool already_linked;
        std::shared_ptr<const Generations> dependencies{};
    };
    // Keys use the source library and canonical module name.
    std::map<ModuleKey, Module> modules;
    std::map<std::size_t, Module> historical;
    std::map<std::uint64_t, std::size_t> saved_contexts;
    std::uint64_t context = 0;
    std::map<ModuleKey, std::string> linked_builtins;
    std::map<ModuleKey, std::string> *emitted_builtins = nullptr;
    std::string entry_symbol;
    std::size_t saved_directive_bytes = 0;
    std::map<ModuleKey, Node> *expanded_modules = nullptr;
    std::map<std::string, std::uint64_t, std::less<>> *nominal_identities = nullptr;
};
std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay = nullptr, const SourceText *overlay_source = nullptr,
                       const Bindings *environment = nullptr,
                       SourceDeclarations *declarations = nullptr,
                       const NativeEmission *emission = nullptr);
Object eval_library(const SourceLibrary &library);
Object run_reload_transaction(const std::vector<std::string> &owners,
                              const std::function<Object()> &initialize);
std::string_view reload_registration_owner();
void record_reload_removal(std::function<void()> remove);
bool reload_transaction_active();
void record_reload_undo(std::function<void()> undo);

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
    std::uint64_t native_context = 0;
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
