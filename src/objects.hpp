#pragma once

#include "ast.hpp"
#include "utf8.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

struct Environment;
struct Object;
struct Record;
struct Struct;
struct Class;
struct Generic;
using ClassRef = std::shared_ptr<const Class>;
using GenericRef = std::shared_ptr<const Generic>;
namespace owl { struct SourceText; namespace runtime_detail { struct ModuleState; } }

struct ErrorDetails
{
    std::string message;
    std::string trace;
};

struct Syntax
{
    Node node;
    std::shared_ptr<const owl::SourceText> source;
};

struct Int
{
    std::int64_t value{};

    bool operator==(const Int &) const = default;
};

struct Real
{
    double value{0.0};

    bool operator==(const Real &other) const
    {
        return value == other.value || (std::isnan(value) && std::isnan(other.value));
    }
};

// Keep the existing C++ floating-point constructor available to embedders.
using Number = Real;

struct Boolean
{
    bool truthy{false};

    bool operator==(const Boolean &) const = default;
};

struct Char
{
    explicit Char(char32_t value) : value(value)
    {
        if (!owl::utf8::is_scalar(value))
            throw std::invalid_argument("invalid Unicode scalar value");
    }

    char32_t value;
    bool operator==(const Char &) const = default;
};

struct String
{
    std::string text;
    bool operator==(const String &) const = default;
};

struct Symbol
{
    std::string name;

    bool operator==(const Symbol &) const = default;
};

// Preserve the serialized tag of a pair across surface syntax changes.
inline constexpr char pair_value_tag[] = "=";

struct Apply
{
    std::string ident;
    std::vector<Object> arguments;

    bool operator==(const Apply &) const = default;
};

// Nothing is a something in owl.
struct Nothing
{
    bool operator==(const Nothing &) const = default;
};

struct List
{
    std::vector<Object> items;
    bool operator==(const List &) const = default;
};

struct BorrowedBinding
{
    Object &value;
};

struct BorrowedRef
{
    std::weak_ptr<BorrowedBinding> binding;
    std::weak_ptr<owl::runtime_detail::ModuleState> program;
    std::thread::id owner = std::this_thread::get_id();
    // The type every value written through the reference must have, when
    // eval borrows a binding of the code that runs it.
    std::shared_ptr<const Type> constraint{};
    bool operator==(const BorrowedRef &other) const
    {
        return owner == other.owner && !binding.owner_before(other.binding) && !other.binding.owner_before(binding);
    }
};

class SharedCell;

struct SharedRef
{
    std::shared_ptr<SharedCell> value;
    bool operator==(const SharedRef &) const = default;
};

struct UniqueRef
{
    std::unique_ptr<Object> value;
    explicit UniqueRef(std::unique_ptr<Object> value);
    ~UniqueRef();
    UniqueRef(UniqueRef &&) noexcept;
    UniqueRef &operator=(UniqueRef &&) noexcept;
    UniqueRef(const UniqueRef &other);
    UniqueRef &operator=(const UniqueRef &other);
    bool operator==(const UniqueRef &) const = default;
};

struct WeakRef
{
    std::weak_ptr<SharedCell> value;
    bool operator==(const WeakRef &other) const
    {
        return !value.owner_before(other.value) && !other.value.owner_before(value);
    }
};

// A module-level name that a function's code reads, as the compiler resolved
// it: a value slot, a function, or a module namespace.
struct CallableGlobal
{
    enum class Kind : std::uint8_t { Value, Function, Module };
    std::string spelling;
    Kind kind;
    std::string module;
    std::string name;
};

// The code of a function, shared by every closure made from the same site.
struct CallableCode
{
    std::string expression;
    // The captured variables, each as its name and, when known, its type.
    std::vector<std::string> parameters;
    std::string module;
    // The name of a module or eval function; empty for a lambda.
    std::string name;
    std::vector<CallableGlobal> globals;
};

struct CallableSource
{
    std::shared_ptr<const CallableCode> code;
    std::shared_ptr<const Object> captures;
    // The eval environment whose bindings the code reads, if any.
    std::shared_ptr<Environment> environment;
};

using NativeProcedure = void *(*)(void *, void *);

