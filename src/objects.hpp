#pragma once

#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

struct Environment;
struct Object;
struct Record;

struct Number
{
    double value{0.0};

    bool operator==(const Number &other) const
    {
        return value == other.value || (std::isnan(value) && std::isnan(other.value));
    }
};

struct Boolean
{
    bool truthy{false};

    bool operator==(const Boolean &) const = default;
};

struct Symbol
{
    std::string name;

    bool operator==(const Symbol &) const = default;
};

struct Apply
{
    std::string ident;
    std::vector<Object> arguments;

    bool operator==(const Apply &) const = default;
};

// Nothing is a something in maindo.
struct Nothing
{
    bool operator==(const Nothing &) const = default;
};

struct Type
{
    std::string name;
    std::vector<Type> subclass;

    bool operator==(const Type &) const = default;
};

struct List
{
    std::vector<Object> items;

    bool operator==(const List &) const = default;
};

struct Object
{
    Object() = default;
    Object(Nothing value) : value(value) {}
    Object(Number value) : value(value) {}
    Object(Boolean value) : value(value) {}
    Object(Symbol value) : value(std::move(value)) {}
    Object(Apply value) : value(std::move(value)) {}
    Object(Type value) : value(std::move(value)) {}
    Object(List value) : value(std::move(value)) {}
    Object(Record value);
    Object(std::shared_ptr<Environment> scope) : value(std::move(scope)) {}

    template <typename T> const T *get_if() const
    {
        if constexpr (std::is_same_v<T, Record>)
        {
            const auto *record = std::get_if<std::shared_ptr<const Record>>(&value);
            return record ? record->get() : nullptr;
        }
        else
        {
            return std::get_if<T>(&value);
        }
    }

    bool operator==(const Object &other) const;
    std::size_t hash() const;

  private:
    // Indirection lets Record own an Object map after Object is complete.
    std::variant<Nothing, Number, Boolean, Symbol, Apply, Type, List,
                 std::shared_ptr<const Record>, std::shared_ptr<Environment>> value;
};

template <> struct std::hash<Object>
{
    std::size_t operator()(const Object &object) const
    {
        return object.hash();
    }
};

struct Record
{
    std::unordered_map<Object, Object> values;

    bool operator==(const Record &) const = default;
};

inline Object::Object(Record value)
    : value(std::make_shared<const Record>(std::move(value)))
{
}

inline bool Object::operator==(const Object &other) const
{
    if (const auto *record = std::get_if<std::shared_ptr<const Record>>(&value))
    {
        const auto *other_record =
            std::get_if<std::shared_ptr<const Record>>(&other.value);
        return other_record && (*record == *other_record ||
                                (*record && *other_record && **record == **other_record));
    }
    return value == other.value;
}

namespace object_detail
{
inline std::size_t combine(std::size_t seed, std::size_t hash)
{
    return seed ^ (hash + 0x9e3779b9U + (seed << 6) + (seed >> 2));
}

inline std::size_t hash_type(const Type &type)
{
    auto hash = std::hash<std::string>{}(type.name);
    for (const auto &subclass : type.subclass)
        hash = combine(hash, hash_type(subclass));
    return hash;
}

inline std::size_t hash_items(const std::vector<Object> &items)
{
    auto hash = items.size();
    for (const auto &item : items)
        hash = combine(hash, item.hash());
    return hash;
}
} // namespace object_detail

inline std::size_t Object::hash() const
{
    using namespace object_detail;
    const auto payload_hash = std::visit(
        [](const auto &entry) -> std::size_t
        {
            using T = std::decay_t<decltype(entry)>;
            if constexpr (std::is_same_v<T, Nothing>)
                return 0;
            else if constexpr (std::is_same_v<T, Number>)
                return std::isnan(entry.value) ? 0 : std::hash<double>{}(entry.value);
            else if constexpr (std::is_same_v<T, Boolean>)
                return std::hash<bool>{}(entry.truthy);
            else if constexpr (std::is_same_v<T, Symbol>)
                return std::hash<std::string>{}(entry.name);
            else if constexpr (std::is_same_v<T, Apply>)
                return combine(std::hash<std::string>{}(entry.ident),
                               hash_items(entry.arguments));
            else if constexpr (std::is_same_v<T, Type>)
                return hash_type(entry);
            else if constexpr (std::is_same_v<T, List>)
                return hash_items(entry.items);
            else if constexpr (std::is_same_v<T, std::shared_ptr<Environment>>)
                // Scope identity stays stable as its bindings change.
                return std::hash<T>{}(entry);
            else
            {
                if (!entry)
                    return 0;
                auto hash = entry->values.size();
                // Equal records can iterate in different orders.
                for (const auto &[key, mapped] : entry->values)
                    hash += combine(key.hash(), mapped.hash());
                return hash;
            }
        },
        value);
    return combine(value.index(), payload_hash);
}
