#include "state.hpp"

using namespace owl;
using namespace owl::runtime_detail;

bool owl::builtin_check_unshadowed(BuiltinCheck check) noexcept
{
    return !modules || !(modules->builtin_shadows.load() & (1u << static_cast<unsigned>(check)));
}

const Type *owl::named_type(std::string_view name)
{
    if (!modules) return nullptr;
    std::shared_lock lock(modules->declarations_mutex);
    const auto found = modules->types.find(name);
    return found == modules->types.end() ? nullptr : found->second;
}

void owl::declare_named_type(const Type &name, const Type &definition)
{
    if (!modules || !name.subclass.empty() || name.name.empty())
        throw std::runtime_error("expected a named type declaration");
    ExecutionLock execution(modules);
    if (refers_to(definition, name.name, runtime_types()))
        throw std::runtime_error("cyclic type declaration: " + name.name);
    std::unique_lock lock(modules->declarations_mutex);
    const auto found = modules->types.find(name.name);
    if (found != modules->types.end())
    {
        if (*found->second != definition)
            throw std::runtime_error("conflicting type declaration: " + name.name);
        return;
    }
    // Retain published types for the program lifetime, including after rollback.
    modules->type_storage.push_back(std::make_unique<const Type>(definition));
    modules->types.emplace(name.name, modules->type_storage.back().get());
    modules->builtin_shadows |= 1u << static_cast<unsigned>(builtin_check(name.name));
    invalidate_dispatch_cache();
}

ClassRef owl::declare_class(const ClassRef &klass)
{
    if (!modules) throw std::runtime_error("class declaration requires an active program");
    ExecutionLock execution(modules);
    std::unique_lock lock(modules->declarations_mutex);
    if (public_nominal_name(klass->name) != klass->name)
        if (const auto found = modules->classes.find(klass->name); found != modules->classes.end())
            return found->second;
    modules->classes.insert_or_assign(klass->name, klass);
    modules->builtin_shadows |= 1u << static_cast<unsigned>(builtin_check(klass->name));
    invalidate_dispatch_cache();
    return klass;
}

ClassRef owl::declared_class(std::string_view name)
{
    if (!modules) return {};
    std::shared_lock lock(modules->declarations_mutex);
    const auto it = modules->classes.find(name);
    return it == modules->classes.end() ? ClassRef{} : it->second;
}

std::vector<ClassRef> owl::declared_classes()
{
    if (!modules) return {};
    std::shared_lock lock(modules->declarations_mutex);
    std::vector<ClassRef> result;
    result.reserve(modules->classes.size());
    for (const auto &[name, klass] : modules->classes) result.push_back(klass);
    return result;
}

extern "C" Box *md_global(const char *name)
{
    auto &cache = modules->globals_fast;
    if (auto found = cache.find(name); found != cache.end()) return found->second;
    auto it = modules->slots.find(name);
    if (it == modules->slots.end())
        throw std::runtime_error("module value used before initialization: " + std::string(name));
    return cache.emplace(name, &it->second).first->second;
}

extern "C" void md_global_set(const char *name, Box *value)
{
    auto &slot = modules->slots[name];
    // Native integer call sites cache generic resolutions until the dispatch
    // generation changes.
    if (slot.value.get_if<GenericRef>()) invalidate_dispatch_cache();
    assign(slot, value);
    if (!modules->registration_owner.empty())
        if (const auto *generic = slot.value.get_if<GenericRef>())
        {
            const std::string_view key(name);
            const auto member = key.find('.', modules->registration_owner.size());
            if (member != key.npos)
            {
                auto &previous = modules->reload_generics[std::string(modules->registration_owner) + std::string(key.substr(member))];
                if (previous && previous->signature == (*generic)->signature &&
                    previous->arity == (*generic)->arity && previous->name == (*generic)->name)
                    slot.value = previous;
                else previous = *generic;
            }
        }
}

extern "C" FunctionCell *md_function_cell(const char *key)
{
    auto &cell = modules->function_cells[key];
    if (!cell) cell = std::make_unique<FunctionCell>();
    return cell.get();
}

extern "C" void md_define_function(const char *key, NativeProcedure procedure)
{
    pin_running_image();
    auto *cell = md_function_cell(key);
    if (owl::reload_transaction_active())
        owl::record_reload_undo([cell, previous = cell->procedure] { cell->procedure = previous; });
    cell->procedure = procedure;
}

extern "C" [[noreturn]] void md_undefined_function(const char *key)
{
    std::string_view name(key);
    if (const auto colon = name.find(':'); colon != name.npos) name.remove_prefix(colon + 1);
    throw std::runtime_error("function " + std::string(name) + " is not defined yet");
}

std::filesystem::path owl::repl_project_root()
{
    if (modules && !modules->project_root.empty()) return modules->project_root;
    return std::filesystem::current_path();
}

extern "C" void md_project_root(const char *path)
{
    if (modules->project_root.empty()) modules->project_root = path;
}

extern "C" Box *md_start(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.emplace(name).second) return box(Nothing{});
    struct RegistrationScope
    {
        std::string_view previous;
        ~RegistrationScope() { modules->registration_owner = previous; }
    } registration{modules->registration_owner};
    modules->registration_owner = {};
    // A project module owns its generics and methods, so reloading it
    // replaces them. Built-in modules cannot be reloaded.
    std::string_view key(name);
    if (owl::reload_transaction_active() || !(key.starts_with("owl:") || key.starts_with("std:")))
        modules->registration_owner = key.substr(0, key.rfind('#'));
    try
    {
        auto *result = initialize();
        modules->finished.emplace(name);
        modules->initialized_fast.insert(name);
        return result;
    }
    catch (...)
    {
        modules->initialized.erase(name);
        throw;
    }
}

