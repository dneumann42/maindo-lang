#include "boxes.hpp"

using namespace maindo;
using namespace maindo::runtime_detail;

extern "C" Box *md_args() { return box(List{}); }
extern "C" void md_push(Box *args, Box *value)
{
    args->value.push_list(take(value));
}
extern "C" void md_push_item(Box *list, Box *value) { list->value.push_item(take(value)); }
extern "C" Box *md_namespace(Box *args)
{
    auto values = take(args);
    auto &items = values.edit_list();
    Record record;
    record.namespace_record = true;
    for (std::size_t i = 0; i < items.size(); i += 2)
        record.values.emplace(std::move(items[i]), std::move(items[i + 1]));
    return box(std::move(record));
}
extern "C" Box *md_pop(Box *args, std::uint64_t index)
{
    return box(std::move(args->value.edit_list().at(index)));
}
namespace
{
std::string_view argument_label(const Object &item)
{
    // Only a symbolic key in a pair names a parameter.
    const auto *pair = item.get_if<Apply>();
    const auto *key = pair && pair->ident == "=" && pair->arguments.size() == 2
        ? pair->arguments[0].get_if<Symbol>() : nullptr;
    return key ? std::string_view(key->name) : std::string_view{};
}

// An empty pair marks an omitted optional argument.
bool is_missing(const Object &item)
{
    const auto *pair = item.get_if<Apply>();
    return pair && pair->ident == "=" && pair->arguments.empty();
}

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
        const auto label = argument_label(item);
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
        bound[index] = label.empty() ? std::move(item) : std::move(item.get_if<Apply>()->arguments[1]);
    }
    List ordered;
    for (std::size_t i = 0; i < fixed; ++i)
    {
        if (bound[i]) ordered.items.push_back(std::move(*bound[i]));
        else if (parameters[i].get_if<Symbol>())
            throw std::runtime_error("missing required argument: " + std::string(maindo::parameter_name(parameters[i])));
        else ordered.items.emplace_back(Apply{"=", {}});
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
    if (auto **stack = stack_arguments(args))
    {
        const auto named = [](Box *item) {
            return !immediate(item) && !argument_label(item->value).empty();
        };
        if (std::none_of(stack, stack + arity, named)) return args;
        // A dynamically produced named pair uses the regular binder.
        args = argument_list(stack, arity);
    }
    else
    {
        const auto &items = args->value.get_if<List>()->items;
        if (items.size() == arity && std::ranges::none_of(items, [](const Object &item) {
                return !argument_label(item).empty();
            }))
            return args;
    }
    return bind_procedure_arguments(args, signature, length);
}

extern "C" Box *md_pop_argument(Box *args, std::uint64_t index)
{
    if (auto **stack = stack_arguments(args))
    {
        auto *value = stack[index];
        if (!immediate(value) && is_missing(value->value))
        {
            md_drop(value);
            return nullptr;
        }
        auto *slot = md_slot(value);
        clear_box_metadata(*slot);
        return slot;
    }
    auto &item = args->value.edit_list().at(index);
    return is_missing(item) ? nullptr : box(std::move(item));
}
