#pragma once

#include "boxes.hpp"
#include "http_repl.hpp"
#include "../ui/layout.hpp"
#include "../native_int.hpp"

#include <set>
#include <shared_mutex>
#include <unordered_set>

namespace maindo::runtime_detail
{
struct ConstantKey
{
    const char *data;
    std::uint64_t size;
    bool operator==(const ConstantKey &) const = default;
};
struct ConstantHash
{
    std::size_t operator()(ConstantKey key) const
    {
        return std::hash<const char *>{}(key.data) ^ key.size;
    }
};
struct NameHash
{
    using is_transparent = void;
    std::size_t operator()(std::string_view name) const { return std::hash<std::string_view>{}(name); }
};

// A module function's current definition. Calls and function values go
// through the cell, so redefining the function updates every caller.
struct FunctionCell
{
    NativeProcedure procedure = nullptr;
};

// Closures hold a weak reference so they can reinstall their program's
// state when called outside it, without keeping finished programs alive.
struct ModuleState : std::enable_shared_from_this<ModuleState>
{
    std::recursive_mutex execution_mutex;
    List arguments;
    std::map<std::string, Object, std::less<>> commands;
    std::array<NativeProcedure, maindo::layout_operators.size()> layout_methods{};
    std::array<NativeProcedure, static_cast<unsigned>(maindo::IntegerOperator::Count)> integer_operators{};
    std::atomic<unsigned> builtin_shadows{0};
    // Runtime type queries can also run from a host with an idle ProgramScope.
    mutable std::shared_mutex declarations_mutex;
    std::unordered_map<std::string, const Type *, NameHash, std::equal_to<>> types;
    std::vector<std::unique_ptr<const Type>> type_storage;
    std::unordered_map<std::string, ClassRef, NameHash, std::equal_to<>> classes;
    std::map<const char *, std::map<const char *, std::shared_ptr<const maindo::SourceText>>> sources;
    // Images that ran here. An eval image that left nothing behind that can
    // reach its code is dropped when it returns; see pin_running_image.
    using Code = std::unordered_map<void *, std::shared_ptr<void>>;
    std::shared_ptr<maindo::EvalCache> eval_cache;
    std::shared_ptr<Code> code;
    std::map<std::string, Box, std::less<>> slots;
    std::unordered_map<std::string, std::unique_ptr<FunctionCell>, NameHash, std::equal_to<>> function_cells;
    // The directory of the program's entry module, where its REPL finds project modules.
    std::string project_root;
    struct EvalFunction
    {
        Object callable;
        std::shared_ptr<Environment> environment;
    };
    std::unordered_map<std::uint64_t, EvalFunction> eval_functions;
    // Stable slots for the environment bindings an eval function reads, by function id.
    std::unordered_map<std::uint64_t, std::map<std::string, Box, std::less<>>> eval_global_slots;
    std::unordered_map<std::uint64_t, Object> eval_commands;
    std::unordered_map<std::uint64_t, std::shared_ptr<const maindo::EvalTypeScope>> eval_type_scopes;
    std::string_view registration_owner;
    std::vector<std::function<void()>> *reload_undo = nullptr;
    std::map<std::string, std::vector<std::function<void()>>, std::less<>> reload_removals;
    std::map<std::string, GenericRef, std::less<>> reload_generics;
    // Modules whose top level has started, and those where it has finished.
    std::set<std::string, std::less<>> initialized;
    std::set<std::string, std::less<>> finished;
    // Caches keyed by addresses in generated code: names, compiled constants,
    // and quoted sources. A released image's addresses can be reused by the
    // next one, so they are cleared whenever any image has been released.
    std::unordered_set<const char *> initialized_fast;
    std::unordered_map<const char *, Box *> globals_fast;
    std::unordered_map<ConstantKey, Object, ConstantHash> constants;
    std::unordered_map<ConstantKey, std::shared_ptr<const CallableCode>, ConstantHash> callable_code;
    // Each initialized module's encoded function table, decoded on first use.
    std::map<std::string, std::string, std::less<>> module_code;
    std::map<std::string, std::map<std::string, std::shared_ptr<const CallableCode>, std::less<>>, std::less<>>
        module_functions;
    std::uint64_t seen_image_releases = 0;
    std::unique_ptr<HttpRepl> http_repl;
};

extern thread_local ModuleState *modules;

// The environment an eval function with this id reads its bindings from.
std::shared_ptr<Environment> defining_environment(std::uint64_t id);

// Counts generated images whose code has been unmapped, in any program.
extern std::atomic<std::uint64_t> released_images;
// Keeps the innermost running eval image loaded for the rest of the program:
// called whenever a pointer into generated code may outlive the run, such as
// a closure or a function or operator definition.
void pin_running_image() noexcept;
// Clears the caches keyed by generated-code addresses after any release.
void forget_released_addresses(ModuleState &state) noexcept;

// ProgramScope can keep an idle program alive while another thread invokes
// one of its closures. Lock only while executing or compiling against it.
class ExecutionLock
{
public:
    explicit ExecutionLock(ModuleState *state);
    ~ExecutionLock();
    static bool owns_current_program() { return active && active == modules; }

private:
    static thread_local ModuleState *active;
    ModuleState *previous = active;
    std::unique_lock<std::recursive_mutex> lock;
};

// Makes a program's module state and value arena active on this thread.
class Installed
{
public:
    Installed(ModuleState *state, Boxes *values)
        : previous_modules(std::exchange(modules, state)), previous_arena(std::exchange(arena, values))
    {
        if (modules != previous_modules) maindo::invalidate_dispatch_cache();
    }
    ~Installed()
    {
        arena = previous_arena;
        if (modules == previous_modules) return;
        maindo::invalidate_dispatch_cache();
        modules = previous_modules;
    }
    Installed(const Installed &) = delete;
    Installed &operator=(const Installed &) = delete;

private:
    ModuleState *previous_modules;
    Boxes *previous_arena;
};
}
