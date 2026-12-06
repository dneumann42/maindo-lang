#include "checker.hpp"

#include "../diagnostics.hpp"
#include "../profile.hpp"

namespace maindo::typecheck_detail
{
Checker::Checker(const std::vector<TypeModule> &sources, RecordExpressionType record) : record_type(std::move(record))
{
    for (const auto &source : sources) modules.push_back({source});
}

void Checker::run()
{
    {
        profile::Stage stage("check: index modules");
        for (std::size_t m = 0; m < modules.size(); ++m) index_module(m);
    }
    {
        profile::Stage stage("check: collect methods");
        for (std::size_t m = 0; m < modules.size(); ++m) collect_methods(m);
    }
    profile::Stage stage("check: passes");
    for (int pass = 0;; ++pass)
    {
        restart = false;
        memo.clear();
        subtypes.clear();
        recorded.clear();
        method_candidates.clear();
        for (auto &module : modules)
        {
            module.state = Module::Unchecked;
            module.environment_globals.clear();
        }
        for (std::size_t m = 0; m < modules.size(); ++m)
            if (modules[m].source.first) check_module(m);
        for (std::size_t m = 0; m < modules.size(); ++m) check_module(m);
        if (!restart) break;
        if (pass == 4)
            throw std::runtime_error("the types of module bindings do not settle; annotate the bindings functions assign");
    }
    if (!record_type) return;
    for (const auto &[node, type] : recorded) record_type(*node, type);
    for (const auto &[definition, result] : results) record_type(*definition, runtime_signature(*definition, result));
}

// The type a function value records for runtime function type checks:
// declared parameter types, or Object, and the results its body produces.
// A body checked only for the argument types of its calls promises no
// result for an Object parameter, so each argument types it was checked
// with, in every closure of it, adds a function type the value has.
Type Checker::runtime_signature(const Node &definition, const Type &result)
{
    Type base{"Function", {}};
    const auto first = head(definition) == "fun" ? 2 : 1;
    bool declared = true;
    for (const auto &parameter : parameters(definition, first))
    {
        base.subclass.push_back(parameter.annotation ? *parameter.annotation : object);
        declared = declared && parameter.annotation;
    }
    base.subclass.push_back(declared ? result : object);
    const auto found = proofs.find(&definition);
    if (found == proofs.end()) return base;
    const auto &checked = found->second;
    std::set<std::size_t> instances;
    for (std::size_t id = 0; id < closures.size(); ++id)
        if (closures[id].definition == &definition) instances.insert(closures[id].captured.empty() ? 0 : id);
    for (const auto &[id, _] : checked) instances.insert(id);
    const auto any = checked.find(*instances.begin());
    if (any == checked.end()) return base;
    std::vector<Type> members;
    for (const auto &[key, proof] : any->second)
    {
        if (members.size() == 16) break;
        auto returned = proof.result;
        bool everywhere = true;
        for (const auto id : instances)
        {
            const auto other = checked.find(id);
            const auto same = other == checked.end() ? nullptr : &other->second;
            if (!same || !same->contains(key))
            {
                everywhere = false;
                break;
            }
            returned = join(returned, same->at(key).result);
        }
        if (!everywhere || proof.arguments.size() + 1 != base.subclass.size()) continue;
        Type member{"Function", proof.arguments};
        member.subclass.push_back(mentions_closure(returned) ? object : returned);
        if (member != base && !std::ranges::contains(members, member)) members.push_back(std::move(member));
    }
    if (members.empty()) return base;
    // Calls a type check of eval code cannot match fall back to the last.
    members.push_back(std::move(base));
    return named("Intersection", std::move(members));
}

std::string Checker::describe_definition(const Node &form)
{
    const Switch in(*this, owner(form));
    if (head(form) == "fun")
    {
        Type signature{"Function", {}};
        const auto &params = parameters(form, 2);
        for (const auto &param : params)
            signature.subclass.push_back(param.annotation ? *param.annotation : object);
        const auto inferred = results.find(&form);
        const auto &declared = form.children.back().annotation;
        signature.subclass.push_back(declared ? *declared : inferred != results.end() &&
            std::ranges::all_of(params, [](const Parameter &param) { return bool(param.annotation); })
                ? inferred->second : object);
        return show(signature, true);
    }
    if (const auto *operation = generic(form.children[1]); operation && operation->generic->signature)
        return show(*operation->generic->signature, true);
    return show(definition_type(form, form), true);
}

[[noreturn]] void Checker::fail(const Node &node, std::string message) const
{
    const auto *source = current == procedure_module && procedure_document
        ? procedure_document : modules[current].source.source;
    const auto *where = node.offset != UINT32_MAX ? &node : located;
    if (source && !source->name.empty() && where && where->offset <= source->text.size())
        throw Diagnostic(std::move(message), source_trace(*source, where->offset, "type check"));
    throw Failure(std::move(message));
}

std::string Checker::show(const Type &type, bool summarize_closures) const
{
    if (closure_type(type)) return summarize_closures ? "Callable" : closures[std::stoul(type.name.substr(3))].label;
    if (type.subclass.empty()) return std::string(public_nominal_name(type.name));
    if (field_record(type))
    {
        std::string result = "(Record";
        for (const auto &field : type.subclass)
            result += " " + field.name.substr(1) + " " + show(field.subclass.front(), summarize_closures);
        return result + ")";
    }
    Type shown = type;
    for (auto &parameter : shown.subclass) parameter = named(show(parameter, summarize_closures));
    return type_text(shown);
}
}

namespace maindo
{
using typecheck_detail::Checker;

void check_types(const std::vector<TypeModule> &modules, RecordExpressionType record, RecordMethodCandidate method)
{
    profile::Stage stage("check types");
    Checker checker(modules, std::move(record));
    checker.run();
    if (method)
        for (const auto &[call, candidate] : checker.method_candidates)
            if (candidate) method(*call, *candidate);
}
std::vector<std::string> describe_definition_types(const std::vector<TypeModule> &modules,
                                                   std::span<const Node *const> definitions)
{
    Checker checker(modules, {});
    checker.run();
    std::vector<std::string> types;
    types.reserve(definitions.size());
    for (const auto *form : definitions) types.push_back(checker.describe_definition(*form));
    return types;
}

}
