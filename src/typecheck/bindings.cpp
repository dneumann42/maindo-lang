#include "checker.hpp"

namespace maindo::typecheck_detail
{
Type Checker::bind_local(const std::vector<Node> &p, Scope &scope)
{
    auto value = expression(p[2], scope, p[1].annotation.get());
    if (scope.dead) return never;
    if (p[1].annotation) require(value, *p[1].annotation, p[2]);
    const std::string name(symbol(p[1]));
    const auto previous = scope.vars.find(name);
    if (scope.block)
        scope.block->emplace_back(name, previous == scope.vars.end() ? std::nullopt : std::optional(previous->second));
    scope.vars.insert_or_assign(name, Var{value, p[1].annotation});
    ++scope.version;
    return none;
}

void Checker::trace(Scope &scope, const std::string &name, const Type &type) const
{
    if (!scope.trace) return;
    auto [found, added] = scope.trace->try_emplace(name, type);
    if (!added) found->second = join(found->second, type);
}

// Forms whose value can tell more about other bindings when it is true or false.
bool Checker::conditional(const Node &node)
{
    const auto op = head(node);
    return op == "is" || op == "==" || op == "$if" || op == "do" || node.type == Node::Type::Symbol;
}

Type Checker::bind(const Node &node, Scope &scope, std::string_view op)
{
    const auto &p = node.children;
    const auto &binding = p[1];
    const std::string name(symbol(binding));
    if (name.empty()) fail(binding, "assignment requires a name");
    auto var = scope.vars.find(name);
    Global *global = nullptr;
    if (var == scope.vars.end() || var->second.global)
        if (const auto *found = definition(binding); found && binding_form(*found) && own(*found))
            global = global_of(*found);
    const bool definition = op == "$bind";
    const bool local_definition = definition && !module_of.contains(&node);
    if (local_definition)
    {
        if (scope.block && std::ranges::any_of(*scope.block, [&](const auto &entry) { return entry.first == name; }))
            fail(binding, "duplicate definition: " + name);
        if (scope.block)
            scope.block->emplace_back(name, var == scope.vars.end() ? std::nullopt : std::optional(var->second));
        global = nullptr;
    }
    if (!definition && var == scope.vars.end() && !global)
        fail(binding, "unknown assignment target: " + name);
    const auto previous = definition ? never : var != scope.vars.end() ? var->second.type : read_global(*this->definition(binding));
    const auto plain = expand(previous);
    if (op == "$set" && is_reference_type(plain.name))
    {
        auto element = referent(previous, binding);
        require(expression(p[2], scope, &element), element, p[2]);
        return scope.dead ? never : none;
    }
    // The declared type every assignment must conform to.
    std::shared_ptr<const Type> declared = binding.annotation;
    if (!local_definition && var != scope.vars.end() && var->second.annotation)
    {
        if (declared && *declared != *var->second.annotation)
            fail(binding, "cannot change the declared type of " + name);
        declared = var->second.annotation;
    }
    if (!declared && global && global->annotation) declared = global->annotation;
    Type value;
    std::shared_ptr<const Branches> facts;
    if (conditional(p[2]) && !declared)
    {
        auto branches = branch(p[2], scope);
        const auto before = scope.vars;
        scope = merge(branches.yes, branches.no);
        restore_guards(scope, before);
        value = branches.type;
        if (value == never) kill(scope);
        else
        {
            note(p[2], value);
            facts = std::make_shared<const Branches>(std::move(branches));
        }
    }
    else value = expression(p[2], scope, declared.get());
    if (scope.dead) return never;
    if (!definition) value = assigned_type(previous, value, p[2], op);
    if (declared) require(value, *declared, p[2]);
    var = scope.vars.find(name);
    if (!definition && var != scope.vars.end()) check_write(var->second, value, p[2]);
    if (global) assign_global(*global, value, p[2], scope);
    ++scope.version;
    trace(scope, name, value);
    for (auto &[other, entry] : scope.vars) entry.facts.reset();
    var = scope.vars.find(name);
    if (local_definition)
        var = scope.vars.insert_or_assign(name, Var{value, declared}).first;
    else if (var == scope.vars.end())
    {
        if (global) return none;
        var = scope.vars.emplace(name, Var{value, declared}).first;
    }
    else
    {
        var->second.type = after_write(var->second, value);
        var->second.annotation = declared;
        var->second.truth = 0;
    }
    var->second.facts = std::move(facts);
    var->second.facts_version = scope.version;
    return none;
}

// A field path x.a.b: the binding at its root and the field names.
std::pair<std::string, std::vector<std::string>> Checker::field_path(const Node &target)
{
    std::vector<std::string> path;
    const auto *root = &target;
    while (head(*root) == "." && root->children.size() == 3)
    {
        path.emplace_back(symbol(root->children[2]));
        root = &root->children[1];
    }
    std::ranges::reverse(path);
    return {std::string(symbol(*root)), std::move(path)};
}

Type Checker::assigned_type(const Type &previous, const Type &value, const Node &where, std::string_view op)
{
    const auto plain = expand(previous);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return assigned_type(member, value, where, op); });
    if (op == "$set" && is_reference_type(plain.name))
    {
        require(value, referent(previous, where), where);
        return previous;
    }
    if (op == "$set" && previous == object) return object;
    if (op == "$rebind")
    {
        if (previous != none && previous != object && !is_reference_type(plain.name))
            fail(where, "reference replacement requires a reference slot");
        const auto valid = [&](const auto &self, const Type &type) -> bool {
            const auto expanded = expand(type);
            return type == none || is_reference_type(expanded.name) ||
                (expanded.name == "Union" && std::ranges::all_of(expanded.subclass,
                    [&](const Type &member) { return self(self, member); }));
        };
        if (!valid(valid, value)) fail(where, "reference replacement requires a reference or nothing");
    }
    return value;
}

