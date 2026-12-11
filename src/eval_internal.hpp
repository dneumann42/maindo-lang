#pragma once

#include "jit/jit.hpp"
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
// Where the active program's REPL finds project modules: the directory of
// the program's entry module, or else the working directory.
std::filesystem::path repl_project_root();
std::string repl_module_argument(std::string_view name);
List inspect_repl_module(const std::filesystem::path &root, std::string_view name);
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
    // The overlay evaluates inside the entry module, which is already linked:
    // its definitions replace the module's own. module_update receives the
    // module's expanded program with those replacements.
    bool in_module = false;
    Node *module_update = nullptr;
};
std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay = nullptr, const SourceText *overlay_source = nullptr,
                       const Bindings *environment = nullptr,
                       SourceDeclarations *declarations = nullptr,
                       const NativeEmission *emission = nullptr);
Object eval_library(const SourceLibrary &library);
// Runs initialize so that a failure restores the program. Each module in
// reinitialize runs its top level again when initialize reaches it, and so
// does each dependent unless its top level is still running.
Object run_reload_transaction(const std::function<Object()> &initialize,
                              const std::vector<std::string> &reinitialize = {},
                              const std::vector<std::string> &dependents = {});
std::string_view reload_registration_owner();
void record_reload_removal(std::function<void()> remove);
bool reload_transaction_active();
std::recursive_mutex &method_mutation_mutex();

// What a program compiled on this thread restores. Restored code was checked
// by the program that wrote it, and is not checked again: its environment
// knows only the runtime types of the values the code reads. A module's
// restored names hold any value, as module values may change shape; an
// eval environment's keep the types eval gives them.
enum class Restoring : std::uint8_t { Nothing, Module, Environment };
extern thread_local Restoring restoring;
void record_reload_undo(std::function<void()> undo);

// Keeps a program state active while the compiler runs compiled commands.
// Nested scopes, and scopes inside a running program, reuse the active state.
// A scope belongs to its creating thread. Live native closures can be invoked
// from other threads and serialize execution against the originating program.
// A nested call into a busy second program fails instead of waiting on it.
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
// Shares compiled command code and initializes closures in the active program.
Object load_commands(const std::string &key, const std::function<std::string()> &ir);
// Keep requested evaluation IR in the project cache for compiler invocations.
void use_project_cache();
// Selects the project cache from the compiled source rather than the current
// directory. An empty path or "-" means the current directory.
void set_project_source(const std::filesystem::path &source);
Object run_program(void *(*entry)(void *), int argc, char **argv);
}

void *md_box(Object &&value);
Object md_take(void *value);
Object md_run_eval(void *(*entry)(void *), maindo::Bindings &bindings, std::shared_ptr<void> code,
                   bool releasable = false);
maindo::Bindings md_bindings(void *value);
// The active eval environment is a stack so nested evaluations keep their own.
void push_eval_environment(std::shared_ptr<Environment> scope);
void pop_eval_environment();
extern "C" void md_run(void *(*entry)(void *), int argc, char **argv);
