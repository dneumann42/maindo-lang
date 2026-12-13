#include "checker.hpp"

#include <ranges>

namespace owl::typecheck_detail
{
// Every combination of union members the argument types allow.
std::vector<std::vector<Type>> Checker::cases(const std::vector<Type> &args) const
{
    std::vector<std::vector<Type>> result{{}};
    for (const auto &arg : args)
    {
        auto plain = expand(arg);
        std::vector<Type> members = plain.name == "Union" && result.size() * plain.subclass.size() <= 256
            ? plain.subclass : std::vector<Type>{arg};
        std::vector<std::vector<Type>> next;
        for (const auto &prefix : result)
            for (const auto &member : members)
            {
                next.push_back(prefix);
                next.back().push_back(member);
            }
        result = std::move(next);
    }
    return result;
}

std::string Checker::arguments_text(const std::vector<Type> &args) const
{
    std::string text;
    for (const auto &arg : args) text += (text.empty() ? "" : " ") + show(arg);
    return "(" + text + ")";
}

Type Checker::dispatch(StaticGeneric &operation, const std::vector<Argument> &args, const Node &node)
{
    std::vector<Type> types;
    for (const auto &arg : args)
    {
        if (!arg.label.empty()) fail(*arg.node, "a generic takes no named arguments");
        if (arg.type == never) return never;
        types.push_back(arg.type);
    }
    const auto &generic = *operation.generic;
    if (generic.signature)
    {
        const auto &contract = generic.signature->subclass;
        if (types.size() + 1 != contract.size()) fail(node, "wrong argument count for " + generic.name);
        const auto self = self_binding(*generic.signature, types.size(), [&](std::size_t i) { return types[i]; });
        for (std::size_t i = 0; i < types.size(); ++i)
            if (self || !self_parameter(contract[i]))
                require(types[i], replace_self(contract[i], self.value_or(object)), *args[i].node);
    }
    else if (types.size() != generic.arity) fail(node, "wrong argument count for " + generic.name);
    Type result = never;
    for (const auto &tuple : cases(types))
    {
        const Node *candidate = nullptr;
        result = join(result, dispatch_case(operation, tuple, node, candidate));
        auto [entry, inserted] = method_candidates.try_emplace(&node, candidate);
        if (!inserted && entry->second != candidate) entry->second = nullptr;
    }
    return result;
}

bool Checker::applies(const StaticMethod &method, const std::vector<Type> &args) const
{
    return std::ranges::equal(args, method.types, [&](const Type &arg, const Type &parameter) {
        return subtype(arg, parameter);
    });
}

// The methods that run for arguments of these types: the most specific
// method that certainly applies, and any narrower one the values may
// reach instead.
Type Checker::dispatch_case(StaticGeneric &operation, const std::vector<Type> &args, const Node &node,
                            const Node *&candidate)
{
    const StaticMethod *winner = nullptr;
    for (const bool class_methods : {false, true})
    {
        std::vector<const StaticMethod *> candidates;
        for (const auto &method : operation.methods)
            if (method.class_method == class_methods && applies(method, args)) candidates.push_back(&method);
        if (candidates.empty()) continue;
        std::vector<TypedMethod> views;
        for (const auto *candidate : candidates)
            views.push_back({class_methods ? std::vector{candidate->types.front()} : candidate->types, {}});
        std::vector<const TypedMethod *> pointers;
        for (const auto &view : views) pointers.push_back(&view);
        bool ambiguous = false;
        const auto *best = most_specific(pointers, [&](std::size_t, const Type &left, const Type &right) {
            return subtype(left, right);
        }, ambiguous);
        if (!best) fail(node, "ambiguous methods for " + operation.generic->name + " on " + arguments_text(args));
        winner = candidates[static_cast<std::size_t>(best - views.data())];
        break;
    }
    if (!winner)
    {
        if (const auto result = required(operation, args)) return *result;
        fail(node, "no applicable method for " + operation.generic->name + " on " + arguments_text(args));
    }
    candidate = winner->lambda;
    auto result = method_result(*winner, args, node);
    for (const auto &method : operation.methods)
    {
        if (&method == winner || applies(method, args)) continue;
        if (method.class_method && (!winner->class_method ||
            !subtype(method.types.front(), winner->types.front()))) continue;
        std::vector<Type> narrowed;
        bool reachable = true;
        for (std::size_t i = 0; i < args.size() && reachable; ++i)
        {
            narrowed.push_back(meet(args[i], method.types[i]));
            reachable = narrowed.back() != never &&
                        (winner->class_method || subtype(method.types[i], winner->types[i]));
        }
        if (reachable)
        {
            candidate = nullptr;
            result = join(result, method_result(method, narrowed, node));
        }
    }
    return result;
}

// A value of a class type has a method for each generic the class
// requires, with the receiver in the generic's one Self position.
std::optional<Type> Checker::required(const StaticGeneric &operation, const std::vector<Type> &args) const
{
    const auto &signature = operation.generic->signature;
    if (!signature) return std::nullopt;
    const auto &contract = signature->subclass;
    const auto selves = std::ranges::count_if(contract | std::views::take(args.size()),
                                              [](const Type &type) { return self_parameter(type) != nullptr; });
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        const bool receiver = selves ? selves == 1 && contract[i].name == "Self" : args.size() == 1;
        if (!receiver) continue;
        const auto requires_operation = [&](const auto &requires_operation, const Class &klass) -> bool {
            return std::ranges::find(klass.requirements, operation.generic) != klass.requirements.end() ||
                   std::ranges::any_of(klass.capabilities, [&](const ClassRef &base) {
                       return requires_operation(requires_operation, *base);
                   });
        };
        const auto members = args[i].name == "Intersection" ? args[i].subclass : std::vector<Type>{args[i]};
        for (const auto &member : members)
        {
            const auto klass = member.subclass.empty() ? declared_class(member.name) : nullptr;
            if (klass && requires_operation(requires_operation, *klass)) return replace_self(contract.back(), args[i]);
        }
    }
    return std::nullopt;
}

Type Checker::method_result(const StaticMethod &method, const std::vector<Type> &args, const Node &node)
{
    std::vector<std::optional<Type>> bound;
    for (std::size_t i = 0; i < args.size(); ++i) bound.emplace_back(meet(args[i], method.types[i]));
    return specialize(*method.lambda, 1, method.module, 0, std::move(bound), node);
}
}
