#include "detail.hpp"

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
}
