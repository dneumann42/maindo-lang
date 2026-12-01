#include "eval_internal.hpp"
#include "runtime.hpp"

#include <atomic>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_set>

namespace maindo
{
namespace
{
// The built-in type names, each with the kind of value it holds when that is one kind.
constexpr std::pair<std::string_view, std::string_view> builtin_types[]{
    {"Nothing", "nothing"}, {"Boolean", "boolean"}, {"Char", "char"}, {"NativeString", "string"},
    {"Symbol", "symbol"}, {"Syntax", "syntax"}, {"List", "list"}, {"Record", "record"},
    {"Tuple", "tuple"}, {"Ref", "reference"}, {"SharedRef", "shared reference"},
    {"UniqueRef", "unique reference"}, {"WeakRef", "weak reference"}, {"Callable", "callable"},
    {"Type", "type"}, {"Environment", "environment"}, {"Class", "class"}, {"Generic", "generic"},
    {"Object", {}}, {"Never", {}}, {"Self", {}}, {"Int", {}}, {"Real", {}}, {"Number", {}},
    {"Function", {}}, {"Union", {}}, {"Intersection", {}}};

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

namespace
{
std::shared_mutex method_mutex;

// Type and capability checks can resolve other methods recursively. Hold
// one shared lock for the entire lookup so every nested read sees stable tables.
class MethodReadLock
{
public:
    MethodReadLock()
    {
        if (depth == 0) lock = std::shared_lock(method_mutex);
        ++depth;
    }

