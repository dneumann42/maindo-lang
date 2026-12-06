#include "detail.hpp"
#include "methods.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace maindo
{
using namespace class_detail;

namespace
{
std::atomic<std::uint64_t> dispatch_generation{1};

struct DispatchCacheEntry
{
    std::weak_ptr<const Generic> generic;
    std::uint64_t generation = 0;
    std::uint32_t shape = 0;
    // Classes behind a class-shaped entry; all null for a scalar shape.
    std::array<const Class *, max_scalar_shape_arguments> classes{};
    std::weak_ptr<const std::function<Object(std::vector<Object>)>> implementation;
    NativeProcedure native = nullptr;
    std::weak_ptr<runtime_detail::ModuleState> program;
};

std::uint32_t scalar_shape(const std::vector<Object> &args)
{
    if (args.size() > max_scalar_shape_arguments) return 0;
    std::uint32_t shape = 1;
    for (const auto &arg : args)
    {
        const auto kind = scalar_kind(arg);
        if (!kind) return 0;
        shape = add_scalar_kind(shape, *kind);
    }
    return shape;
}

// The shape of an argument tuple by runtime class, for generics whose method
// choice is class-stable. Plain records decide by their fields, so they keep
// a call out of the cache.
std::uint32_t class_shape(const std::vector<Object> &args,
                          std::array<const Class *, max_scalar_shape_arguments> &classes)
{
    if (args.size() > max_scalar_shape_arguments) return 0;
    std::uint32_t shape = 1;
    classes.fill(nullptr);
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        if (const auto kind = scalar_kind(args[i]))
        {
            shape = add_scalar_kind(shape, *kind);
            continue;
        }
        if (args[i].get_if<Record>()) return 0;
        shape = add_scalar_kind(shape, 7);
        classes[i] = class_of(args[i]).get();
    }
    return shape;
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

std::uint64_t current_dispatch_generation()
{
    return dispatch_generation.load(std::memory_order_acquire);
}

std::optional<unsigned> scalar_kind(const Object &value)
{
    if (value.get_if<Int>()) return 0;
    if (value.get_if<Real>()) return 1;
    if (value.get_if<String>()) return 2;
    if (value.get_if<Char>()) return 3;
    if (value.get_if<Boolean>()) return 4;
    if (value.get_if<Nothing>()) return 5;
    return std::nullopt;
}

void invalidate_dispatch_cache()
{
    dispatch_generation.fetch_add(1, std::memory_order_release);
}

DispatchTarget prepare_dispatch(const GenericRef &generic, const std::vector<Object> &args,
                                NativeProcedure candidate)
{
    if (args.size() != generic->arity)
        throw std::runtime_error("wrong argument count for " + generic->name);

    auto shape = scalar_shape(args);
    std::array<const Class *, max_scalar_shape_arguments> classes{};
    if (!shape && class_detail::generic_class_stable(generic)) shape = class_shape(args, classes);
    // Invalidation publishes registrations before cached readers can use a
    // choice from the new generation. The weak callable keeps no eval code alive.
    const auto generation = current_dispatch_generation();
    thread_local std::array<DispatchCacheEntry, 256> cache;
    auto &cached = cache[(std::hash<const Generic *>{}(generic.get()) / alignof(Generic) +
                          shape * 17) % cache.size()];
    if (cached.generation == generation && cached.shape == shape &&
        cached.classes == classes &&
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
            if (shape || universal)
                cached = {generic, generation, shape, classes, selected->value, selected->native,
                          selected->program};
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
            message += public_nominal_name(class_of(args[i])->name);
        }
        throw std::runtime_error(message + ")");
    }
    throw std::runtime_error("no method for " + generic->name +
                             (args.empty() ? "" : " on class " + std::string(public_nominal_name(class_of(args.front())->name))));
}

Object dispatch(const GenericRef &generic, std::vector<Object> args)
{
    return (*prepare_dispatch(generic, args).implementation.value)(std::move(args));
}
}
