#include "detail.hpp"
#include "methods.hpp"
#include "../eval_internal.hpp"

#include <mutex>
#include <unordered_set>

namespace owl
{
using namespace class_detail;

namespace
{
std::shared_mutex method_mutex;
thread_local unsigned method_read_depth;

std::vector<TypedMethod> receiver_candidates(const Object &value, const GenericRef &generic,
                                             bool first_only = false)
{
    std::vector<TypedMethod> candidates;
    if (!generic->has_receiver_methods) return candidates;
    for (const auto &klass : declared_classes())
    {
        const auto method = klass->methods.find(generic);
        if (method == klass->methods.end()) continue;
        Type receiver{klass->name, {}};
        if (!has_type(value, receiver)) continue;
        candidates.push_back({{std::move(receiver)}, method->second});
        if (first_only) break;
    }
    return candidates;
}
}

MethodReadLock::MethodReadLock()
{
    if (method_read_depth == 0) lock = std::shared_lock(method_mutex);
    ++method_read_depth;
}

MethodReadLock::~MethodReadLock() { --method_read_depth; }

bool class_detail::conforms(const Type &actual, const GenericRef &generic, const TypeScope &scope,
                            const Object *value)
{
    ++unstable_checks;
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
            else if (parameter && parameter->name != "Object" && contains_self(*parameter))
            {
                const Type domain = replace_self(*parameter, actual);
                if (!is_subtype(domain, method.types[i], scope)) return false;
            }
            else
            {
                // Substituting a Self-free parameter would only copy the type tree.
                const Type &domain = parameter && parameter->name != "Object" ? *parameter : actual;
                if (!is_subtype(domain, method.types[i], scope)) return false;
            }
        }
        return true;
    }) || (value && !receiver_candidates(*value, generic, true).empty());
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
    generic->has_receiver_methods = true;
    update_reload_methods(target, std::pair{generic, method},
        [](auto &effective, const auto &entry) { effective.insert_or_assign(entry.first, entry.second); },
        [](auto &versions, const auto &effective) {
            for (const auto &entry : effective) versions.emplace_back("", entry);
        },
        [](const auto &left, const auto &right) { return left.first == right.first; });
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

std::optional<Callable> receiver_method(const Object &value, const GenericRef &generic)
{
    const MethodReadLock lock;
    const auto candidates = receiver_candidates(value, generic);
    if (candidates.empty()) return std::nullopt;
    if (candidates.size() == 1) return candidates.front().implementation;
    std::vector<const TypedMethod *> pointers;
    for (const auto &candidate : candidates) pointers.push_back(&candidate);
    bool ambiguous = false;
    const auto *winner = most_specific(pointers, [](std::size_t, const Type &left, const Type &right) {
        return is_subtype(left, right);
    }, ambiguous);
    if (!winner) throw std::runtime_error("ambiguous methods for " + generic->name);
    return winner->implementation;
}

bool supports_generic(const Object &value, const GenericRef &generic)
{
    const auto &methods = generic->methods;
    const MethodReadLock lock;
    return std::ranges::any_of(methods, [&](const auto &method) {
        return !method.types.empty() && has_type(value, method.types.front());
    }) || !receiver_candidates(value, generic, true).empty();
}
}
