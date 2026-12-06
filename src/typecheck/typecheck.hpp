#pragma once

#include "../ast.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace maindo
{
struct SourceText;
struct EvalTypeScope;
using ResolveTypeCall = std::function<const Node *(const Node &callee)>;
using RecordMethodCandidate = std::function<void(const Node &, const Node &)>;
using RecordExpressionType = std::function<void(const Node &, const Type &)>;

// A module of the program: its expanded top level, the document its
// diagnostics point into, and how a name or member path resolves in it to
// the definition form it names.
struct TypeModule
{
    const Node *program;
    const SourceText *source;
    ResolveTypeCall resolve;
    // Names an eval program receives, with the types of their current
    // values. The code that runs it relies on the types of its own fixed
    // bindings, so the program may assign them only values of those types.
    struct Binding
    {
        std::string name;
        Type type;
        bool fixed;
    };
    std::vector<Binding> bindings{};
    // The definitions a module exports by name, when a name or member path
    // names a module: its value is a record of them. A library's value is a
    // record of modules, which lists none.
    using Exports = std::vector<std::pair<std::string, const Node *>>;
    std::function<std::optional<Exports>(const Node &)> module_exports{};
    // The module this one is part of; an eval program runs in its module.
    const void *space = nullptr;
    // An eval program cannot change the types of the module bindings the
    // compiled program relies on.
    bool eval = false;
    // Checked before the other modules. An overlay that replaces a module's
    // definitions reads the module's values, so the module comes first.
    bool first = false;
    bool environment = false;
    std::vector<Binding> environment_bindings{};
    std::function<bool(const Node &)> environment_procedure{};
    std::function<const EvalTypeScope *(const Node &)> saved_procedure_scope{};
    std::function<const Node *(std::uint64_t, const Node &)> resolve_saved{};
};

// Checks the whole program statically. modules.front() is the entry; the
// others are every module the entry reaches. Every expression the checker
// types is reported to record.
void check_types(const std::vector<TypeModule> &modules, RecordExpressionType record = {},
                 RecordMethodCandidate method = {});
std::vector<std::string> describe_definition_types(const std::vector<TypeModule> &modules,
                                                   std::span<const Node *const> definitions);
}
