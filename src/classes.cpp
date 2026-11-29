#include "runtime.hpp"

#include <mutex>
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

namespace
{
std::mutex method_mutex;
}

void register_method(const Class &klass, const GenericRef &generic, const Callable &method)
{
    if (!klass.extensible)
        throw std::runtime_error("cannot add methods to built-in class " + klass.name);
    std::lock_guard lock(method_mutex);
    klass.methods.insert_or_assign(generic, method);
}

namespace
{
bool class_named(const Class &klass, std::string_view name)
{
    if (klass.name == name) return true;
    return std::ranges::any_of(klass.capabilities, [&](const auto &base) {
        return class_named(*base, name);
    });
}

const Class *named_ancestor(const Class &klass, std::string_view name)
{
    if (klass.name == name) return &klass;
    for (const auto &base : klass.capabilities)
        if (const auto *found = named_ancestor(*base, name)) return found;
    return nullptr;
}

bool narrower(const Type &left, const Type &right, const Object &argument)
{
    if (is_subtype(left, right)) return true;
    if (left.name == "List" && right.name == "List" &&
        left.subclass.size() == 1 && right.subclass.size() == 1)
    {
        const auto *list = argument.get_if<List>();
        return list && !list->items.empty() &&
            std::ranges::all_of(list->items, [&](const auto &item) {
                return narrower(left.subclass.front(), right.subclass.front(), item);
            });
    }
    if (!left.subclass.empty() || !right.subclass.empty()) return false;
    const auto klass = class_of(argument);
    const auto *specializer = named_ancestor(*klass, left.name);
    return specializer && class_named(*specializer, right.name);
}

bool dominates(const TypedMethod &left, const TypedMethod &right, const std::vector<Object> &args)
{
    bool strict = false;
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        if (!narrower(left.types[i], right.types[i], args[i])) return false;
        strict |= !narrower(right.types[i], left.types[i], args[i]);
    }
    return strict;
}
}

bool is_subtype(const Type &actual, const Type &expected)
{
    if (expected.name == "Any") return true;
    if (actual.name == "Generic" && expected.name == "Callable") return true;
    if (actual.name != expected.name) return false;
    if (expected.subclass.empty()) return true;
    return actual.subclass.size() == 1 && expected.subclass.size() == 1 &&
           is_subtype(actual.subclass.front(), expected.subclass.front());
}

bool has_type(const Object &value, const Type &type)
{
    if (type.name == "Any") return type.subclass.empty();
    if (type.name == "Callable" && value.get_if<GenericRef>()) return type.subclass.empty();
    if (type.name == "List")
    {
        const auto *list = value.get_if<List>();
        return list && type.subclass.size() <= 1 && (type.subclass.empty() ||
            std::ranges::all_of(list->items, [&](const auto &item) {
                return has_type(item, type.subclass.front());
            }));
    }
    if (!type.subclass.empty()) return false;
    const auto actual = object_type(value);
    static constexpr std::pair<std::string_view, std::string_view> builtins[]{
        {"Nothing", "nothing"}, {"Boolean", "boolean"}, {"Number", "number"},
        {"String", "string"}, {"Symbol", "symbol"}, {"Syntax", "syntax"},
        {"Record", "record"}, {"Tuple", "tuple"}, {"SharedRef", "shared reference"},
        {"UniqueRef", "unique reference"}, {"WeakRef", "weak reference"},
        {"Callable", "callable"}, {"Type", "type"}, {"Environment", "environment"},
        {"Class", "class"}, {"Generic", "generic"}
    };
    for (const auto &[name, kind] : builtins)
        if (type.name == name) return actual == kind;
    return class_named(*class_of(value), type.name);

}