struct Callable
{
    std::shared_ptr<const std::function<Object(std::vector<Object>)>> value;
    std::optional<Type> signature{};
    std::shared_ptr<const CallableSource> source{};
    NativeProcedure native = nullptr;
    std::weak_ptr<owl::runtime_detail::ModuleState> program{};
    // The unboxed entry, int64_t(int64_t..., bool *failed), of a native
    // integer method. It is set only when native is.
    void *native_int = nullptr;
    bool operator==(const Callable &other) const
    {
        return value == other.value && signature == other.signature;
    }
};

struct TypedMethod
{
    std::vector<Type> types;
    Callable implementation;
};

inline std::uint64_t next_generic_identity()
{
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

struct Generic
{
    std::string name;
    std::size_t arity;
    mutable std::vector<TypedMethod> methods{};
    std::optional<Type> signature{};
    mutable std::vector<std::pair<std::string, TypedMethod>> reload_methods{};
    // Never reused, unlike an address, so caches shared between threads can
    // recognize a generic without holding a reference to it.
    std::uint64_t identity = next_generic_identity();
    // Whether method choice depends only on argument classes, memoized with
    // the dispatch generation it was computed under. Written under the
    // method lock, read lock-free by the call-site resolution fast path.
    // Flags: 1 = computed for `generation`, 2 = class-determined, 4 = a
    // parameter matches a record's fields, so plain records need a value check.
    struct ClassStability
    {
        std::atomic<unsigned> flags{0};
        std::atomic<std::uint64_t> generation{0};
        ClassStability() = default;
        ClassStability(const ClassStability &other)
            : flags(other.flags.load(std::memory_order_relaxed)),
              generation(other.generation.load(std::memory_order_relaxed)) {}
        ClassStability &operator=(const ClassStability &other)
        {
            flags.store(other.flags.load(std::memory_order_relaxed), std::memory_order_relaxed);
            generation.store(other.generation.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
    };
    mutable ClassStability class_stability;
};

struct Object
{
    Object() = default;
    Object(Nothing value) : value(value) {}
    Object(Int value) : value(value) {}
    Object(Real value) : value(value) {}
    Object(Boolean value) : value(value) {}
    Object(Char value) : value(value) {}
    Object(String value) : value(std::move(value)) {}
    Object(Node value, std::shared_ptr<const owl::SourceText> source = {})
        : value(std::make_shared<const Syntax>(Syntax{std::move(value), std::move(source)})) {}
    Object(BorrowedRef value) : value(std::move(value)) {}
    Object(SharedRef value) : value(std::move(value)) {}
    Object(UniqueRef value) : value(std::move(value)) {}
    Object(WeakRef value) : value(std::move(value)) {}
    Object(Callable value) : value(std::move(value)) {}
    Object(const Object &other) : diagnostics(other.diagnostics), value(other.value)
    {
        if (const auto *list = std::get_if<std::shared_ptr<ListStorage>>(&value); list && *list)
        {
            if ((*list)->unique_values) value = std::make_shared<ListStorage>((*list)->list, true);
            else (*list)->shared.store(true, std::memory_order_relaxed);
        }
    }
    Object(Object &&) noexcept = default;
    Object &operator=(const Object &other)
    {
        if (this != &other)
            *this = Object(other);
        return *this;
    }
    Object &operator=(Object &&) noexcept = default;
    Object(Symbol value) : value(std::move(value)) {}
    Object(Apply value) : value(std::move(value)) {}
    Object(Type value) : value(std::move(value)) {}
    Object(List list) : value(std::make_shared<ListStorage>(std::move(list), false))
    {
        auto &storage = *std::get<std::shared_ptr<ListStorage>>(value);
        storage.unique_values = std::ranges::any_of(storage.list.items, &Object::may_contain_unique);
    }
    Object(Record value);
    Object(Struct value);
    Object(ClassRef value) : value(std::move(value)) {}
    Object(GenericRef value) : value(std::move(value)) {}
    Object(std::shared_ptr<Environment> scope) : value(std::move(scope)) {}

    template <typename T> const T *get_if() const
    {
        if constexpr (std::is_same_v<T, Node>)
        {
            const auto *syntax = std::get_if<std::shared_ptr<const Syntax>>(&value);
            return syntax && *syntax ? &(*syntax)->node : nullptr;
        }
        else if constexpr (std::is_same_v<T, List>)
        {
            const auto *entry = std::get_if<std::shared_ptr<ListStorage>>(&value);
            return entry && *entry ? &(*entry)->list : nullptr;
        }
        else if constexpr (std::is_same_v<T, Record> || std::is_same_v<T, Struct>)
        {
            const auto *entry = std::get_if<std::shared_ptr<const T>>(&value);
            return entry ? entry->get() : nullptr;
        }
        else
        {
            return std::get_if<T>(&value);
        }
    }

    template <typename T> auto get_if()
    {
        if constexpr (std::is_same_v<T, List> || std::is_same_v<T, Record> ||
                      std::is_same_v<T, Struct> || std::is_same_v<T, Node>)
            return static_cast<const Object &>(*this).get_if<T>();
        else
            return std::get_if<T>(&value);
    }

    void push_list(Object item)
    {
        auto &storage = writable_list();
        const bool unique = item.may_contain_unique();
        storage.list.items.push_back(std::move(item));
        storage.unique_values |= unique;
    }

    // A list element. Nothing ends iteration, so a list cannot hold it.
    // push_list stays unchecked for internal argument lists.
    void push_item(Object item)
    {
        if (item.get_if<Nothing>()) throw std::runtime_error("a list cannot hold nothing");
        push_list(std::move(item));
    }

    void append_copyable(Object item)
    {
        // Preserve snapshot semantics and the restriction on copying a list
        // that owns unique references. Shared lists detach only on mutation.
        if (may_contain_unique()) (void)Object(*this);
        push_item(std::move(item));
        diagnostics.reset();
    }

    // Callers may reorder or remove existing elements. Adding elements must
    // go through push_list so copies retain the unique-reference restriction.
    std::vector<Object> &edit_list() { return writable_list().list.items; }

    std::weak_ptr<const void> record_storage() const
    {
        if (const auto *record = std::get_if<std::shared_ptr<const Record>>(&value)) return *record;
        if (const auto *instance = std::get_if<std::shared_ptr<const Struct>>(&value)) return *instance;
        return {};
    }

    bool operator==(const Object &other) const;
    std::size_t hash() const;
    std::shared_ptr<const owl::SourceText> syntax_source() const
    {
        const auto *syntax = std::get_if<std::shared_ptr<const Syntax>>(&value);
        return syntax && *syntax ? (*syntax)->source : nullptr;
    }
    std::shared_ptr<const ErrorDetails> diagnostics;

  private:
    bool may_contain_unique() const
    {
        if (const auto *ref = get_if<UniqueRef>()) return bool(ref->value);
        if (const auto *list = std::get_if<std::shared_ptr<ListStorage>>(&value))
            return *list && (*list)->unique_values;
        if (const auto *pair = get_if<Apply>())
            return std::ranges::any_of(pair->arguments, &Object::may_contain_unique);
        return false;
    }

    struct ListStorage
    {
        ListStorage(List list, bool unique_values) : list(std::move(list)), unique_values(unique_values) {}
        List list;
        bool unique_values;
        std::atomic<bool> shared{false};
    };

    ListStorage &writable_list()
    {
        auto &storage = std::get<std::shared_ptr<ListStorage>>(value);
        // Once published through a copy, storage stays immutable for readers.
        if (storage->shared.load(std::memory_order_relaxed))
            storage = std::make_shared<ListStorage>(storage->list, storage->unique_values);
        return *storage;
    }

    // Indirection lets Record own an Object map after Object is complete.
    std::variant<Nothing, Int, Real, Boolean, Symbol, Apply, Type, std::shared_ptr<ListStorage>,
                 std::shared_ptr<const Record>, std::shared_ptr<Environment>,
                 String, std::shared_ptr<const Syntax>, SharedRef, UniqueRef, WeakRef, BorrowedRef, Callable,
                 ClassRef, GenericRef, std::shared_ptr<const Struct>, Char> value;
};

class SharedCell
{
public:
    explicit SharedCell(Object value) : value(std::make_shared<Object>(std::move(value))) {}

    Object read() const
    {
        std::lock_guard lock(mutex);
        return *value;
    }

    std::shared_ptr<const Object> snapshot() const
    {
        std::lock_guard lock(mutex);
        shared = true;
        return value;
    }

    void store(Object next)
    {
        // Release the previous value after unlocking. A published snapshot
        // may still be held by another reader and must stay immutable.
        std::shared_ptr<Object> previous;
        std::lock_guard lock(mutex);
        if (shared)
        {
            auto replacement = std::make_shared<Object>(std::move(next));
            previous = std::exchange(value, std::move(replacement));
            shared = false;
        }
        else
            std::swap(*value, next);
    }

    // The update callback works on this cell's value and must not call user code.
    void update(auto transform)
    {
        std::lock_guard lock(mutex);
        if (shared)
        {
            value = std::make_shared<Object>(*value);
            shared = false;
        }
        transform(*value);
    }

private:
    mutable std::mutex mutex;
    mutable bool shared = false;
    std::shared_ptr<Object> value;
};

inline UniqueRef::UniqueRef(std::unique_ptr<Object> value) : value(std::move(value)) {}
inline UniqueRef::~UniqueRef() = default;
inline UniqueRef::UniqueRef(UniqueRef &&) noexcept = default;
inline UniqueRef &UniqueRef::operator=(UniqueRef &&) noexcept = default;

inline UniqueRef::UniqueRef(const UniqueRef &other)
{
    if (other.value)
        throw std::runtime_error("unique reference must be moved");
}

inline UniqueRef &UniqueRef::operator=(const UniqueRef &other)
{
    if (other.value)
        throw std::runtime_error("unique reference must be moved");
    value.reset();
    return *this;
}

template <> struct std::hash<Object>
{
    std::size_t operator()(const Object &object) const
    {
        return object.hash();
    }
};

struct RecordKeyHash
{
    using is_transparent = void;
    std::size_t operator()(const Object &value) const { return value.hash(); }
    std::size_t operator()(std::string_view key) const { return std::hash<std::string_view>{}(key); }
};

struct RecordKeyEqual
{
    using is_transparent = void;
    bool operator()(const Object &left, const Object &right) const { return left == right; }
    bool operator()(std::string_view key, const Object &value) const
    {
        const auto *symbol = value.get_if<Symbol>();
        return symbol && symbol->name == key;
    }
    bool operator()(const Object &value, std::string_view key) const { return (*this)(key, value); }
};

struct Record
{
    std::unordered_map<Object, Object, RecordKeyHash, RecordKeyEqual> values;
    bool namespace_record = false;
    // The key of the module a namespace record exports, such as owl:Os.
    std::string module{};

    bool operator==(const Record &) const = default;
};

struct FieldSpec
{
    Symbol name;
    std::optional<Type> annotation;
};

struct Class
{
    std::string name;
    std::vector<ClassRef> capabilities;
    mutable std::unordered_map<GenericRef, Callable> methods;
    std::optional<std::vector<FieldSpec>> fields{};
    bool extensible = false;
    std::vector<GenericRef> requirements{};
    std::optional<Type> expression{};
    mutable std::vector<std::pair<std::string, std::pair<GenericRef, Callable>>> reload_methods{};
};

struct Struct
{
    ClassRef klass;
    Record fields;

    bool operator==(const Struct &) const = default;
};

inline Object::Object(Struct value)
    : value(std::make_shared<const Struct>(std::move(value)))
{
}

inline Object::Object(Record value)
    : value(std::make_shared<const Record>(std::move(value)))
{
}

inline std::optional<std::int64_t> exact_integer(double value)
{
    if (value >= -0x1p63 && value < 0x1p63 && value == std::trunc(value))
        return static_cast<std::int64_t>(value);
    return {};
}

inline bool Object::operator==(const Object &other) const
{
    if (const auto *integer = get_if<Int>())
        if (const auto *real = other.get_if<Real>())
            return exact_integer(real->value) == integer->value;
    if (const auto *real = get_if<Real>())
        if (const auto *integer = other.get_if<Int>())
            return exact_integer(real->value) == integer->value;
    if (const auto *list = get_if<List>())
    {
        const auto *other_list = other.get_if<List>();
        return other_list && *list == *other_list;
    }
    if (const auto *record = std::get_if<std::shared_ptr<const Record>>(&value))
    {
        const auto *other_record =
            std::get_if<std::shared_ptr<const Record>>(&other.value);
        return other_record && (*record == *other_record ||
                                (*record && *other_record && **record == **other_record));
    }
    if (const auto *instance = get_if<Struct>())
    {
        const auto *other_instance = other.get_if<Struct>();
        return other_instance && (instance == other_instance || *instance == *other_instance);
    }
    if (const auto *syntax = get_if<Node>())
    {
        const auto *other_syntax = other.get_if<Node>();
        return other_syntax && *syntax == *other_syntax;
    }
    if (const auto *klass = get_if<ClassRef>(); klass && (*klass)->expression)
    {
        const auto *other_class = other.get_if<ClassRef>();
        return other_class && (*klass)->expression == (*other_class)->expression;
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

inline std::size_t hash_node(const Node &node)
{
    auto hash = combine(static_cast<std::size_t>(node.type), std::hash<std::string>{}(node.lexeme));
    if (node.annotation) hash = combine(hash, hash_type(*node.annotation));
    for (const auto &child : node.children)
        hash = combine(hash, hash_node(child));
    return hash;
}

inline std::size_t hash_items(const std::vector<Object> &items)
{
    auto hash = items.size();
    for (const auto &item : items)
        hash = combine(hash, item.hash());
    return hash;
}
inline std::size_t hash_record(const Record &record)
{
    auto hash = record.values.size();
    // Equal records can iterate in different orders.
    for (const auto &[key, mapped] : record.values)
        hash += combine(key.hash(), mapped.hash());
    return hash;
}
} // namespace object_detail

inline std::size_t Object::hash() const
{
    using namespace object_detail;
    if (const auto *symbol = get_if<Symbol>()) return RecordKeyHash{}(std::string_view(symbol->name));
    // Int and exactly equivalent Real keys must hash together.
    if (const auto *integer = get_if<Int>())
        return std::hash<std::int64_t>{}(integer->value);
    if (const auto *real = get_if<Real>())
    {
        if (const auto integer = exact_integer(real->value))
            return std::hash<std::int64_t>{}(*integer);
        return std::isnan(real->value) ? 0 : std::hash<double>{}(real->value);
    }
    const auto payload_hash = std::visit(
        [](const auto &entry) -> std::size_t
        {
            using T = std::decay_t<decltype(entry)>;
            if constexpr (std::is_same_v<T, Nothing>)
                return 0;
            else if constexpr (std::is_same_v<T, Int> || std::is_same_v<T, Real>)
                return 0;
            else if constexpr (std::is_same_v<T, Boolean>)
                return std::hash<bool>{}(entry.truthy);
            else if constexpr (std::is_same_v<T, Symbol>)
                return std::hash<std::string>{}(entry.name);
            else if constexpr (std::is_same_v<T, Apply>)
                return combine(std::hash<std::string>{}(entry.ident),
                               hash_items(entry.arguments));
            else if constexpr (std::is_same_v<T, Type>)
                return hash_type(entry);
            else if constexpr (std::is_same_v<T, ClassRef>)
                return entry && entry->expression ? hash_type(*entry->expression) : std::hash<T>{}(entry);
            else if constexpr (std::is_same_v<T, std::shared_ptr<ListStorage>>)
                return entry ? hash_items(entry->list.items) : 0;
            else if constexpr (std::is_same_v<T, std::shared_ptr<Environment>>)
                // Scope identity stays stable as its bindings change.
                return std::hash<T>{}(entry);
            else if constexpr (std::is_same_v<T, Char>)
                return std::hash<char32_t>{}(entry.value);
            else if constexpr (std::is_same_v<T, String>)
                return std::hash<std::string>{}(entry.text);
            else if constexpr (std::is_same_v<T, std::shared_ptr<const Syntax>>)
                return entry ? hash_node(entry->node) : 0;
            else if constexpr (std::is_same_v<T, SharedRef> || std::is_same_v<T, Callable>)
                return std::hash<decltype(entry.value)>{}(entry.value);
            else if constexpr (std::is_same_v<T, UniqueRef>)
                return std::hash<Object *>{}(entry.value.get());
            else if constexpr (std::is_same_v<T, WeakRef> || std::is_same_v<T, BorrowedRef>)
                return 0;
            else if constexpr (std::is_same_v<T, std::shared_ptr<const Record>>)
                return entry ? hash_record(*entry) : 0;
            else if constexpr (std::is_same_v<T, std::shared_ptr<const Struct>>)
                return entry ? combine(std::hash<ClassRef>{}(entry->klass), hash_record(entry->fields)) : 0;
            else
                return std::hash<T>{}(entry);
        },
        value);
    return combine(value.index(), payload_hash);
}
