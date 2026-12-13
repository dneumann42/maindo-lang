#include "detail.hpp"

#include <set>

namespace owl
{
using namespace class_detail;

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

thread_local std::uint64_t assumed_subtypes;

std::uint64_t subtype_assumptions() { return assumed_subtypes; }

namespace
{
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
    if (field_record(expected) && (field_record(actual) || (source && is_record_class(*source))))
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
    // A record class guarantees that its values are records.
    if (expected.name == "Record" && source && is_record_class(*source)) return true;
    if (const auto target = scope.declared_class(expected.name))
    {
        // A field of a recursive class may hold the class again: that query
        // holds unless another field fails. A requirement cannot prove itself
        // through a method specialized on that requirement.
        struct Query
        {
            Type actual, expected;
            bool fields;
        };
        thread_local std::vector<Query> active;
        if (const auto cycle = std::ranges::find_if(active, [&](const Query &query) {
                return query.actual == actual && query.expected == expected;
            });
            cycle != active.end())
        {
            ++unstable_checks;
            ++assumed_subtypes;
            return cycle->fields;
        }
        active.push_back({actual, expected, true});
        struct Pop { std::vector<Query> &active; ~Pop() { active.pop_back(); } } pop{active};
        if (is_record_class(*target))
        {
            if (!(source && is_record_class(*source)) && actual.name != "Record") return false;
            for (const auto &field : *target->fields)
            {
                const auto found = field_of(actual, field.name.name, source);
                if (!found || (field.annotation && !subtype(*found, *field.annotation))) return false;
            }
        }
        active.back().fields = false;
        return std::ranges::all_of(target->requirements, [&](const auto &generic) {
            return (source && std::ranges::find(source->requirements, generic) != source->requirements.end()) ||
                   conforms(actual, generic, scope);
        });
    }
    return source && named_ancestor(*source, expected.name);
}
}
