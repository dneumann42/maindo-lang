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
    {"Nothing", "nothing"}, {"Boolean", "boolean"}, {"Char", "char"}, {"String", "string"},
    {"Symbol", "symbol"}, {"Syntax", "syntax"}, {"List", "list"}, {"Record", "record"},
    {"Tuple", "tuple"}, {"Ref", "reference"}, {"SharedRef", "shared reference"},
    {"UniqueRef", "unique reference"}, {"WeakRef", "weak reference"}, {"Callable", "callable"},
    {"Type", "type"}, {"Environment", "environment"}, {"Class", "class"}, {"Generic", "generic"},
    {"Any", {}}, {"Never", {}}, {"Self", {}}, {"Int", {}}, {"Real", {}}, {"Number", {}},
    {"Function", {}}, {"Union", {}}, {"Intersection", {}}};

// The classes of built-in values, by name. Int and Real share Number's capabilities.
const std::unordered_map<std::string_view, ClassRef> &builtin_classes()
{
    static const auto classes = []
    {
        std::unordered_map<std::string_view, ClassRef> result;
        for (const auto name : {"nothing", "boolean", "char", "string", "symbol", "syntax", "list",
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
    std::optional<Type> self;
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
    if (value.get_if<Int>()) return {"Int", {}};
    if (value.get_if<Real>()) return {"Real", {}};
    const auto kind = object_type(value);
    return {std::string(std::ranges::find(builtin_types, kind,
                                          &std::pair<std::string_view, std::string_view>::second)->first), {}};
}

}

Type replace_self(Type type, const Type &self)
{
    if (type.name == "Self") return self;
    for (auto &argument : type.subclass) argument = replace_self(std::move(argument), self);
    return type;
}

namespace
{

bool matches_contract(const Object &value, const Type &type, const std::optional<Type> &self)
{
    if (type.name == "Self") return !self || has_type(value, *self);
    if (!self || type.subclass.empty()) return has_type(value, type);
    return has_type(value, replace_self(type, *self));
}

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
            if (value && (!parameter || parameter->name == "Self" || parameter->name == "Any"))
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
                const Type domain = parameter && parameter->name != "Any"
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

void register_method(const Class &klass, const GenericRef &generic, const Callable &method)
{
    if (!klass.extensible)
        throw std::runtime_error("cannot add methods to built-in class " + klass.name);
    std::unique_lock lock(method_mutex);
    klass.methods.insert_or_assign(generic, method);
    invalidate_dispatch_cache();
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

bool is_subtype(const Type &actual, const Type &expected, const TypeScope &scope)
{
    const auto subtype = [&](const Type &left, const Type &right) { return is_subtype(left, right, scope); };
    if (actual == expected || actual.name == "Never" || expected.name == "Any") return true;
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
    if (actual.name == expected.name)
    {
        if (expected.subclass.empty()) return true;
        if (actual.subclass.size() != expected.subclass.size()) return false;
        if (is_reference_type(actual.name)) return false;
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
    const auto source = actual.subclass.empty() ? scope.class_named(actual.name) : ClassRef{};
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
        if (has_fields(*target) && !(scope.open_records && actual.name == "Record"))
        {
            if (!source) return false;
            for (const auto &field : *target->fields)
            {
                const auto *found = find_field(*source, field.name.name);
                if (!found || (field.annotation && (!found->annotation ||
                    !subtype(*found->annotation, *field.annotation)))) return false;
            }
        }
        return std::ranges::all_of(target->requirements, [&](const auto &generic) {
            return conforms(actual, generic, scope);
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
    if (type.name == "Any" || type.name == "?") return type.subclass.empty();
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
            case BuiltinCheck::String: return value.get_if<String>();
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
                auto known = *callable->signature;
                if (known.subclass.size() != type.subclass.size()) return false;
                for (std::size_t i = 0; i < known.subclass.size(); ++i)
                    if (known.subclass[i].name == "?") known.subclass[i] = type.subclass[i];
                return is_subtype(known, type);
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
            auto binding = ref->binding.lock();
            return binding && !binding->moved &&
                (!binding->annotation || *binding->annotation == element) &&
                has_type(binding->value, element);
        }
        if (type.name == "SharedRef")
        {
            const auto *ref = value.get_if<SharedRef>();
            if (!ref || !ref->value) return false;
            ++unstable_checks;
            return has_type(*ref->value, element);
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
        return !owner || has_type(*owner, element);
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
        return record && (type.subclass.empty() || (type.subclass.size() == 2 &&
            std::ranges::all_of(record->values, [&](const auto &entry) {
                return has_type(entry.first, type.subclass[0]) && has_type(entry.second, type.subclass[1]);
            })));
    }
    if (!type.subclass.empty()) return false;
    if (is_number(value) && named_ancestor(*class_of(value), type.name)) return true;
    if (const auto klass = declared_class(type.name))
    {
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
    for (const auto &[name, kind] : builtin_types)
        if (type.name == name) return object_type(value) == kind;
    return named_ancestor(*class_of(value), type.name);
}

bool matches_native_binary(const GenericRef &generic, NativeProcedure expected, bool comparison)
{
    static const Type numeric{"Number", {}};
    static const Type arithmetic{"Function", {{"Self", {}}, {"Any", {}}, {"Any", {}}}};
    static const Type comparison_type{"Function", {{"Self", {}}, {"Any", {}}, {"Boolean", {}}}};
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
    static const std::vector<Type> parameters{{"Callable", {}}, {"Number", {}}};
    const MethodReadLock lock;
    const auto &methods = (*generic)->methods;
    if ((*generic)->signature != signature || methods.size() != 1 ||
        methods.front().types != parameters) return false;
    const auto &source = methods.front().implementation.source;
    // The implicit widget measurer is equivalent to this forwarding method.
    return source && !source->captures &&
        source->expression == "(lambda callback Callable width Number -> Extent {(callback width)})";
}

void register_typed_method(const GenericRef &generic, std::vector<Type> types, const Callable &method)
{
    if (types.size() != generic->arity)
        throw std::runtime_error("wrong method arity for " + generic->name);
    auto &methods = generic->methods;
    std::unique_lock lock(method_mutex);
    for (auto &entry : methods)
    {
        if (entry.types != types) continue;
        entry.implementation = method;
        invalidate_dispatch_cache();
        return;
    }
    methods.push_back({std::move(types), method});
    invalidate_dispatch_cache();
}

bool check_field(const Class &klass, const Object &key, const Object &value)
{
    const auto *name = key.get_if<Symbol>();
    if (!name) return false;
    const auto check_own_field = [&](const Class &current) {
        if (!current.fields) return false;
        const auto &fields = *current.fields;
        const auto entry = std::ranges::find(fields, *name, &FieldSpec::name);
        if (entry == fields.end()) return false;
        if (entry->annotation && !has_type(value, *entry->annotation))
            throw std::runtime_error("field " + name->name + " expects " +
                                     type_text(*entry->annotation));
        return true;
    };
    if (klass.capabilities.empty()) return check_own_field(klass);
    bool found = false;
    std::vector<const Class *> pending{&klass};
    std::unordered_set<const Class *> visited;
    while (!pending.empty())
    {
        const auto *current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second) continue;
        found |= check_own_field(*current);
        for (const auto &base : current->capabilities) pending.push_back(base.get());
    }
    return found;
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
        if (candidate && cached.native == candidate)
            return {{}, cached.self, true};
        if (auto implementation = cached.implementation.lock())
            return {Callable{std::move(implementation), {}, {}, cached.native}, cached.self};
    }

    const bool enforce = generic->signature.has_value();
    std::optional<Type> self;
    if (enforce)
        self = self_binding(*generic->signature, args.size(), [&](std::size_t i) { return value_type(args[i]); });
    const auto check_arguments = [&] {
        for (std::size_t i = 0; i < args.size(); ++i)
            if (!matches_contract(args[i], generic->signature->subclass[i], self))
                throw std::runtime_error("argument violates generic signature for " + generic->name);
    };
    // A symbol's singleton type can be narrower than the selected method's Self domain.
    const bool symbol_self = self && is_symbol_type(*self);
    if (enforce && !symbol_self) check_arguments();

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
            const auto unconstrained = [](const Type &type) {
                return type.subclass.empty() && (type.name == "Any" || type.name == "?");
            };
            // A sole unconditional method is also independent of value shape.
            const bool universal = !shape && methods.size() == 1 &&
                std::ranges::all_of(winner->types, unconstrained) &&
                (!enforce || std::ranges::all_of(
                    std::span(generic->signature->subclass).first(args.size()), unconstrained));
            if ((shape && !symbol_self) || universal)
                cached = {generic, generation, shape, selected->value, selected->native, self};
            if (symbol_self)
                for (std::size_t i = 0; i < args.size(); ++i)
                    if (generic->signature->subclass[i] == Type{"Self", {}} &&
                        is_subtype(winner->types[i], Type{"Symbol", {}}))
                    {
                        self = winner->types[i];
                        break;
                    }
        }
    }
    if (!selected && !args.empty()) selected = find_method(*class_of(args.front()), generic);
    if (enforce && symbol_self) check_arguments();
    if (selected)
    {
        if (candidate && selected->native == candidate) return {{}, std::move(self), true};
        return {std::move(*selected), std::move(self)};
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

void check_dispatch_result(const GenericRef &generic, const std::optional<Type> &self,
                           const Object &result)
{
    if (!generic->signature) return;
    const auto &type = generic->signature->subclass.back();
    if (!matches_contract(result, type, self))
        throw std::runtime_error("result violates generic signature for " + generic->name);
}

Object dispatch(const GenericRef &generic, std::vector<Object> args)
{
    auto target = prepare_dispatch(generic, args);
    auto result = (*target.implementation.value)(std::move(args));
    check_dispatch_result(generic, target.self, result);
    return result;
}

}