extern "C" void md_initialize(const char *name, Box *(*initialize)())
{
    if (modules->initialized_fast.contains(name)) return;
    if (modules->finished.contains(name)) modules->initialized_fast.insert(name);
    else if (!modules->initialized.contains(name)) take(md_start(name, initialize));
}

extern "C" bool md_native_int_types()
{
    return !owl::named_type("Int") && !owl::named_type("Number");
}

extern "C" void md_note_native_int_operator(std::uint64_t index, NativeProcedure operation)
{
    pin_running_image();
    modules->integer_operators.at(index) = operation;
}

// Whether Core's operator generic name still selects the noted method for two
// Ints, so a native region may inline the operator at index.
extern "C" bool md_native_int_operator(const char *space, const char *name, std::uint64_t index)
{
    const auto expected = modules->integer_operators.at(index);
    if (!expected || !modules->initialized.contains(space)) return false;
    const auto slot = modules->slots.find(name);
    if (slot == modules->slots.end()) return false;
    const auto *generic = slot->second.value.get_if<GenericRef>();
    static const Type signature{"Function", {{"Self", {}}, {"Object", {}}, {"Object", {}}}};
    if (!generic || (*generic)->signature != signature) return false;
    static const std::vector<Object> arguments{Int{0}, Int{0}};
    try { return owl::prepare_dispatch(*generic, arguments, expected).direct; }
    catch (const std::runtime_error &) { return false; }
}

extern "C" bool md_native_int_argument(Box *slot)
{
    if (immediate(slot))
        return (reinterpret_cast<std::uintptr_t>(slot) & value_abi::tag_mask) == value_abi::integer_tag;
    // A caught integer can carry an observable, value-specific diagnostic.
    return slot->value.get_if<Int>() && !slot->value.diagnostics;
}

extern "C" std::int64_t md_unbox_integer(Box *slot)
{
    if (immediate(slot)) return reinterpret_cast<std::intptr_t>(slot) >> value_abi::tag_bits;
    return slot->value.get_if<Int>()->value;
}

bool owl::reload_transaction_active() { return modules && modules->reload_undo; }

void owl::record_reload_undo(std::function<void()> undo)
{
    modules->reload_undo->push_back(std::move(undo));
}

std::string_view owl::reload_registration_owner() { return modules ? modules->registration_owner : std::string_view{}; }

void owl::record_reload_removal(std::function<void()> remove)
{
    modules->reload_removals[std::string(modules->registration_owner)].push_back(std::move(remove));
}

Object owl::run_reload_transaction(const std::function<Object()> &initialize,
                                     const std::vector<std::string> &reinitialize,
                                     const std::vector<std::string> &dependents)
{
    ExecutionLock execution(modules);
    if (modules->reload_undo) return initialize();
    std::lock_guard methods(method_mutation_mutex());
    auto removals = modules->reload_removals;
    auto generics = modules->reload_generics;
    auto types = modules->types;
    auto classes = modules->classes;
    const auto builtin_shadows = modules->builtin_shadows.load();
    const auto layout_methods = modules->layout_methods;
    const auto integer_operators = modules->integer_operators;
    auto initialized = modules->initialized;
    auto finished = modules->finished;
    std::map<std::string, Object, std::less<>> slots;
    for (const auto &[key, slot] : modules->slots) slots.emplace(key, slot.value);
    std::vector<std::function<void()>> undo;
    modules->reload_undo = &undo;
    try
    {
        // Generations share their module's state, so a module's methods go
        // only when its top level runs again to register their replacements.
        const auto rerun = [](const std::string &name, bool required) {
            if (modules->initialized.contains(name) && !modules->finished.contains(name))
            {
                if (!required) return;
                const auto shown = name.substr(name.find(':') + 1);
                throw std::runtime_error("module " + shown + " is still running its top level; "
                                         "evaluate its definitions with in-module " + shown + " instead");
            }
            modules->initialized.erase(name);
            modules->finished.erase(name);
            std::erase_if(modules->initialized_fast, [&](const char *key) { return name == key; });
            if (auto found = modules->reload_removals.find(name); found != modules->reload_removals.end())
            {
                for (const auto &remove : found->second) remove();
                modules->reload_removals.erase(found);
            }
        };
        for (const auto &name : reinitialize) rerun(name, true);
        for (const auto &name : dependents) rerun(name, false);
        auto result = initialize();
        modules->reload_undo = nullptr;
        return result;
    }
    catch (...)
    {
        modules->reload_undo = nullptr;
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) (*it)();
        modules->reload_removals.swap(removals);
        modules->reload_generics.swap(generics);
        {
            std::unique_lock lock(modules->declarations_mutex);
            modules->types.swap(types);
            modules->classes.swap(classes);
            modules->builtin_shadows = builtin_shadows;
        }
        modules->layout_methods = layout_methods;
        modules->integer_operators = integer_operators;
        modules->initialized.swap(initialized);
        modules->finished.swap(finished);
        modules->initialized_fast.clear();
        modules->globals_fast.clear();
        std::erase_if(modules->slots, [&](const auto &slot) { return !slots.contains(slot.first); });
        // A module that ran its top level again may have rebound its values.
        for (auto &[key, slot] : modules->slots) slot.value = std::move(slots.at(key));
        invalidate_dispatch_cache();
        throw;
    }
}
