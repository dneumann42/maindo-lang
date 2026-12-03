#include "checker.hpp"

namespace maindo::typecheck_detail
{
void Checker::kill(Scope &scope) { scope.dead = true; }

Scope Checker::merge(const Scope &left, const Scope &right) const
{
    if (left.dead) return right;
    if (right.dead) return left;
    Scope result = left;
    result.version = std::max(left.version, right.version) + 1;
    for (auto &[name, var] : result.vars)
    {
        var.facts.reset();
        const auto other = right.vars.find(name);
        if (other == right.vars.end()) continue;
        var.type = join(var.type, other->second.type);
        for (const auto &type : other->second.borrows)
            if (!std::ranges::contains(var.borrows, type)) var.borrows.push_back(type);
        for (auto guard = var.guards.begin(); guard != var.guards.end();)
            if (const auto match = other->second.guards.find(guard->first); match != other->second.guards.end())
            {
                guard->second = join(guard->second, match->second);
                ++guard;
            }
            else guard = var.guards.erase(guard);
        if (var.truth != other->second.truth) var.truth = 0;
        if (!var.annotation) var.annotation = other->second.annotation;
    }
    for (const auto &[name, var] : right.vars)
        if (!result.vars.contains(name)) result.vars.emplace(name, var).first->second.facts.reset();
    return result;
}

bool Checker::same(const Scope &left, const Scope &right)
{
    if (left.dead != right.dead || left.vars.size() != right.vars.size()) return false;
    return std::ranges::equal(left.vars, right.vars, [](const auto &a, const auto &b) {
        return a.first == b.first && a.second.type == b.second.type &&
            a.second.borrows == b.second.borrows && a.second.guards == b.second.guards &&
            a.second.truth == b.second.truth && a.second.facts == b.second.facts;
    });
}

void Checker::close_block(Scope &scope, Block &block)
{
    for (auto it = block.rbegin(); it != block.rend(); ++it)
    {
        if (it->second) scope.vars.insert_or_assign(it->first, *it->second);
        else scope.vars.erase(it->first);
    }
}

void Checker::narrow(Scope &scope, std::string_view name, const Type &type, int truth)
{
    const auto found = scope.vars.find(name);
    if (found == scope.vars.end() || !found->second.borrows.empty()) return;
    found->second.type = type;
    if (truth) found->second.truth = truth;
    found->second.facts.reset();
    if (type == never) kill(scope);
}

// Evaluates a condition: the scopes in which its value is true and false.
Branches Checker::branch(const Node &node, Scope scope)
{
    if (scope.dead) return {scope, scope, never};
    const auto op = head(node);
    const auto &p = node.children;
    if (op == "do" && p.size() > 1 && !scope.vars.contains(op))
    {
        Block block;
        auto *outer = std::exchange(scope.block, &block);
        for (std::size_t i = 1; i + 1 < p.size() && !scope.dead; ++i) expression(p[i], scope);
        auto result = branch(p.back(), std::move(scope));
        for (auto *side : {&result.yes, &result.no})
        {
            close_block(*side, block);
            side->block = outer;
        }
        note(node, result.type);
        return result;
    }
    if (op == "$if" && (p.size() == 3 || p.size() == 4) && !scope.vars.contains(op))
    {
        auto condition = branch(p[1], std::move(scope));
        auto yes = branch(p[2], std::move(condition.yes));
        Branches no = p.size() == 4 ? branch(p[3], std::move(condition.no))
                                    : Branches{condition.no, condition.no, none};
        if (p.size() == 3) kill(no.yes);
        const auto reached = [](const Branches &side) { return !side.yes.dead || !side.no.dead; };
        auto type = join(reached(yes) ? yes.type : never, reached(no) ? no.type : never);
        if (type != never) note(node, type);
        return {merge(yes.yes, no.yes), merge(yes.no, no.no), type};
    }
    const auto name = symbol(node);
    if (const auto var = scope.vars.find(name); !name.empty() && var != scope.vars.end())
    {
        Branches result{scope, scope, var->second.type};
        if (var->second.facts && var->second.facts_version == scope.version)
        {
            result.yes = var->second.facts->yes;
            result.no = var->second.facts->no;
            for (auto *side : {&result.yes, &result.no})
            {
                side->vars.insert_or_assign(std::string(name), var->second);
                side->block = scope.block;
                side->version = scope.version;
            }
        }
        if (var->second.truth > 0) kill(result.no);
        if (var->second.truth < 0) kill(result.yes);
        narrow(result.yes, name, truthy(var->second.type), 1);
        narrow(result.no, name, falsy(var->second.type), -1);
        note(node, var->second.type);
        return result;
    }
    auto type = expression(node, scope);
    Branches result{scope, scope, type};
    if (scope.dead) return result;
    // The literals true, false and nothing take only one branch.
    if (name == "true") kill(result.no);
    if (name == "false" || name == "nothing") kill(result.yes);
    if (op == "is" && p.size() == 3 && is_type_node(p[2]))
    {
        const auto &tested = *p[2].annotation;
        narrow_path(result.yes, p[1], [&](const Type &type) { return meet(type, tested); }, &node);
        narrow_path(result.no, p[1], [&](const Type &type) { return minus(type, tested); }, &node);
    }
    // Comparing with nothing or a symbol of its own type tests for that type.
    if (op == "==" && p.size() == 3)
        for (const auto &[left, right] : {std::pair{&p[1], &p[2]}, std::pair{&p[2], &p[1]}})
        {
            const auto other = recorded.find(right);
            if (other == recorded.end()) continue;
            const auto value = expand(other->second);
            if (value != none && !is_symbol_type(value, *this)) continue;
            narrow_path(result.yes, *left, [&](const Type &type) { return meet(type, value); });
            narrow_path(result.no, *left, [&](const Type &type) { return minus(type, value); });
        }
    if (head(node) == ".")
    {
        narrow_path(result.yes, node, [&](const Type &type) { return truthy(type); });
        narrow_path(result.no, node, [&](const Type &type) { return falsy(type); });
    }
    if (truthy(type) == never) kill(result.yes);
    if (falsy(type) == never) kill(result.no);
    return result;
}

// Narrows the type of a local binding, or of a field path x.a.b on one:
// the binding's value then has the narrowed field.
void Checker::narrow_path(Scope &scope, const Node &target, const std::function<Type(const Type &)> &narrowing,
                 const Node *guard)
{
    const auto [name, path] = field_path(target);
    const auto var = scope.vars.find(name);
    if (name.empty() || var == scope.vars.end() || scope.dead) return;
    const Switch quiet(*this, current);
    try
    {
        auto field = var->second.type;
        for (const auto &step : path) field = field_type(field, step, target);
        auto refined = refine(var->second.type, path, narrowing(field));
        auto &binding = var->second;
        if (!binding.borrows.empty())
        {
            if (!guard || !path.empty() || !std::ranges::all_of(binding.borrows,
                    [&](const Type &type) { return subtype(type, refined); }))
                return;
            binding.type = refined;
            binding.facts.reset();
        }
        else narrow(scope, name, refined);
        if (guard && path.empty()) binding.guards.insert_or_assign(guard, refined);
    }
    catch (const std::exception &) {}
}

// A type whose field at path has the narrowed type. A union keeps the
// members whose field can have it.
Type Checker::refine(const Type &type, std::span<const std::string> path, const Type &narrowed) const
{
    if (path.empty()) return narrowed;
    const auto plain = expand(type);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return refine(member, path, narrowed); });
    const auto fields = fields_of(plain);
    if (!fields || !fields->contains(path.front())) return type;
    const auto &old = fields->at(path.front());
    auto field = path.size() == 1 ? meet(old, narrowed) : refine(old, path.subspan(1), narrowed);
    if (field == never) return never;
    Type result{"Record", {}};
    for (const auto &[name, member] : *fields)
        result.subclass.push_back(field_entry(name, name == path.front() ? field : member));
    return result;
}

