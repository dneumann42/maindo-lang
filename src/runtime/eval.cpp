#include "state.hpp"
#include "../envs.hpp"

using namespace maindo;
using namespace maindo::runtime_detail;

extern "C" Box *md_context()
{
    auto *context = box(Nothing{});
    context->bindings = std::make_unique<maindo::Bindings>();
    return context;
}
extern "C" void md_bind(Box *context, const char *name, Box *slot)
{
    context->bindings->emplace_back(name, slot);
}
extern "C" void *md_import(const maindo::Bindings *bindings, std::uint64_t index)
{
    return bindings->at(index).second;
}

namespace
{
// The runtime keeps no declared type for a reference, so describe its
// contents the way the checker types an unannotated literal: a string as
// String rather than NativeString, and an integer or real as Number.
void widen_reference_contents(Type &type)
{
    if (type.subclass.empty())
    {
        if (type.name == "NativeString") type.name = "String";
        else if (type.name == "Int" || type.name == "Real") type.name = "Number";
    }
    for (auto &argument : type.subclass) widen_reference_contents(argument);
}
}

Type maindo::binding_type(void *slot, bool preserve_callable_signature)
{
    Object scratch;
    const auto &value = inspect(static_cast<Box *>(slot), scratch);
    if (preserve_callable_signature)
    {
        const auto signature = [](const Object &item) -> const Type * {
            const auto *function = item.get_if<Callable>();
            if (function && function->signature && !function->signature->subclass.empty() &&
                (function->signature->name == "Function" || function->signature->name == "Intersection"))
                return &*function->signature;
            return nullptr;
        };
        if (const auto *type = signature(value)) return *type;
        if (const auto *ref = value.get_if<SharedRef>(); ref && ref->value)
        {
            const auto target = ref->value->snapshot();
            if (const auto *type = signature(*target)) return {"SharedRef", {*type}};
        }
    }
    auto type = type_of_value(value);
    if (value.get_if<SharedRef>()) widen_reference_contents(type);
    return type;
}

maindo::Bindings md_bindings(void *value)
{
    auto *context = static_cast<Box *>(value);
    auto bindings = std::move(*context->bindings);
    md_drop(context);
    return bindings;
}

namespace
{
// Imported values use ordinary slots so the eval body can borrow and
// rebind them. Keep active copies coherent when a named function writes.
struct EvalFrame
{
    std::shared_ptr<Environment> environment;
    std::map<std::string, Box *, std::less<>> slots;
};
thread_local std::vector<EvalFrame> eval_environments;
}

thread_local maindo::Restoring maindo::restoring = maindo::Restoring::Nothing;

std::shared_ptr<Environment> maindo::runtime_detail::defining_environment(std::uint64_t id)
{
    if (const auto found = modules->eval_functions.find(id); found != modules->eval_functions.end())
        return found->second.environment;
    return eval_environments.empty() ? nullptr : eval_environments.back().environment;
}

void push_eval_environment(std::shared_ptr<Environment> scope)
{
    eval_environments.push_back({std::move(scope), {}});
}

void pop_eval_environment() { eval_environments.pop_back(); }

void maindo::save_eval_type_scope(std::uint64_t id, std::shared_ptr<const EvalTypeScope> scope)
{
    modules->eval_type_scopes.emplace(id, std::move(scope));
}

std::shared_ptr<const maindo::EvalTypeScope> maindo::saved_eval_type_scope(std::uint64_t id)
{
    if (const auto found = modules->eval_type_scopes.find(id); found != modules->eval_type_scopes.end())
        return found->second;
    return {};
}

void maindo::save_eval_command(std::uint64_t id, Object command)
{
    modules->eval_commands.emplace(id, std::move(command));
}

Object maindo::saved_eval_command(std::uint64_t id)
{
    return modules->eval_commands.at(id);
}

extern "C" void md_save_eval_function(std::uint64_t id, Box *value)
{
    pin_running_image();
    modules->eval_functions.insert_or_assign(id, ModuleState::EvalFunction{take(value), eval_environments.back().environment});
}

extern "C" Box *md_saved_eval_function(std::uint64_t id)
{
    return box(modules->eval_functions.at(id).callable);
}

extern "C" Box *md_eval_env()
{
    if (eval_environments.empty())
        throw std::runtime_error("eval environment is not available");
    return box(Object{eval_environments.back().environment});
}

extern "C" void md_track_eval_binding(const char *name, Box *slot)
{
    eval_environments.back().slots.insert_or_assign(name, slot);
}

namespace
{
void define_in_environment(const std::shared_ptr<Environment> &environment, const char *name, Box *value)
{
    if (value->value.get_if<UniqueRef>())
        throw std::runtime_error("unique references cannot be stored in an environment");
    environment->assign(Symbol{name}, value->value);
    for (auto &frame : eval_environments)
        if (frame.environment == environment)
            if (const auto slot = frame.slots.find(name); slot != frame.slots.end() && slot->second != value)
                assign(*slot->second, box(value->value));
}
}

extern "C" void md_env_define(void *environment, const char *name, Box *value)
{
    auto *holder = environment
        ? static_cast<Box *>(environment)->value.get_if<std::shared_ptr<Environment>>() : nullptr;
    if (!holder || !*holder || !name)
        throw std::runtime_error("eval environment is not available");
    define_in_environment(*holder, name, value);
}

// Lowering uses the result as the binding's slot and never drops it, so each
// function and name gets one stable slot, refreshed from the environment on
// every read so later environment-define calls stay visible.
extern "C" Box *md_eval_global(std::uint64_t id, const char *name, Box *expected)
{
    const auto &environment = modules->eval_functions.at(id).environment;
    auto type = take(expected);
    auto value = environment->find(Symbol{name});
    if (!value || !maindo::has_type(*value, maindo::as<Type>(type)))
        throw std::runtime_error("environment binding has changed type: " + std::string(name));
    auto &slots = modules->eval_global_slots[id];
    auto slot = slots.find(std::string_view(name));
    if (slot == slots.end()) slot = slots.try_emplace(name).first;
    slot->second.value = std::move(*value);
    return &slot->second;
}

extern "C" void md_write_eval_global(std::uint64_t id, const char *name, Box *value)
{
    define_in_environment(modules->eval_functions.at(id).environment, name, value);
}
