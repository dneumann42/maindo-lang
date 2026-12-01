#include "lowering.hpp"

namespace maindo::lowering_detail
{
// Commands compile the functions they call. Programs compile every function of each module they use.
void Lowering::reach(Code &code, const Scope &scope, const Entry &entry)
{
    if (!compile_time)
    {
        ensure(code, scope, *entry.space);
        return;
    }
    if (queued_functions.insert(&entry).second) pending_functions.push_back(&entry);
}

void Lowering::compile_function(const Entry &entry)
{
    const auto *document = entry.definition->document;
    const auto &form = expanded_definitions.emplace_back(expand(*entry.space, *entry.form, document));
    auto definition = define(form.children, 2);
    definition.space = entry.space;
    definition.document = document;
    if (staged_declarations && document == eval_document)
        if (auto found = staged_declarations->find(entry.name); found != staged_declarations->end())
            definition.defining_environment = found->second.native_id;
    procedure(*entry.function, definition, {}, entry.name);
}

void Lowering::use_space(const Space &space)
{
    if (space.source && queued_modules.insert(&space).second)
        pending_modules.push_back(&space);
}

void Lowering::ensure(Code &code, const Scope &scope, const Space &space)
{
    if (space.already_linked && space.native) return;
    if (!space.already_linked) use_space(space);
    if (space.initialize && scope.space != &space)
        effect(code, "md_initialize", {literal_bytes(space.storage_key), space.initialize->address()});
}

Value Lowering::global_slot(Code &code, const Scope &scope, const Entry &entry)
{
    ensure(code, scope, *entry.space);
    return runtime(code, "md_global", {literal_bytes(entry.space->storage_key + "." + entry.name)});
}

const Entry *Lowering::module_binding(const Scope &scope, std::string_view name) const
{
    const auto *entry = resolve(scope, name);
    return entry && entry->is_value() && entry->space == scope.space ? entry : nullptr;
}

std::optional<Value> Lowering::binding_slot(Code &code, const Scope &scope, std::string_view name)
{
    if (const auto local = scope.slots.find(name); local != scope.slots.end()) return local->second;
    if (auto slot = environment_slot(code, scope, name)) return slot;
    if (const auto *entry = module_binding(scope, name)) return global_slot(code, scope, *entry);
    return std::nullopt;
}

std::optional<Value> Lowering::environment_slot(Code &code, const Scope &scope, std::string_view name)
{
    if (!scope.defining_environment || scope.slots.contains(name)) return std::nullopt;
    const auto found = environment_types.find(name);
    if (found == environment_types.end()) return std::nullopt;
    return runtime(code, "md_eval_global", {size(scope.defining_environment),
                   module.bytes(name), constant(code, found->second)});
}

void Lowering::write_environment_slot(Code &code, const Scope &scope, std::string_view name, Value slot)
{
    if (scope.defining_environment && !scope.slots.contains(name) && environment_types.contains(name))
        effect(code, "md_write_eval_global", {size(scope.defining_environment), module.bytes(name), slot});
}

Value Lowering::entry_value(Code &code, const Scope &scope, const Entry &entry)
{
    if (entry.is_value())
        return runtime(code, "md_copy", {global_slot(code, scope, entry)});
    if (entry.is_command())
        return constant(code, *entry.form);
    if (entry.native_id)
        return runtime(code, "md_saved_eval_function", {size(entry.native_id)});
    reach(code, scope, entry);
    auto lambda = *entry.form;
    lambda.children.erase(lambda.children.begin() + 1);
    lambda.children.front().lexeme = "lambda";
    return runtime(code, "md_closure", {entry.function->address(), null(),
        constant(code, procedure_signature(*entry.definition, *entry.form)), closure_source(code, lambda)});
}

Value Lowering::module_value(Code &code, const Scope &scope, const Space &space)
{
    ensure(code, scope, space);
    auto args = runtime(code, "md_args");
    for (const auto &[name, entry] : space.exports)
    {
        effect(code, "md_push", {args, constant(code, Symbol{name})});
        effect(code, "md_push", {args, entry_value(code, scope, *entry)});
    }
    return runtime(code, "md_namespace", {args});
}

Value Lowering::library_value(Code &code, const Scope &scope, std::string_view name)
{
    auto args = runtime(code, "md_args");
    for (const auto &space : spaces)
    {
        if (space.source->library != name) continue;
        effect(code, "md_push", {args, constant(code, Symbol{space.source->name})});
        effect(code, "md_push", {args, module_value(code, scope, space)});
    }
    return runtime(code, "md_namespace", {args});
}
}