void Checker::restore_guards(Scope &scope, const Vars &before)
{
    for (auto &[name, binding] : scope.vars)
        if (const auto original = before.find(name); original != before.end())
            binding.guards = original->second.guards;
}

Type Checker::choose(const Node &node, Scope &scope, const Type *expected)
{
    const auto &p = node.children;
    const auto before = scope.vars;
    auto condition = branch(p[1], std::move(scope));
    auto yes = expression(p[2], condition.yes, expected);
    auto no = p.size() == 4 ? expression(p[3], condition.no, expected) : (condition.no.dead ? never : none);
    scope = merge(condition.yes, condition.no);
    restore_guards(scope, before);
    if (condition.yes.dead && condition.no.dead) kill(scope);
    return join(yes, no);
}

Type Checker::loop(const Node &node, Scope &scope)
{
    const auto &p = node.children;
    // Each pass starts with the types the previous passes left; the loop
    // is checked until they settle.
    for (int round = 0;; ++round)
    {
        auto condition = branch(p[1], scope);
        auto body = condition.yes;
        expression(p[2], body);
        auto next = merge(scope, body);
        restore_guards(next, scope.vars);
        if (same(next, scope))
        {
            restore_guards(condition.no, scope.vars);
            scope = std::move(condition.no);
            return scope.dead ? never : none;
        }
        if (round == 12)
        {
            std::string names;
            for (const auto &[name, var] : next.vars)
                if (const auto old = scope.vars.find(name); old != scope.vars.end() && old->second.type != var.type)
                    names += (names.empty() ? "" : ", ") + name;
            fail(node, "the types of " + names + " keep growing in this loop; annotate them");
        }
        scope = std::move(next);
    }
}

Type Checker::catch_raised(const std::vector<Node> &p, Scope &scope)
{
    std::map<std::string, Type> assigned;
    auto *outer = std::exchange(scope.trace, &assigned);
    auto handler = scope;
    handler.trace = outer;
    auto result = expression(p[1], scope);
    scope.trace = outer;
    // The handler runs after any part of the body.
    auto after = scope;
    after.dead = false;
    handler = merge(handler, after);
    for (const auto &[name, type] : assigned)
    {
        trace(scope, name, type);
        if (auto var = handler.vars.find(name); var != handler.vars.end() && var->second.borrows.empty())
            var->second.type = join(var->second.type, type);
    }
    const std::string name(symbol(p[2]));
    Block block;
    handler.block = &block;
    const auto previous = handler.vars.find(name);
    block.emplace_back(name, previous == handler.vars.end() ? std::nullopt : std::optional(previous->second));
    handler.vars.insert_or_assign(name, Var{object});
    auto recovered = expression(p[3], handler);
    close_block(handler, block);
    handler.block = scope.block;
    scope = merge(scope, handler);
    return join(result, recovered);
}
}