void register_typed_method(const GenericRef &generic, std::vector<Type> types, const Callable &method)
{
    if (types.size() != generic->arity)
        throw std::runtime_error("wrong method arity for " + generic->name);
    auto *methods = generic == addition() ? builtin_addition_methods() : &generic->methods;
    if (!methods) throw std::runtime_error("adding a method to + requires an active program");
    const Type number{"Number", {}};
    if (generic == addition() && types[0] == number && types[1] == number)
        throw std::runtime_error("the numeric + method is built in");
    std::lock_guard lock(method_mutex);
    for (auto &entry : *methods)
    {
        if (entry.types != types) continue;
        entry.implementation = method;
        return;
    }
    methods->push_back({std::move(types), method});
}

bool check_field(const Class &klass, const Object &key, const Object &value)
{
    const auto *name = key.get_if<Symbol>();
    if (!name) return false;
    bool found = false;
    std::vector<const Class *> pending{&klass};
    std::unordered_set<const Class *> visited;
    while (!pending.empty())
    {
        const auto *current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (current->fields)
        {
            const auto &fields = *current->fields;
            const auto entry = std::ranges::find(fields, *name, &FieldSpec::name);
            if (entry != fields.end())
            {
                found = true;
                if (entry->annotation && !has_type(value, *entry->annotation))
                    throw std::runtime_error("field " + name->name + " expects " +
                                             type_text(*entry->annotation));
            }
        }
        for (const auto &base : current->capabilities) pending.push_back(base.get());
    }
    return found;
}

std::optional<Callable> find_method(const Class &klass, const GenericRef &generic)
{
    std::lock_guard lock(method_mutex);
    std::vector<const Class *> pending{&klass};
    std::unordered_set<const Class *> visited;
    while (!pending.empty())
    {
        const auto *current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        if (const auto method = current->methods.find(generic); method != current->methods.end())
            return method->second;
        for (auto it = current->capabilities.rbegin(); it != current->capabilities.rend(); ++it)
            pending.push_back(it->get());
    }
    return std::nullopt;
}

bool supports_generic(const Object &value, const GenericRef &generic)
{
    if (find_method(*class_of(value), generic)) return true;
    const auto *methods = generic == addition() ? builtin_addition_methods() : &generic->methods;
    if (!methods) return false;
    std::lock_guard lock(method_mutex);
    return std::ranges::any_of(*methods, [&](const auto &method) {
        return !method.types.empty() && has_type(value, method.types.front());
    });
}

Object dispatch(const GenericRef &generic, std::vector<Object> args)
{
    if (args.size() != generic->arity)
        throw std::runtime_error("wrong argument count for " + generic->name);

    const auto *methods = generic == addition() ? builtin_addition_methods() : &generic->methods;
    const bool numeric_addition = generic == addition() &&
        args[0].get_if<Number>() && args[1].get_if<Number>();
    std::optional<Callable> selected;
    bool has_typed_methods = false;
    if (methods && !numeric_addition)
    {
        std::lock_guard lock(method_mutex);
        has_typed_methods = !methods->empty();
        std::vector<const TypedMethod *> applicable;
        for (const auto &method : *methods)
        {
            bool matches = true;
            for (std::size_t i = 0; i < args.size(); ++i)
                if (!has_type(args[i], method.types[i])) { matches = false; break; }
            if (matches) applicable.push_back(&method);
        }
        for (const auto *candidate : applicable)
        {
            if (std::ranges::any_of(applicable, [&](const auto *other) {
                return dominates(*other, *candidate, args);
            })) continue;
            if (selected) throw std::runtime_error("ambiguous methods for " + generic->name);
            selected = candidate->implementation;
        }
    }
    if (selected) return (*selected->value)(std::move(args));

    const auto klass = class_of(args.front());
    if (const auto method = find_method(*klass, generic))
        return (*method->value)(std::move(args));
    if (has_typed_methods)
    {
        std::string message = "no applicable method for " + generic->name + " on (";
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (i) message += ", ";
            message += class_of(args[i])->name;
        }
        throw std::runtime_error(message + ")");
    }
    throw std::runtime_error("no method for " + generic->name + " on class " + klass->name);
}
}
