#include "checker.hpp"

#include "../diagnostics.hpp"

namespace maindo::typecheck_detail
{
Checker::Checker(const std::vector<TypeModule> &sources, RecordExpressionType record) : record_type(std::move(record))
{
    for (const auto &source : sources) modules.push_back({source});
}

void Checker::run()
{
    for (std::size_t m = 0; m < modules.size(); ++m) index_module(m);
    for (std::size_t m = 0; m < modules.size(); ++m) collect_methods(m);
    for (int pass = 0;; ++pass)
    {
        restart = false;
        memo.clear();
        subtypes.clear();
        recorded.clear();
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
    // A function's own node records its type: declared parameter types,
    // or Object, and the results its body produces.
    for (const auto &[definition, result] : results)
    {
        Type function{"Function", {}};
        const auto first = head(*definition) == "fun" ? 2 : 1;
        for (const auto &parameter : parameters(*definition, first))
            function.subclass.push_back(parameter.annotation ? *parameter.annotation : object);
        function.subclass.push_back(result);
        record_type(*definition, function);
    }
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

void check_types(const std::vector<TypeModule> &modules, RecordExpressionType record)
{
    Checker(modules, std::move(record)).run();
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
