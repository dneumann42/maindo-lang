#include "boxes.hpp"

using namespace maindo;
using namespace maindo::runtime_detail;

namespace
{
// Private markers in a callee's argument list. Values only build "=" pairs,
// so no value a program makes can be taken for either marker.
constexpr std::string_view named_marker = "named argument";
constexpr std::string_view missing_marker = "missing argument";

const Apply *named_argument(const Object &item)
{
    const auto *marker = item.get_if<Apply>();
    return marker && marker->ident == named_marker ? marker : nullptr;
}

// An omitted optional argument.
bool is_missing(const Object &item)
{
    const auto *marker = item.get_if<Apply>();
    return marker && marker->ident == missing_marker;
}
}

extern "C" Box *md_args() { return box(List{}); }
extern "C" void md_push(Box *args, Box *value)
{
    args->value.push_list(take(value));
}
// Lowering emits this only for an argument written (name = value).
extern "C" void md_push_named(Box *args, const char *name, std::uint64_t length, Box *value)
{
    args->value.push_list(Apply{std::string(named_marker), {Symbol{std::string(name, length)}, take(value)}});
}
extern "C" void md_push_item(Box *list, Box *value) { list->value.push_item(take(value)); }
extern "C" Box *md_namespace(Box *args, const char *module, std::uint64_t length)
{
    auto values = take(args);
    auto &items = values.edit_list();
    Record record;
    record.namespace_record = true;
    record.module.assign(module, length);
    for (std::size_t i = 0; i < items.size(); i += 2)
        record.values.emplace(std::move(items[i]), std::move(items[i + 1]));
    return box(std::move(record));
}
extern "C" Box *md_pop(Box *args, std::uint64_t index)
{
    return box(std::move(args->value.edit_list().at(index)));
}
extern "C" Box *md_pop_value(Box *args, std::uint64_t index)
{
    return temporary(std::move(args->value.edit_list().at(index)));
}
namespace
{
Box *argument_list(Box **stack, std::uint64_t arity)
{
    List values;
    values.items.reserve(arity);
    for (std::size_t i = 0; i < arity; ++i) values.items.push_back(take(stack[i]));
    return box(std::move(values));
}

// Positional arguments occupy the leading parameter slots, and a trailing
// rest parameter (a one-item List in the signature) collects any extra ones.
// Named arguments can fill any other slot, regardless of call-site order.
Box *bind_procedure_arguments(Box *args, const char *signature, std::uint64_t length)
{
    const auto &parameters = maindo::as<List>(compiled_constant(signature, length)).items;
    const bool has_rest = !parameters.empty() && parameters.back().get_if<List>();
    const auto fixed = parameters.size() - has_rest;
    std::vector<std::optional<Object>> bound(fixed);
    List rest;
    std::size_t positional = 0;
    for (auto &item : args->value.edit_list())
    {
        const auto *named = named_argument(item);
        const auto label = named ? std::string_view(named->arguments[0].get_if<Symbol>()->name) : std::string_view{};
        std::size_t index = 0;
        if (!label.empty())
        {
            while (index < fixed && maindo::parameter_name(parameters[index]) != label) ++index;
            if (index == fixed) throw std::runtime_error("unknown named argument: " + std::string(label));
        }
        else if (positional < fixed) index = positional++;
        else if (has_rest)
        {
            rest.items.push_back(std::move(item));
            continue;
        }
        else throw std::runtime_error("wrong function argument count");
        if (bound[index])
            throw std::runtime_error("duplicate argument: " + std::string(maindo::parameter_name(parameters[index])));
        bound[index] = named ? std::move(item.get_if<Apply>()->arguments[1]) : std::move(item);
    }
    List ordered;
    for (std::size_t i = 0; i < fixed; ++i)
    {
        if (bound[i]) ordered.items.push_back(std::move(*bound[i]));
        else if (parameters[i].get_if<Symbol>())
            throw std::runtime_error("missing required argument: " + std::string(maindo::parameter_name(parameters[i])));
        else ordered.items.emplace_back(Apply{std::string(missing_marker), {}});
    }
    if (has_rest) ordered.items.emplace_back(std::move(rest));
    args->value = std::move(ordered);
    return args;
}
}

// A function whose last parameter ends in ... receives its remaining
// positional arguments as a list. Named arguments still bind by name.
extern "C" Box *md_bind_rest(Box *args, std::uint64_t arity, const char *signature, std::uint64_t length)
{
    if (auto **stack = stack_arguments(args)) args = argument_list(stack, arity);
    return bind_procedure_arguments(args, signature, length);
}

extern "C" Box *md_bind_procedure(Box *args, std::uint64_t arity,
                                   const char *signature, std::uint64_t length)
{
    // Lowering passes stack arguments only for a positional call of exact arity.
    if (stack_arguments(args)) return args;
    const auto &items = args->value.get_if<List>()->items;
    if (items.size() == arity && std::ranges::none_of(items, named_argument)) return args;
    return bind_procedure_arguments(args, signature, length);
}

static Box *pop_argument(Box *args, std::uint64_t index, bool addressable)
{
    if (auto **stack = stack_arguments(args))
    {
        // A stack call supplies every parameter, so none is missing.
        auto *value = addressable ? md_slot(stack[index]) : stack[index];
        if (!immediate(value)) clear_box_metadata(*value);
        return value;
    }
    auto &item = args->value.edit_list().at(index);
    if (is_missing(item)) return nullptr;
    return addressable ? box(std::move(item)) : temporary(std::move(item));
}

extern "C" Box *md_pop_value_argument(Box *args, std::uint64_t index)
{
    return pop_argument(args, index, false);
}

extern "C" Box *md_pop_argument(Box *args, std::uint64_t index)
{
    return pop_argument(args, index, true);
}
