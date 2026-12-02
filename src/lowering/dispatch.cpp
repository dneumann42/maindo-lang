#include "lowering.hpp"
#include "../ui/layout.hpp"

namespace maindo::lowering_detail
{
std::optional<GenericBinding> Lowering::generic_binding(const Scope &scope, const Node &callee,
                                                        const Entry *entry)
{
    if (entry)
    {
        const auto &form = *entry->form;
        if (entry->is_value() && form.children.size() == 3 &&
            head(form.children[2]) == "declare-generic")
            return GenericBinding{entry->space, entry->name};
        return {};
    }
    if (symbol(callee).empty() || !scope.slots.contains(symbol(callee))) return {};
    GenericBinding key{scope.space, symbol(callee)};
    if (generic_bindings.contains(key)) return key;
    return {};
}

void Lowering::record_numeric_method(Code &code, const GenericBinding &binding, const Scope &scope,
                                     const Definition &definition, Function &function)
{
    if (binding.first != core || definition.parameters.size() != 2 ||
        head(*definition.body) != "do" || definition.body->children.size() != 2 ||
        !definition.body->annotation) return;

    const auto op = integer_operator(binding.second);
    const bool integer = op && integer_generic(*op) == binding.second;
    const auto layout = std::ranges::find(layout_operators, binding.second);
    if (!integer && layout == layout_operators.end()) return;
    const bool comparison = binding.second == "<=" || binding.second == ">=";
    if (*definition.body->annotation != Type{comparison ? "Boolean" : "Number", {}}) return;
    const auto &expression = definition.body->children[1];
    const auto primitive = integer ? maindo::integer_primitive(*op)
        : comparison ? "number-less-or-equal" : "number-divide";
    if (head(expression) != primitive || resolve(scope, primitive) || expression.annotation ||
        expression.children.size() != 3) return;
    for (std::size_t i = 0; i < 2; ++i)
    {
        const auto &parameter = definition.parameters[i];
        const auto &argument = expression.children[binding.second == ">=" ? 2 - i : i + 1];
        if (!parameter.annotation || *parameter.annotation != Type{"Number", {}} ||
            parameter.fallback || argument.annotation || parameter.name != symbol(argument) ||
            parameter.name == primitive) return;
    }
    if (integer)
    {
        const auto index = static_cast<unsigned>(*op);
        integer_methods[index] = &function;
        effect(code, "md_note_native_int_operator", {size(index), function.address()});
    }
    if (layout != layout_operators.end())
        effect(code, "md_layout_operator", {size(layout - layout_operators.begin()), function.address()});
}

void Lowering::collect_generic_bindings(const Space &active, const Node *overlay)
{
    const auto collect_local_generics = [&](const Space &space, const Node &program) {
        if (head(program) != "do") return;
        for (const auto &form : program.children)
            if ((head(form) == "$bind" || head(form) == ":=") && form.children.size() == 3 &&
                head(form.children[2]) == "declare-generic")
                generic_bindings.emplace(&space, symbol(form.children[1]));
    };
    for (const auto &space : spaces) collect_local_generics(space, space.program);
    if (overlay) collect_local_generics(active, *overlay);
}
}
