#include "runtime.hpp"

#include <unordered_set>

namespace maindo
{
const GenericRef &addition()
{
    static const auto generic = std::make_shared<const Generic>(Generic{"+", 2});
    return generic;
}

ClassRef class_of(const Object &value)
{
    if (const auto *instance = value.get_if<Struct>()) return instance->klass;
    static const auto classes = []
    {
        std::unordered_map<std::string_view, ClassRef> result;
        for (const auto name : {"nothing", "boolean", "string", "symbol", "syntax", "list",
                                "record", "tuple", "shared-reference", "unique-reference",
                                "weak-reference", "callable", "type", "environment", "class", "generic"})
            result.emplace(name, std::make_shared<const Class>(Class{name, {}, {}}));

        Callable add{std::make_shared<const std::function<Object(std::vector<Object>)>>(
            [](std::vector<Object> args) -> Object
            {
                return Number{as<Number>(args[0]).value + as<Number>(args[1]).value};
            })};
        auto algebraic = std::make_shared<const Class>(Class{"algebraic", {}, {{addition(), add}}});
        result.emplace("number", std::make_shared<const Class>(Class{"number", {algebraic}, {}}));
        return result;
    }();
    if (value.get_if<SharedRef>()) return classes.at("shared-reference");
    if (value.get_if<UniqueRef>()) return classes.at("unique-reference");
    if (value.get_if<WeakRef>()) return classes.at("weak-reference");
    return classes.at(object_type(value));
}

const Callable *find_method(const Class &klass, const GenericRef &generic)
{
    std::vector<const Class *> pending{&klass};
    std::unordered_set<const Class *> visited;
    while (!pending.empty())
    {
        const auto *current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (const auto method = current->methods.find(generic); method != current->methods.end())
            return &method->second;
        for (auto it = current->capabilities.rbegin(); it != current->capabilities.rend(); ++it)
            pending.push_back(it->get());
    }
    return nullptr;
}

Object dispatch(const GenericRef &generic, std::vector<Object> args)
{
    if (args.size() != generic->arity)
        throw std::runtime_error("wrong argument count for " + generic->name);

    const auto klass = class_of(args.front());
    if (const auto *method = find_method(*klass, generic))
        return (*method->value)(std::move(args));
    throw std::runtime_error("no method for " + generic->name + " on class " + klass->name);
}
}
