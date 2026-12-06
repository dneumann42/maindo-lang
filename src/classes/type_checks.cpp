#include "detail.hpp"
#include "methods.hpp"

namespace maindo
{
namespace class_detail
{
thread_local std::uint64_t unstable_checks;
}

using namespace class_detail;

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

namespace
{
// Whether has_type(value, type) depends only on the runtime class of value.
// Mirrors the branches of has_type above; anything that inspects a value's
// contents (structural fields, elements, borrows, callable signatures) or
// resolves a name through a mutable alias chain is not class-determined.
bool class_determined(const Type &type, std::vector<std::string_view> &resolving)
{
    if (type.name == "Object") return type.subclass.empty();
    if (type.name == "Never") return true;
    if (!type.subclass.empty())
    {
        if (type.name == "Union" || type.name == "Intersection")
            return std::ranges::all_of(type.subclass, [&](const auto &member) {
                return class_determined(member, resolving);
            });
        return false;
    }
    // A bare built-in value kind, decided by the value's object kind alone.
    // Type and Symbol match on their contents, so they keep their branches.
    for (const auto &[name, kind] : builtin_types)
        if (type.name == name)
            return !kind.empty() && type.name != "Type" && type.name != "Symbol";
    const auto check = builtin_check(type.name);
    if (check == BuiltinCheck::Int || check == BuiltinCheck::Real || check == BuiltinCheck::Number ||
        check == BuiltinCheck::Char || check == BuiltinCheck::Boolean || check == BuiltinCheck::Nothing)
        return builtin_check_unshadowed(check);
    if (type.name == "List" || type.name == "Record" || type.name == "Function" ||
        type.name == "Callable" || type.name == "Type" || type.name == "Symbol" ||
        is_reference_type(type.name))
        return true;  // Parameterless containers accept by value kind only.
    // A parameterized structural requirement is decided by the checker, not
    // by the value's class.
    if (type.name.starts_with('$') || type.name.starts_with('.')) return false;
    if (std::ranges::find(resolving, type.name) != resolving.end()) return false;
    if (const auto *definition = named_type(type.name))
    {
        resolving.push_back(type.name);
        const bool stable = class_determined(*definition, resolving);
        resolving.pop_back();
        return stable;
    }
    const auto klass = declared_class(type.name);
    if (!klass) return false;
    // Struct values match their own classes by identity; plain records never
    // reach the class fast path (the call site excludes them) and every other
    // value kind fails on its kind. Capability requirements instead resolve
    // other generics' methods, whose checks can inspect a struct's fields.
    if (!klass->requirements.empty()) return false;
    for (const auto &capability : klass->capabilities)
    {
        if (is_symbol_type({capability->name, {}}, runtime_types())) return false;
        if (std::ranges::find(resolving, capability->name) == resolving.end())
        {
            resolving.push_back(capability->name);
            const bool stable = class_determined({capability->name, {}}, resolving);
            resolving.pop_back();
            if (!stable) return false;
        }
    }
    return true;
}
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
            return callable->signature ? is_subtype(*callable->signature, type) : type.subclass.empty();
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
    if (const auto *instance = value.get_if<Struct>(); instance && named_ancestor(*instance->klass, type.name))
        // A struct is an instance of its own class and its declared
        // capabilities by identity; its field annotations were established
        // when it was constructed.
        return true;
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

        const auto generation = current_dispatch_generation();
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

bool class_detail::generic_class_stable(const GenericRef &generic)
{
    const auto generation = current_dispatch_generation();
    auto &cache = generic->class_stability;
    const auto flags = cache.flags.load(std::memory_order_relaxed);
    if (cache.generation.load(std::memory_order_relaxed) == generation && (flags & 1u))
        return (flags & 2u) != 0;
    bool stable = true;
    {
        const MethodReadLock lock;
        for (const auto &method : generic->methods)
            for (const auto &type : method.types)
            {
                std::vector<std::string_view> resolving;
                // A Self specializer is replaced by the value's own type and
                // Object accepts by class, so neither inspects the value.
                if (type.name != "Self" && !class_determined(type, resolving)) stable = false;
                if (!stable) break;
            }
    }
    if (getenv("MAINDO_DISPATCH_DEBUG"))
        fprintf(stderr, "[dispatch] %s: %s\n", generic->name.c_str(), stable ? "stable" : "unstable");
    cache.generation.store(generation, std::memory_order_relaxed);
    cache.flags.store(1u | (stable ? 2u : 0u), std::memory_order_relaxed);
    return stable;
}
}
