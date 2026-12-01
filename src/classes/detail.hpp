#pragma once

#include "../runtime.hpp"

namespace maindo::class_detail
{
// Built-in type names and the value kinds they recognize directly.
inline constexpr std::pair<std::string_view, std::string_view> builtin_types[]{
    {"Nothing", "nothing"}, {"Boolean", "boolean"}, {"Char", "char"}, {"NativeString", "string"},
    {"Symbol", "symbol"}, {"Syntax", "syntax"}, {"List", "list"}, {"Record", "record"},
    {"Tuple", "tuple"}, {"Ref", "reference"}, {"SharedRef", "shared reference"},
    {"UniqueRef", "unique reference"}, {"WeakRef", "weak reference"}, {"Callable", "callable"},
    {"Type", "type"}, {"Environment", "environment"}, {"Class", "class"}, {"Generic", "generic"},
    {"Object", {}}, {"Never", {}}, {"Self", {}}, {"Int", {}}, {"Real", {}}, {"Number", {}},
    {"Function", {}}, {"Union", {}}, {"Intersection", {}}};

const Class *named_ancestor(const Class &klass, std::string_view name);
Type value_type(const Object &value);
// A record type that lists its fields, as (Record .name String).
inline bool field_record(const Type &type)
{
    return type.name == "Record" && !type.subclass.empty() && type.subclass.front().name.starts_with('.');
}

bool conforms(const Type &actual, const GenericRef &generic, const TypeScope &scope,
              const Object *value = nullptr);

extern thread_local std::uint64_t unstable_checks;
std::uint64_t current_dispatch_generation();
}
