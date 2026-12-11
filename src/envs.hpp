#pragma once

#include "libraries.hpp"

#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

struct Environment
{
    explicit Environment(std::shared_ptr<Environment> parent = {}) : parent(std::move(parent)) {}

    Environment(const Environment &other) : parent(other.parent)
    {
        std::shared_lock lock(other.mutex);
        env = other.env;
        declarations = other.declarations;
    }

    using Declarations = maindo::SourceDeclarations;

    std::shared_ptr<const Declarations> declaration_snapshot() const
    {
        std::shared_lock lock(mutex);
        return declarations;
    }

    void publish_declarations(Declarations additions)
    {
        if (additions.empty()) return;
        std::unique_lock lock(mutex);
        auto next = std::make_shared<Declarations>(*declarations);
        for (auto &[name, declaration] : additions)
            next->insert_or_assign(name, std::move(declaration));
        declarations = std::move(next);
    }

    void begin_repl()
    {
        std::unique_lock lock(mutex);
        if (!initial_repl_bindings) initial_repl_bindings = env;
    }

    void reset_repl()
    {
        std::unique_lock lock(mutex);
        env = initial_repl_bindings.value();
        declarations = std::make_shared<const Declarations>();
    }

    std::shared_ptr<Environment> parent_environment() const
    {
        std::shared_lock lock(mutex);
        return parent;
    }

    // Only for an environment no other code can see yet, such as one a
    // pickle is restoring.
    void restore_parent(std::shared_ptr<Environment> next)
    {
        std::unique_lock lock(mutex);
        parent = std::move(next);
    }

    std::optional<Object> find(const Object &key) const
    {
        std::shared_lock lock(mutex);
        if (auto it = env.find(key); it != env.end()) return it->second;
        return parent ? parent->find(key) : std::nullopt;
    }

    void assign(const Object &key, Object value)
    {
        std::unique_lock lock(mutex);
        if (auto it = env.find(key); it != env.end()) it->second = std::move(value);
        else if (!parent || !parent->assign_existing(key, value))
            env.emplace(key, std::move(value));
    }

    void define_local(const Object &key, Object value)
    {
        std::unique_lock lock(mutex);
        env.insert_or_assign(key, std::move(value));
    }

    // Visitors may copy selected entries while the local table is stable.
    // They must not re-enter this environment.
    void visit_local(auto visit) const
    {
        std::shared_lock lock(mutex);
        for (const auto &[key, value] : env) visit(key, value);
    }

private:
    bool assign_existing(const Object &key, Object &value)
    {
        std::unique_lock lock(mutex);
        if (auto it = env.find(key); it != env.end())
        {
            it->second = std::move(value);
            return true;
        }
        return parent && parent->assign_existing(key, value);
    }

    std::shared_ptr<Environment> parent;
    mutable std::shared_mutex mutex;
    std::unordered_map<Object, Object> env;
    std::optional<decltype(env)> initial_repl_bindings;
    std::shared_ptr<const Declarations> declarations = std::make_shared<const Declarations>();
};
