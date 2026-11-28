#pragma once

#include "objects.hpp"

#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <utility>

struct Environment
{
    std::shared_ptr<Environment> parent;
    std::unordered_map<Object, Object> env;

    Object *find(const Object &key)
    {
        return find_binding(this, key);
    }

    const Object *find(const Object &key) const
    {
        return find_binding(this, key);
    }

    Object &operator[](const Object &key)
    {
        if (auto *binding = find(key))
            return *binding;
        return env[key];
    }

    const Object &operator[](const Object &key) const
    {
        if (const auto *binding = find(key))
            return *binding;
        throw std::out_of_range("environment key not found");
    }

  private:
    template <typename Scope>
    static auto find_binding(Scope *scope, const Object &key)
        -> decltype(&scope->env.begin()->second)
    {
        for (; scope; scope = scope->parent.get())
        {
            const auto binding = scope->env.find(key);
            if (binding != scope->env.end())
                return &binding->second;
        }
        return nullptr;
    }
};

inline Environment init_environment(std::shared_ptr<Environment> parent = {})
{
    return Environment{std::move(parent), {}};
}
