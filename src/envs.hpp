#pragma once

#include "objects.hpp"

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

    const std::shared_ptr<Environment> parent;
    mutable std::shared_mutex mutex;
    std::unordered_map<Object, Object> env;
};
