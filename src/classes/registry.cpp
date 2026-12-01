#include "detail.hpp"

namespace maindo
{
using namespace class_detail;

namespace
{
// The classes of built-in values, by name. Int and Real share Number's capabilities.
const std::unordered_map<std::string_view, ClassRef> &builtin_classes()
{
    static const auto classes = []
    {
        std::unordered_map<std::string_view, ClassRef> result;
        for (const auto name : {"nothing", "boolean", "char", "String", "symbol", "syntax", "List",
                                "record", "tuple", "reference", "shared-reference", "unique-reference",
                                "weak-reference", "callable", "type", "environment", "class", "generic"})
            result.emplace(name, std::make_shared<const Class>(Class{name, {}, {}}));

        std::vector<ClassRef> numeric_capabilities;
        for (const auto name : {"Additive", "Subtractive", "Multiplicative", "Divisible", "Algebraic",
                                "Ordered", "Equatable", "Remainder", "FloorDivisible", "Exponentiable"})
            numeric_capabilities.push_back(std::make_shared<const Class>(Class{name, {}, {}}));
        auto number = std::make_shared<const Class>(Class{"Number", std::move(numeric_capabilities), {}});
        result.emplace("Int", std::make_shared<const Class>(Class{"Int", {number}, {}}));
        result.emplace("Real", std::make_shared<const Class>(Class{"Real", {number}, {}}));
        result.emplace("Number", std::move(number));
        return result;
    }();
    return classes;
}
}

bool builtin_type(std::string_view name)
{
    return std::ranges::find(builtin_types, name, &std::pair<std::string_view, std::string_view>::first) !=
        std::end(builtin_types);
}

ClassRef builtin_class(std::string_view name)
{
    const auto found = builtin_classes().find(name);
    return found == builtin_classes().end() ? ClassRef{} : found->second;
}

const TypeScope &runtime_types()
{
    struct Registry final : TypeScope
    {
        const Type *named_type(std::string_view name) const override { return maindo::named_type(name); }
        ClassRef declared_class(std::string_view name) const override { return maindo::declared_class(name); }
    };
    static const Registry registry;
    return registry;
}

ClassRef class_of(const Object &value)
{
    if (const auto *instance = value.get_if<Struct>()) return instance->klass;
    const auto &classes = builtin_classes();
    if (value.get_if<String>()) return classes.at("String");
    if (value.get_if<List>()) return classes.at("List");
    if (value.get_if<Int>()) return classes.at("Int");
    if (value.get_if<Real>()) return classes.at("Real");
    if (value.get_if<SharedRef>()) return classes.at("shared-reference");
    if (value.get_if<UniqueRef>()) return classes.at("unique-reference");
    if (value.get_if<WeakRef>()) return classes.at("weak-reference");
    return classes.at(object_type(value));
}

namespace class_detail
{
Type value_type(const Object &value)
{
    if (const auto *instance = value.get_if<Struct>()) return {instance->klass->name, {}};
    if (const auto *symbol = value.get_if<Symbol>(); symbol && is_symbol_type({symbol->name, {}}))
        return {symbol->name, {}};
    if (const auto *type = value.get_if<Type>()) return {"Type", {*type}};
    if (value.get_if<String>()) return {"NativeString", {}};
    if (value.get_if<Int>()) return {"Int", {}};
    if (value.get_if<Real>()) return {"Real", {}};
    const auto kind = object_type(value);
    return {std::string(std::ranges::find(builtin_types, kind,
                                          &std::pair<std::string_view, std::string_view>::second)->first), {}};
}

const Class *named_ancestor(const Class &klass, std::string_view name)
{
    if (klass.name == name) return &klass;
    for (const auto &base : klass.capabilities)
        if (const auto *found = named_ancestor(*base, name)) return found;
    return nullptr;
}
}

namespace
{
Type list_class_expression(const List &list, Type (*describe)(const Object &))
{
    std::vector<Type> members;
    members.reserve(list.items.size());
    for (const auto &item : list.items) members.push_back(describe(item));
    std::ranges::sort(members, {}, [](const Type &type) { return type_text(type); });
    members.erase(std::unique(members.begin(), members.end()), members.end());
    if (members.empty()) return {"List", {{"Never", {}}}};
    if (members.size() == 1) return {"List", std::move(members)};
    return {"List", {{"Union", std::move(members)}}};
}
}

ClassRef class_from_expression(const Type &expression)
{
    if (expression.subclass.empty())
    {
        if (auto klass = declared_class(expression.name)) return klass;
        if (auto klass = builtin_class(expression.name)) return klass;
    }
    std::vector<ClassRef> bases;
    if (!expression.subclass.empty())
        if (auto base = builtin_class(expression.name)) bases.push_back(std::move(base));
    Class klass{type_text(expression), std::move(bases), {}};
    klass.expression = expression;
    return std::make_shared<const Class>(std::move(klass));
}

Type type_of_value(const Object &value)
{
    if (const auto *list = value.get_if<List>()) return list_class_expression(*list, type_of_value);
    if (const auto *record = value.get_if<Record>(); record && !record->namespace_record)
    {
        Type fields{"Record", {}};
        for (const auto &[key, field] : record->values)
        {
            const auto *name = key.get_if<Symbol>();
            if (!name) return {"Record", {}};
            fields.subclass.push_back({"." + name->name, {type_of_value(field)}});
        }
        if (fields.subclass.empty()) return {"Record", {}};
        std::ranges::sort(fields.subclass, {}, &Type::name);
        return fields;
    }
    if (const auto *shared = value.get_if<SharedRef>(); shared && shared->value)
        return {"SharedRef", {type_of_value(*shared->value->snapshot())}};
    if (const auto *unique = value.get_if<UniqueRef>(); unique && unique->value)
        return {"UniqueRef", {type_of_value(*unique->value)}};
    if (value.get_if<Symbol>()) return {"Symbol", {}};
    if (value.get_if<Record>() || value.get_if<BorrowedRef>() || value.get_if<WeakRef>()) return {"Object", {}};
    return value_type(value);
}

Type replace_self(Type type, const Type &self)
{
    if (type.name == "Self") return self;
    for (auto &argument : type.subclass) argument = replace_self(std::move(argument), self);
    return type;
}

const FieldSpec *find_field(const Class &klass, std::string_view name)
{
    if (klass.fields)
        if (const auto found = std::ranges::find(*klass.fields, name, [](const FieldSpec &field) {
                return std::string_view(field.name.name);
            }); found != klass.fields->end())
            return &*found;
    for (const auto &base : klass.capabilities)
        if (const auto *found = find_field(*base, name)) return found;
    return nullptr;
}

bool has_fields(const Class &klass)
{
    return (klass.fields && !klass.fields->empty()) ||
        std::ranges::any_of(klass.capabilities, [](const auto &base) { return has_fields(*base); });
}

bool declares_field(const Class &klass, const Object &key)
{
    const auto *name = key.get_if<Symbol>();
    return name && find_field(klass, name->name);
}
}
