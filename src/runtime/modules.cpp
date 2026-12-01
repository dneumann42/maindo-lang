#include "state.hpp"

using namespace maindo;
using namespace maindo::runtime_detail;

bool maindo::builtin_check_unshadowed(BuiltinCheck check) noexcept
{
    return !modules || !(modules->builtin_shadows.load() & (1u << static_cast<unsigned>(check)));
}

const Type *maindo::named_type(std::string_view name)
{
    if (!modules) return nullptr;
    std::shared_lock lock(modules->declarations_mutex);
    const auto found = modules->types.find(name);
    return found == modules->types.end() ? nullptr : found->second;
}

void maindo::declare_named_type(const Type &name, const Type &definition)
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

ClassRef maindo::declare_class(const ClassRef &klass)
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

ClassRef maindo::declared_class(std::string_view name)
{
    if (!modules) return {};
    std::shared_lock lock(modules->declarations_mutex);
    const auto it = modules->classes.find(name);
    return it == modules->classes.end() ? ClassRef{} : it->second;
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

extern "C" Box *md_start(const char *name, Box *(*initialize)())
{
    if (!modules->initialized.emplace(name).second) return box(Nothing{});
    struct RegistrationScope
    {
        std::string_view previous;
        ~RegistrationScope() { modules->registration_owner = previous; }
    } registration{modules->registration_owner};
    modules->registration_owner = {};
    if (maindo::reload_transaction_active())
    {
        std::string_view key(name);
        if (const auto generation = key.rfind('#'); generation != key.npos)
            modules->registration_owner = key.substr(0, generation);
    }
    try
    {
        auto *result = initialize();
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
    if (!modules->initialized_fast.contains(name) && !modules->initialized.contains(name))
        take(md_start(name, initialize));
}

extern "C" void md_layout_operator(std::uint64_t index, NativeProcedure operation)
{
    modules->layout_methods.at(index) = operation;
}

bool maindo::native_layout_math()
{
    if (!modules) return false;
    ExecutionLock execution(modules);
    if (named_type("Number") || named_type("Int") || named_type("Real")) return false;
    static const auto names = [] {
        std::array<std::string, layout_operators.size()> keys;
        for (std::size_t i = 0; i < keys.size(); ++i)
            keys[i] = "maindo:Core." + std::string(layout_operators[i]);
        return keys;
    }();
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        const auto slot = modules->slots.find(names[i]);
        if (slot == modules->slots.end()) return false;
        const auto *generic = slot->second.value.get_if<GenericRef>();
        if (!generic || !matches_native_binary(*generic, modules->layout_methods[i], i >= 4))
            return false;
    }
    return true;
}

extern "C" bool md_native_int_types()
{
    return !maindo::named_type("Int") && !maindo::named_type("Number");
}

extern "C" bool md_native_int_operator(const char *space, const char *name, NativeProcedure expected)
{
    if (!modules->initialized.contains(space)) return false;
    const auto slot = modules->slots.find(name);
    if (slot == modules->slots.end()) return false;
    const auto *generic = slot->second.value.get_if<GenericRef>();
    static const Type signature{"Function", {{"Self", {}}, {"Object", {}}, {"Object", {}}}};
    if (!generic || (*generic)->signature != signature) return false;
    static const std::vector<Object> arguments{Int{0}, Int{0}};
    try { return maindo::prepare_dispatch(*generic, arguments, expected).direct; }
    catch (const std::runtime_error &) { return false; }
}

extern "C" void md_note_native_int_operator(std::uint64_t index, NativeProcedure operation)
{
    modules->integer_operators.at(index) = operation;
}

extern "C" bool md_native_int_operator_at(const char *space, const char *name, std::uint64_t index)
{
    const auto expected = modules->integer_operators.at(index);
    return expected && md_native_int_operator(space, name, expected);
}

extern "C" bool md_native_int_argument(Box *slot)
{
    // A caught integer can carry an observable, value-specific diagnostic.
    return slot->value.get_if<Int>() && !slot->value.diagnostics;
}

extern "C" std::int64_t md_unbox_integer(Box *slot)
{
    return slot->value.get_if<Int>()->value;
}

bool maindo::reload_transaction_active() { return modules && modules->reload_undo; }

void maindo::record_reload_undo(std::function<void()> undo)
{
    modules->reload_undo->push_back(std::move(undo));
}

std::string_view maindo::reload_registration_owner() { return modules ? modules->registration_owner : std::string_view{}; }

void maindo::record_reload_removal(std::function<void()> remove)
{
    modules->reload_removals[std::string(modules->registration_owner)].push_back(std::move(remove));
}

Object maindo::run_reload_transaction(const std::vector<std::string> &owners,
                                     const std::function<Object()> &initialize)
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
    auto initialized_fast = modules->initialized_fast;
    std::set<std::string, std::less<>> slots;
    for (const auto &[key, value] : modules->slots) slots.insert(key);
    std::vector<std::function<void()>> undo;
    modules->reload_undo = &undo;
    try
    {
        for (const auto &owner : owners)
            if (auto found = modules->reload_removals.find(owner); found != modules->reload_removals.end())
            {
                for (const auto &remove : found->second) remove();
                modules->reload_removals.erase(found);
            }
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
        modules->initialized_fast.swap(initialized_fast);
        modules->globals_fast.clear();
        std::erase_if(modules->slots, [&](const auto &slot) { return !slots.contains(slot.first); });
        invalidate_dispatch_cache();
        throw;
    }
}