// The type of a value after an assignment to one of its fields.
Type Checker::with_field(const Type &type, std::span<const std::string> path, const Type &value, const Node &where, std::string_view op)
{
    const auto &name = path.front();
    const auto assigned = [&](const Type &field) {
        return path.size() == 1 ? assigned_type(field, value, where, op) : with_field(field, path.subspan(1), value, where, op);
    };
    if (type == never) return never;
    const auto plain = expand(type);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return with_field(member, path, value, where, op); });
    // Assigning a record a field it does not have adds the field.
    if (field_record(plain))
    {
        auto result = plain;
        for (auto &field : result.subclass)
            if (field.name.substr(1) == name)
            {
                field.subclass.front() = assigned(field.subclass.front());
                return result;
            }
        if (path.size() > 1 || op == "$rebind") fail(where, show(type) + " has no field " + name);
        result.subclass.push_back(field_entry(name, value));
        std::ranges::sort(result.subclass, {}, &Type::name);
        return result;
    }
    if (plain.name == "Record" && plain.subclass.empty()) return type;
    auto field = field_type(type, name, where);
    require(assigned(field), field, where);
    return type;
}

Type Checker::set_field(const std::vector<Node> &p, Scope &scope, std::string_view op)
{
    const auto [name, path] = field_path(p[1]);
    if (name.empty() || path.empty()) fail(p[1], "field assignment requires a field path");
    auto value = expression(p[2], scope);
    if (scope.dead) return never;
    if (auto var = scope.vars.find(name); var != scope.vars.end())
    {
        // A declared type reports a mismatch at the field.
        if (var->second.annotation) with_field(*var->second.annotation, path, value, p[2], op);
        auto updated = with_field(var->second.type, path, value, p[2], op);
        if (var->second.annotation) require(updated, *var->second.annotation, p[2]);
        check_write(var->second, updated, p[2]);
        var->second.type = after_write(var->second, updated);
        var->second.truth = 0;
        if (var->second.global)
            if (const auto *found = definition(name); found && binding_form(*found))
                if (auto *global = global_of(*found)) assign_global(*global, var->second.type, p[2], scope);
        ++scope.version;
        trace(scope, name, var->second.type);
        for (auto &[other, entry] : scope.vars) entry.facts.reset();
        return none;
    }
    const auto *found = definition(name);
    auto *global = found && own(*found) ? global_of(*found) : nullptr;
    if (!global) fail(p[1], "unknown record binding: " + name);
    assign_global(*global, with_field(read_global(*found), path, value, p[2], op), p[2], scope);
    return none;
}

void Checker::check_write(const Var &binding, const Type &value, const Node &where) const
{
    for (const auto &[guard, type] : binding.guards) require(value, type, where);
    for (const auto &type : binding.borrows) require(value, type, where);
}

Type Checker::after_write(const Var &binding, Type value) const
{
    for (const auto &type : binding.borrows) value = join(value, type);
    return value;
}

// move empties a binding, leaving nothing in it; & borrows it.
Type Checker::borrow(std::string_view op, const Node &target, Scope &scope)
{
    const auto name = symbol(target);
    // Functions, other modules and eval read a module binding at its
    // declared type, even while a move leaves nothing in it.
    const auto move_global = [&](Global &global) {
        if (global.annotation && !subtype(none, *global.annotation))
            fail(target, "cannot move " + std::string(name) + ": its declared type " + show(*global.annotation) +
                 " excludes nothing; move a local binding or declare (| " + show(*global.annotation) + " Nothing)");
        assign_global(global, none, target, scope);
    };
    Type type;
    if (const auto var = scope.vars.find(name); !name.empty() && var != scope.vars.end())
    {
        type = var->second.type;
        if (op == "move")
        {
            if (!var->second.borrows.empty()) fail(target, "cannot move " + std::string(name) + " while it is borrowed");
            // The code that runs eval still reads the binding at its type.
            if (var->second.imported && !subtype(none, *var->second.annotation))
                fail(target, "cannot move " + std::string(name) + ": the code running eval relies on its type " +
                     show(*var->second.annotation));
            var->second.type = none;
            var->second.truth = -1;
            var->second.facts.reset();
            ++scope.version;
            trace(scope, std::string(name), none);
        }
        else
        {
            // A borrowed binding can change through the reference, so it
            // keeps this type from now on.
            auto &binding = var->second;
            if (binding.guards.empty() && binding.annotation) type = *binding.annotation;
            if (binding.guards.empty() && !binding.annotation && binding.borrows.size() == 1)
                type = binding.borrows.front();
            require(binding.type, type, target);
            for (const auto &existing : binding.borrows)
                require(named("Ref", {type}), named("Ref", {existing}), target);
            if (!std::ranges::contains(binding.borrows, type)) binding.borrows.push_back(type);
            binding.type = type;
            binding.truth = 0;
            ++scope.version;
        }
        if (var->second.global && op == "move")
            if (auto *global = global_of(*definition(target))) move_global(*global);
    }
    else
    {
        type = expression(target, scope);
        const auto *found = name.empty() ? nullptr : definition(target);
        auto *global = found && own(*found) ? global_of(*found) : nullptr;
        if (global && op == "move") move_global(*global);
    }
    if (type != never) note(target, type);
    return op == "move" ? type : named("Ref", {type});
}

Type Checker::referent(const Type &reference, const Node &where) const
{
    if (reference == never) return never;
    const auto plain = expand(reference);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return referent(member, where); });
    if (is_reference_type(plain.name) && plain.name != "WeakRef")
        return plain.subclass.size() == 1 ? plain.subclass.front() : object;
    fail(where, "expected a reference, got " + show(reference));
}
}
