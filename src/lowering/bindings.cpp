#include "lowering.hpp"

namespace owl::lowering_detail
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
    const auto source = document ? std::make_shared<const SourceText>(*document) : nullptr;
    const auto &form = expanded_definitions.emplace_back(expand(*entry.space, *entry.form, source));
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
    const auto procedure = live(entry) ? live_trampoline(entry).address() : entry.function->address();
    Scope owner;
    owner.space = entry.space;
    owner.defining_environment = entry.definition->defining_environment;
    if (staged_declarations && entry.definition->document == eval_document)
        if (const auto found = staged_declarations->find(entry.name); found != staged_declarations->end())
            owner.defining_environment = found->second.native_id;
    return make_closure(code, owner, lambda, procedure, null(), procedure_signature(*entry.definition, *entry.form),
                        {}, entry.name, null());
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
    return runtime(code, "md_namespace", {args, literal_bytes(space.storage_key), size(space.storage_key.size())});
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
    return runtime(code, "md_namespace", {args, literal_bytes(""), size(0)});
}
}

namespace owl::lowering_detail
{
bool Lowering::live(const Entry &entry) const
{
    return live_mode() && entry.function && entry.space->source && !entry.space->key.empty() &&
           !builtin_library(entry.space->source->library);
}

Function &Lowering::live_trampoline(const Entry &entry)
{
    const auto key = live_key(entry);
    auto &found = live_trampolines[key];
    if (found) return *found;
    auto &function = module.declare("owl.live." + key, ptr(), {ptr(), ptr()});
    function.inline_locally();
    found = &function;
    // Each image resolves and caches the address of the program's cell.
    const llvm_ir::Address cache(ptr(), module.pointer_global("owl.cell." + key));
    auto &start = function.add_block();
    auto &bind = function.add_block();
    auto &ready = function.add_block();
    auto &undefined = function.add_block();
    auto &invoke = function.add_block();
    const auto cached = start.load(cache);
    start.branch(start.compare(llvm_ir::IntPredicate::Eq, cached, null()), bind, ready);
    const auto bound = *bind.call(module.declare("md_function_cell", ptr(), {ptr()}), {literal_bytes(key)});
    bind.store(bound, cache);
    bind.jump(ready);
    const auto cell = ready.phi(cached, start);
    ready.add_incoming(cell, bound, bind);
    const auto procedure = ready.load(llvm_ir::Address(ptr(), cell));
    ready.branch(ready.compare(llvm_ir::IntPredicate::Eq, procedure, null()), undefined, invoke);
    undefined.call(module.declare("md_undefined_function", IRType::void_type(), {ptr()}), {literal_bytes(key)});
    undefined.unreachable();
    invoke.ret(invoke.call_pointer(procedure, ptr(), {function.parameter(0), function.parameter(1)}));
    return function;
}

void Lowering::define_live_functions(Code &code, const Space &space,
                                     const std::set<std::string, std::less<>> *names)
{
    for (const auto &[name, entry] : space.entries)
        if (live(entry) && (names ? names->contains(name) : !entry.overlay))
            effect(code, "md_define_function", {literal_bytes(live_key(entry)), entry.function->address()});
}
}