    ~MethodReadLock() { --depth; }

private:
    static inline thread_local unsigned depth = 0;
    std::shared_lock<std::shared_mutex> lock;
};
std::atomic<std::uint64_t> dispatch_generation{1};
thread_local std::uint64_t unstable_checks;

struct DispatchCacheEntry
{
    std::weak_ptr<const Generic> generic;
    std::uint64_t generation = 0;
    std::uint32_t shape = 0;
    std::weak_ptr<const std::function<Object(std::vector<Object>)>> implementation;
    NativeProcedure native = nullptr;
    std::weak_ptr<runtime_detail::ModuleState> program;
};

// These scalar variants have no value-dependent type membership. Symbols,
// collections, structs, and references can match based on their contents.
std::uint32_t scalar_shape(const std::vector<Object> &args)
{
    if (args.size() > 8) return 0;
    std::uint32_t shape = 1;
    for (const auto &arg : args)
    {
        unsigned kind;
        if (arg.get_if<Int>()) kind = 0;
        else if (arg.get_if<Real>()) kind = 1;
        else if (arg.get_if<String>()) kind = 2;
        else if (arg.get_if<Char>()) kind = 3;
        else if (arg.get_if<Boolean>()) kind = 4;
        else if (arg.get_if<Nothing>()) kind = 5;
        else return 0;
        shape = (shape << 3) | kind;
    }
    return shape;
}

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

namespace
{

bool conforms(const Type &actual, const GenericRef &generic, const TypeScope &scope,
              const Object *value = nullptr)
{
    ++unstable_checks;
    if (value && find_method(*class_of(*value), generic)) return true;
    const auto &methods = generic->methods;
    const MethodReadLock lock;
    return std::ranges::any_of(methods, [&](const auto &method) {
        for (std::size_t i = 0; i < method.types.size(); ++i)
        {
            const Type *parameter = generic->signature ? &generic->signature->subclass[i] : nullptr;
            if (value && (!parameter || parameter->name == "Self" || parameter->name == "Object"))
            {
                if (!has_type(*value, method.types[i])) return false;
            }
            else if (parameter && parameter->name == "Type" && self_parameter(*parameter) &&
                     is_symbol_type(actual, scope) && method.types[i].name == "Type" &&
                     method.types[i].subclass.size() == 1)
            {
                if (!is_subtype(actual, method.types[i].subclass.front(), scope)) return false;
            }
            else
            {
                const Type domain = parameter && parameter->name != "Object"
                    ? replace_self(*parameter, actual) : actual;
                if (!is_subtype(domain, method.types[i], scope)) return false;
            }
        }
        return true;
    });
}
}

void invalidate_dispatch_cache()
{
    dispatch_generation.fetch_add(1, std::memory_order_release);
}

namespace
{
template<class Target, class Entry, class Add, class Seed, class Matches>
void update_reload_methods(const Target &target, Entry entry, Add add, Seed seed, Matches matches)
{
    const auto owner = reload_registration_owner();
    auto &versions = target->reload_methods;
    const auto journal = [&] {
        if (reload_transaction_active())
            record_reload_undo([target, previous = target->methods, versions]() mutable {
                std::unique_lock lock(method_mutex);
                target->methods.swap(previous);
                target->reload_methods.swap(versions);
            });
    };
    journal();
    if (!owner.empty() || !versions.empty())
    {
        if (versions.empty()) seed(versions, target->methods);
        if (!owner.empty() && std::ranges::none_of(versions, [&](const auto &candidate) {
            return candidate.first == owner;
        }))
            record_reload_removal([target, name = std::string(owner), add] {
                std::unique_lock lock(method_mutex);
                record_reload_undo([target, previous = target->methods,
                                    versions = target->reload_methods]() mutable {
                    std::unique_lock lock(method_mutex);
                    target->methods.swap(previous);
                    target->reload_methods.swap(versions);
                });
                std::erase_if(target->reload_methods, [&](const auto &candidate) {
                    return candidate.first == name;
                });
                target->methods.clear();
                for (const auto &candidate : target->reload_methods) add(target->methods, candidate.second);
                invalidate_dispatch_cache();
            });
        std::erase_if(versions, [&](const auto &candidate) {
            return candidate.first == owner && matches(candidate.second, entry);
        });
        versions.emplace_back(owner, entry);
    }
    add(target->methods, entry);
    invalidate_dispatch_cache();
}
}

std::recursive_mutex &method_mutation_mutex()
{
    static std::recursive_mutex mutex;
    return mutex;
}

void register_method(const ClassRef &target, const GenericRef &generic, const Callable &method)
{
    if (!target->extensible)
        throw std::runtime_error("cannot add methods to built-in class " + target->name);
    std::lock_guard mutation(method_mutation_mutex());
    std::unique_lock lock(method_mutex);
    update_reload_methods(target, std::pair{generic, method},
        [](auto &effective, const auto &entry) { effective.insert_or_assign(entry.first, entry.second); },
        [](auto &versions, const auto &effective) {
            for (const auto &entry : effective) versions.emplace_back("", entry);
        },
        [](const auto &left, const auto &right) { return left.first == right.first; });
}

namespace
{
const Class *named_ancestor(const Class &klass, std::string_view name)
{
    if (klass.name == name) return &klass;
    for (const auto &base : klass.capabilities)
        if (const auto *found = named_ancestor(*base, name)) return found;
    return nullptr;
}

bool narrower(const Type &left, const Type &right, const Object &argument)
{
    // Both specializers match here. Prefer a struct's own type over the
    // record view of its fields, even when the struct has no fields.
    if (const auto *instance = argument.get_if<Struct>())
    {
        const Type own{instance->klass->name, {}};
        if (left == own && right.name == "Record") return true;
        if (right == own && left.name == "Record") return false;
    }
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
    return specializer && named_ancestor(*specializer, right.name);
}
}

bool is_symbol_type(const Type &type, const TypeScope &scope)
{
    if (!type.subclass.empty()) return false;
    const auto *definition = scope.named_type(type.name);
    return definition && (*definition == Type{"Symbol", {}} || is_symbol_type(*definition, scope));
}

bool refers_to(const Type &type, std::string_view name, const TypeScope &scope)
{
    std::set<std::string_view> seen;
    const auto visit = [&](const auto &visit, const Type &type) -> bool {
        if (type.name == name) return true;
        if (const auto *definition = scope.named_type(type.name); definition && seen.insert(type.name).second)
            if (visit(visit, *definition)) return true;
        return std::ranges::any_of(type.subclass, [&](const Type &member) { return visit(visit, member); });
    };
    return visit(visit, type);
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

namespace
{
// A record type that lists its fields, as (Record .name String).
bool field_record(const Type &type)
{
    return type.name == "Record" && !type.subclass.empty() && type.subclass.front().name.starts_with('.');
}

// The type of a field of a record type, or of a class or one of its capabilities.
std::optional<Type> field_of(const Type &type, std::string_view name, const ClassRef &klass)
{
    if (field_record(type))
    {
        for (const auto &field : type.subclass)
            if (std::string_view(field.name).substr(1) == name) return field.subclass.front();
        return std::nullopt;
    }
    const auto *found = klass ? find_field(*klass, name) : nullptr;
    if (!found) return std::nullopt;
    return found->annotation.value_or(Type{"Object", {}});
}
}

bool is_subtype(const Type &actual, const Type &expected, const TypeScope &scope)
{
    const auto subtype = [&](const Type &left, const Type &right) { return is_subtype(left, right, scope); };
    if (actual == expected || actual.name == "Never" || (expected.name == "Object" && expected.subclass.empty()))
        return true;
    if (actual == Type{"NativeString", {}} && expected == Type{"String", {}}) return true;
    if (actual.name == "Type" && expected.name == "Type")
        return expected.subclass.empty();
    if (actual.subclass.empty())
        if (const auto *definition = scope.named_type(actual.name))
            if (subtype(*definition, expected)) return true;
    if (expected.subclass.empty() && !is_symbol_type(expected, scope))
        if (const auto *definition = scope.named_type(expected.name))
            return subtype(actual, *definition);
    if (actual.name == "Union")
        return std::ranges::all_of(actual.subclass, [&](const auto &type) { return subtype(type, expected); });
    if (expected.name == "Intersection")
        return std::ranges::all_of(expected.subclass, [&](const auto &type) { return subtype(actual, type); });
    if (actual == Type{"Number", {}} && expected.name == "Union")
        return subtype(Type{"Int", {}}, expected) && subtype(Type{"Real", {}}, expected);
    if (expected.name == "Union")
        return std::ranges::any_of(expected.subclass, [&](const auto &type) { return subtype(actual, type); });
    if (actual.name == "Intersection")
        return std::ranges::any_of(actual.subclass, [&](const auto &type) { return subtype(type, expected); });
    if ((actual.name == "Generic" || actual.name == "Function") && expected.name == "Callable")
        return true;
    if (actual.name.starts_with("$fn") && (expected.name == "Callable" || expected.name == "Function"))
        return scope.closure_subtype(actual, expected);
    // A List or Record type without parameters holds any items.
    if (actual.subclass.empty() && actual.name == expected.name && (actual.name == "List" || actual.name == "Record"))
    {
        static const Type any_list{"List", {{"Object", {}}}};
        return actual.name == "List" && subtype(any_list, expected);
    }
    const auto source = actual.subclass.empty() ? scope.class_named(actual.name) : ClassRef{};
    if (field_record(expected) && (field_record(actual) || (source && has_fields(*source))))
        return std::ranges::all_of(expected.subclass, [&](const Type &field) {
            const auto found = field_of(actual, std::string_view(field.name).substr(1), source);
            return found && subtype(*found, field.subclass.front());
        });
    if (field_record(actual) && expected.name == "Record")
        return expected.subclass.size() != 2 || (subtype(Type{"Symbol", {}}, expected.subclass[0]) &&
            std::ranges::all_of(actual.subclass, [&](const Type &field) {
                return subtype(field.subclass.front(), expected.subclass[1]);
            }));
    if (actual.name == expected.name)
    {
        if (expected.subclass.empty()) return true;
        if (actual.subclass.size() != expected.subclass.size()) return false;
        // A reference reads and writes its type exactly. A List type without
        // parameters is a list of any items.
        if (is_reference_type(actual.name))
        {
            const auto plain = [](const auto &plain, Type type) -> Type {
                if (type.name == "List" && type.subclass.empty()) type.subclass.push_back({"Object", {}});
                for (auto &member : type.subclass) member = plain(plain, std::move(member));
                return type;
            };
            return plain(plain, actual) == plain(plain, expected);
        }
        if (actual.name == "Function")
        {
            for (std::size_t i = 0; i + 1 < actual.subclass.size(); ++i)
                if (!subtype(expected.subclass[i], actual.subclass[i])) return false;
            return subtype(actual.subclass.back(), expected.subclass.back());
        }
        for (std::size_t i = 0; i < actual.subclass.size(); ++i)
            if (!subtype(actual.subclass[i], expected.subclass[i])) return false;
        return true;
    }
    if (!expected.subclass.empty()) return false;
    // A struct with fields is also a record of them.
    if (expected.name == "Record" && source && has_fields(*source)) return true;
    if (const auto target = scope.declared_class(expected.name))
    {
        // A requirement cannot prove itself through a method specialized on that requirement.
        using Query = std::pair<Type, Type>;
        thread_local std::vector<Query> active;
        Query query{actual, expected};
        if (std::ranges::find(active, query) != active.end())
        {
            ++unstable_checks;
            return false;
        }
        active.push_back(query);
        struct Pop { std::vector<Query> &active; ~Pop() { active.pop_back(); } } pop{active};
        if (has_fields(*target))
        {
            if (!source && !field_record(actual)) return false;
            for (const auto &field : *target->fields)
            {
                const auto found = field_of(actual, field.name.name, source);
                if (!found || (field.annotation && !subtype(*found, *field.annotation))) return false;
            }
        }
        return std::ranges::all_of(target->requirements, [&](const auto &generic) {
            return (source && std::ranges::find(source->requirements, generic) != source->requirements.end()) ||
                   conforms(actual, generic, scope);
        });
    }
    return source && named_ancestor(*source, expected.name);
}

namespace
{
// Structural proofs tied to immutable storage survive copies of a value.
// Proofs that inspect live references or capability requirements stay local
// to the current check. Registry changes invalidate the remaining proofs.
struct FieldProof
{
    std::weak_ptr<const void> owner;
    const void *storage = nullptr;
    const Class *type = nullptr;
    std::uint64_t generation = 0;
};
thread_local std::array<FieldProof, 4096> field_proofs;
}

bool has_type(const Object &value, const Type &type)
{
    if (type.name == "Object") return type.subclass.empty();
    if (type.name == "Never") return false;
    if (type.name == "Type" && type.subclass.size() == 1)
    {
        const auto *actual = value.get_if<Type>();
        return actual && *actual == type.subclass.front();
    }
    if (type.subclass.empty())
    {
        const auto check = builtin_check(type.name);
        if (check != BuiltinCheck::None && builtin_check_unshadowed(check))
            switch (check)
            {
            case BuiltinCheck::Int: return value.get_if<Int>();
            case BuiltinCheck::Real: return value.get_if<Real>();
            case BuiltinCheck::Number: return is_number(value);
            case BuiltinCheck::Char: return value.get_if<Char>();
            case BuiltinCheck::Boolean: return value.get_if<Boolean>();
            case BuiltinCheck::Nothing: return value.get_if<Nothing>();
            case BuiltinCheck::List: return value.get_if<List>();
            case BuiltinCheck::Record: return value.get_if<Record>() || value.get_if<Struct>();
            case BuiltinCheck::Symbol: return value.get_if<Symbol>();
            case BuiltinCheck::Callable: return value.get_if<Callable>() || value.get_if<GenericRef>();
            case BuiltinCheck::None: break;
            }
        if (const auto *definition = named_type(type.name))
        {
            if (!is_symbol_type(type)) return has_type(value, *definition);
            const auto *symbol = value.get_if<Symbol>();
            return symbol && is_subtype({symbol->name, {}}, type);
        }
    }
    if (type.name == "Union" || type.name == "Intersection")
    {
        const auto matches = [&](const auto &member) { return has_type(value, member); };
        return type.name == "Union" ? std::ranges::any_of(type.subclass, matches)
                                   : std::ranges::all_of(type.subclass, matches);
    }
    if (type.name == "Callable" && value.get_if<GenericRef>()) return type.subclass.empty();
    if (type.name == "Function")
    {
        if (const auto *callable = value.get_if<Callable>())
            {
                if (!callable->signature) return true;
                return is_subtype(*callable->signature, type);
            }
        if (const auto *generic = value.get_if<GenericRef>())
            return (*generic)->signature && is_subtype(*(*generic)->signature, type);
        return false;
    }
    if (is_reference_type(type.name) && !type.subclass.empty())
    {
        if (type.subclass.size() != 1) return false;
        const auto &element = type.subclass.front();
        if (type.name == "Ref")
        {
            const auto *ref = value.get_if<BorrowedRef>();
            if (!ref) return false;
            ++unstable_checks;
            if (!can_access_borrow(*ref)) return false;
            auto binding = ref->binding.lock();
            return binding && has_type(binding->value, element);
        }
        if (type.name == "SharedRef")
        {
            const auto *ref = value.get_if<SharedRef>();
            if (!ref || !ref->value) return false;
            ++unstable_checks;
            return has_type(*ref->value->snapshot(), element);
        }
        if (type.name == "UniqueRef")
        {
            const auto *ref = value.get_if<UniqueRef>();
            if (!ref || !ref->value) return false;
            ++unstable_checks;
            return has_type(*ref->value, element);
        }
        const auto *ref = value.get_if<WeakRef>();
        if (!ref) return false;
        ++unstable_checks;
        const auto owner = ref->value.lock();
        return !owner || has_type(*owner->snapshot(), element);
    }
    if (type.name == "List")
    {
        const auto *list = value.get_if<List>();
        return list && (type.subclass.empty() || (type.subclass.size() == 1 &&
            std::ranges::all_of(list->items, [&](const auto &item) {
                return has_type(item, type.subclass.front());
            })));
    }
    if (type.name == "Record")
    {
        const auto *record = value.get_if<Record>();
        if (const auto *instance = value.get_if<Struct>()) record = &instance->fields;
        if (record && field_record(type))
            return std::ranges::all_of(type.subclass, [&](const Type &field) {
                const auto found = record->values.find(Symbol{field.name.substr(1)});
                return found != record->values.end() && has_type(found->second, field.subclass.front());
            });
        return record && (type.subclass.empty() || (type.subclass.size() == 2 &&
            std::ranges::all_of(record->values, [&](const auto &entry) {
                return has_type(entry.first, type.subclass[0]) && has_type(entry.second, type.subclass[1]);
            })));
    }
    if (!type.subclass.empty()) return false;
    if (is_number(value) && named_ancestor(*class_of(value), type.name)) return true;
    if (const auto klass = declared_class(type.name))
    {
        if (public_nominal_name(type.name) != type.name)
            if (const auto *instance = value.get_if<Struct>();
                instance && !named_ancestor(*instance->klass, type.name)) return false;
        const Record *record = nullptr;
        const void *storage = nullptr;
        if (klass->fields && !klass->fields->empty())
        {
            if (const auto *instance = value.get_if<Struct>())
            {
                record = &instance->fields;
                storage = instance;
            }
            else
                storage = record = value.get_if<Record>();
            if (!record) return false;
        }

        const auto generation = dispatch_generation.load(std::memory_order_acquire);
        const auto hash = (reinterpret_cast<std::uintptr_t>(storage) >> 4) ^
                          (reinterpret_cast<std::uintptr_t>(klass.get()) >> 4);
        auto &proof = field_proofs[hash % field_proofs.size()];
        if (storage && proof.generation == generation && proof.type == klass.get() &&
            proof.storage == storage && !proof.owner.expired())
            return true;

        using Query = std::pair<const Object *, const Class *>;
        thread_local std::vector<Query> active;
        const Query query{&value, klass.get()};
        if (std::ranges::find(active, query) != active.end())
        {
            ++unstable_checks;
            return false;
        }
        active.push_back(query);
        struct Pop { std::vector<Query> &active; ~Pop() { active.pop_back(); } } pop{active};
        const auto before = unstable_checks;
        if (record)
            for (const auto &field : *klass->fields)
            {
                const auto found = record->values.find(std::string_view(field.name.name));
                if (found == record->values.end() ||
                    (field.annotation && !has_type(found->second, *field.annotation))) return false;
            }
        if (!klass->requirements.empty())
            return std::ranges::all_of(klass->requirements, [&](const auto &generic) {
                return conforms(value_type(value), generic, runtime_types(), &value);
            });
        if (storage && before == unstable_checks)
            proof = {value.record_storage(), storage, klass.get(), generation};
        return true;
    }
    if (type.name == "String") return value.get_if<String>();
    for (const auto &[name, kind] : builtin_types)
        if (type.name == name) return object_type(value) == kind;
    return named_ancestor(*class_of(value), type.name);
}

bool matches_native_binary(const GenericRef &generic, NativeProcedure expected, bool comparison)
{
    static const Type numeric{"Number", {}};
    static const Type arithmetic{"Function", {{"Self", {}}, {"Object", {}}, {"Object", {}}}};
    static const Type comparison_type{"Function", {{"Self", {}}, {"Object", {}}, {"Boolean", {}}}};
    const MethodReadLock lock;
    const auto &methods = generic->methods;
    return expected && generic->signature == (comparison ? comparison_type : arithmetic) &&
        methods.size() == 1 && methods.front().implementation.native == expected &&
        methods.front().types.size() == 2 && methods.front().types[0] == numeric &&
        methods.front().types[1] == numeric;
}

bool native_widget_measure(const Object &value)
{
    const auto *generic = value.get_if<GenericRef>();
    if (!generic) return false;
    static const Type signature{"Function", {{"Self", {}}, {"Number", {}}, {"Extent", {}}}};
    static const std::vector<Type> parameters{{"Function", {{"Number", {}}, {"Extent", {}}}}, {"Number", {}}};
    const MethodReadLock lock;
    const auto &methods = (*generic)->methods;
    if ((*generic)->signature != signature || methods.size() != 1 ||
        methods.front().types != parameters) return false;
    const auto &source = methods.front().implementation.source;
    // The implicit widget measurer is equivalent to this forwarding method.
    return source && !source->captures &&
        source->expression == "(lambda callback (Number -> Extent) width Number -> Extent {(callback width)})";
}

void register_typed_method(const GenericRef &generic, std::vector<Type> types, const Callable &method)
{
    if (types.size() != generic->arity)
        throw std::runtime_error("wrong method arity for " + generic->name);
    std::lock_guard mutation(method_mutation_mutex());
    std::unique_lock lock(method_mutex);
    update_reload_methods(generic, TypedMethod{std::move(types), method},
        [](auto &effective, const TypedMethod &entry) {
            const auto found = std::ranges::find(effective, entry.types, &TypedMethod::types);
            if (found == effective.end()) effective.push_back(entry);
            else found->implementation = entry.implementation;
        },
        [](auto &versions, const auto &effective) {
            for (const auto &entry : effective) versions.emplace_back("", entry);
        },
        [](const TypedMethod &left, const TypedMethod &right) { return left.types == right.types; });
}

bool declares_field(const Class &klass, const Object &key)
{
    const auto *name = key.get_if<Symbol>();
    return name && find_field(klass, name->name);
}

std::optional<Callable> find_method(const Class &klass, const GenericRef &generic)
{
    const MethodReadLock lock;
    if (const auto method = klass.methods.find(generic); method != klass.methods.end())
        return method->second;
    if (klass.capabilities.empty()) return std::nullopt;

    std::vector<const Class *> pending;
    for (auto it = klass.capabilities.rbegin(); it != klass.capabilities.rend(); ++it)
        pending.push_back(it->get());
    std::unordered_set<const Class *> visited{&klass};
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
    const auto &methods = generic->methods;
    const MethodReadLock lock;
    return std::ranges::any_of(methods, [&](const auto &method) {
        return !method.types.empty() && has_type(value, method.types.front());
    });
}

DispatchTarget prepare_dispatch(const GenericRef &generic, const std::vector<Object> &args,
                                NativeProcedure candidate)
{
    if (args.size() != generic->arity)
        throw std::runtime_error("wrong argument count for " + generic->name);

    const auto shape = scalar_shape(args);
    // Invalidation publishes registrations before cached readers can use a
    // choice from the new generation. The weak callable keeps no eval code alive.
    const auto generation = dispatch_generation.load(std::memory_order_acquire);
    thread_local std::array<DispatchCacheEntry, 256> cache;
    auto &cached = cache[(std::hash<const Generic *>{}(generic.get()) / alignof(Generic) +
                          shape * 17) % cache.size()];
    if (cached.generation == generation && cached.shape == shape &&
        !cached.generic.owner_before(generic) && !generic.owner_before(cached.generic))
    {
        if (candidate && cached.native == candidate && can_call_native(cached.program)) return {{}, true};
        if (auto implementation = cached.implementation.lock())
            return {Callable{std::move(implementation), {}, {}, cached.native, cached.program}};
    }

    std::optional<Callable> selected;
    bool has_typed_methods = false;
    {
        const MethodReadLock lock;
        const auto &methods = generic->methods;
        has_typed_methods = !methods.empty();
        const TypedMethod *winner = nullptr;
        std::vector<const TypedMethod *> applicable;
        for (const auto &method : methods)
        {
            if (!std::ranges::equal(args, method.types, has_type)) continue;
            if (!winner) winner = &method;
            else
            {
                if (applicable.empty()) applicable.push_back(winner);
                applicable.push_back(&method);
            }
        }
        if (!applicable.empty())
        {
            bool ambiguous = false;
            winner = most_specific(applicable, [&](std::size_t i, const Type &left, const Type &right) {
                return narrower(left, right, args[i]);
            }, ambiguous);
            if (ambiguous) throw std::runtime_error("ambiguous methods for " + generic->name);
        }
        if (winner)
        {
            selected = winner->implementation;
            // A sole unconditional method is also independent of value shape.
            const bool universal = !shape && methods.size() == 1 &&
                std::ranges::all_of(winner->types, [](const Type &type) { return type == Type{"Object", {}}; });
            if (shape || universal) cached = {generic, generation, shape, selected->value, selected->native, selected->program};
        }
    }
    if (!selected && !args.empty()) selected = find_method(*class_of(args.front()), generic);
    if (selected)
    {
        if (candidate && selected->native == candidate && can_call_native(selected->program)) return {{}, true};
        return {std::move(*selected)};
    }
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
    throw std::runtime_error("no method for " + generic->name +
                             (args.empty() ? "" : " on class " + class_of(args.front())->name));
}

Object dispatch(const GenericRef &generic, std::vector<Object> args)
{
    return (*prepare_dispatch(generic, args).implementation.value)(std::move(args));
}

}
