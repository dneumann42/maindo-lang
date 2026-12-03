#include "checker.hpp"

#include "../eval_internal.hpp"

#include <ranges>

namespace maindo::typecheck_detail
{
namespace
{
std::vector<Parameter> read_parameters(const std::vector<Node> &parts, std::size_t first)
{
    std::vector<Parameter> result;
    for (std::size_t i = first; i + 1 < parts.size(); ++i)
    {
        const auto &parameter = parts[i];
        const bool optional = pair_form(parameter);
        const auto &binding = optional ? parameter.children[1] : parameter;
        Parameter read{std::string(symbol(binding)), binding.annotation, optional ? &parameter.children[2] : nullptr};
        if (!read.annotation && i + 2 < parts.size() && is_type_node(parts[i + 1]))
            read.annotation = parts[++i].annotation;
        if (read.label.size() > 3 && read.label.ends_with("..."))
        {
            read.label.resize(read.label.size() - 3);
            read.rest = true;
        }
        result.push_back(std::move(read));
    }
    return result;
}
}

std::vector<std::optional<Type>> Checker::declared_arguments(const std::vector<Parameter> &parameters)
{
    std::vector<std::optional<Type>> args;
    for (const auto &parameter : parameters)
    {
        if (parameter.rest) args.emplace_back(named("List", {*parameter.annotation}));
        else args.emplace_back(*parameter.annotation);
    }
    return args;
}

const std::vector<Parameter> &Checker::parameters(const Node &definition, std::size_t first)
{
    const auto [found, added] = parameter_cache.try_emplace(&definition);
    if (added) found->second = read_parameters(definition.children, first);
    return found->second;
}

std::size_t Checker::closure_id(const Node &definition, std::size_t first, std::size_t module, Vars captured,
                       std::string label)
{
    std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(&definition));
    for (const auto &[name, var] : captured) key += " " + name + ":" + type_text(var.type);
    const auto [found, added] = closure_ids.try_emplace(key, closures.size());
    if (added)
    {
        for (auto &[name, var] : captured) var.facts.reset();
        closures.push_back({&definition, first, module, std::move(captured), std::move(label)});
    }
    return found->second;
}

Type Checker::closure_of(const Node &definition, std::size_t first, std::size_t module, Vars captured, std::string label)
{
    return named("$fn" + std::to_string(closure_id(definition, first, module, std::move(captured), std::move(label))));
}

const std::set<std::string> &Checker::mentions(const Node &node)
{
    const auto [found, added] = mentioned.try_emplace(&node);
    if (added)
    {
        const auto visit = [&](const auto &visit, const Node &part) -> void {
            if (part.type == Node::Type::Symbol) found->second.insert(part.lexeme);
            for (const auto &child : part.children) visit(visit, child);
        };
        visit(visit, node);
    }
    return found->second;
}

std::string Checker::location(const Node &node) const
{
    const auto *source = modules[current].source.source;
    if (!source || node.offset == UINT32_MAX || node.offset > source->text.size()) return {};
    const auto prefix = std::string_view(source->text).substr(0, node.offset);
    return " at line " + std::to_string(std::ranges::count(prefix, '\n') + 1);
}

Type Checker::lambda(const Node &node, Scope &scope)
{
    Vars captured;
    for (const auto &name : mentions(node))
        if (const auto var = scope.vars.find(name); var != scope.vars.end() && !var->second.global)
            captured.emplace(name, var->second);
    const auto id = closure_id(node, 1, current, std::move(captured), "(lambda" + location(node) + ")");
    const auto &parameters = this->parameters(node, 1);
    // A lambda whose parameters are all declared is checked where it is made.
    if (std::ranges::all_of(parameters, [](const Parameter &p) { return bool(p.annotation); }))
        specialize(node, 1, current, id, declared_arguments(parameters), node);
    return named("$fn" + std::to_string(id));
}

// Whether a closure can stand where a function of type expected goes.
// Code may call a Callable with any arguments, so a closure is one when
// its body accepts any its declared parameters admit.
bool Checker::closure_conforms(const Type &actual, const Type &expected)
{
    const auto id = std::stoul(actual.name.substr(3));
    const auto &closure = closures[id];
    const auto &parameters = this->parameters(*closure.definition, closure.first);
    if (expected == callable)
    {
        Type any{"Function", {}};
        for (const auto &parameter : parameters)
            if (!parameter.fallback && !parameter.rest)
                any.subclass.push_back(parameter.annotation ? *parameter.annotation : object);
        any.subclass.push_back(object);
        return closure_conforms(actual, any);
    }
    if (expected.name != "Function" || expected.subclass.empty()) return false;
    const auto count = expected.subclass.size() - 1;
    std::vector<std::optional<Type>> args;
    std::size_t slot = 0;
    for (const auto &parameter : parameters)
    {
        if (parameter.rest)
        {
            std::vector<Type> extra;
            for (; slot < count; ++slot) extra.push_back(expected.subclass[slot]);
            args.emplace_back(named("List", {unite(extra)}));
            continue;
        }
        if (slot < count) args.emplace_back(expected.subclass[slot++]);
        else if (parameter.fallback) args.emplace_back();
        else return false;
        if (parameter.annotation && args.back() && !subtype(*args.back(), *parameter.annotation))
        {
            closure_failure = "expected " + show(*parameter.annotation) + ", got " + show(*args.back());
            return false;
        }
    }
    if (slot < count) return false;
    try
    {
        const auto result = specialize(*closure.definition, closure.first, closure.module,
                                       closure.captured.empty() ? 0 : id, std::move(args), *closure.definition);
        return subtype(result, expected.subclass.back());
    }
    catch (const std::exception &error)
    {
        closure_failure = error.what();
        return false;
    }
}

std::string Checker::key_of(const Node &definition, std::size_t closure, const std::vector<std::optional<Type>> &args)
{
    auto key = std::to_string(reinterpret_cast<std::uintptr_t>(&definition)) + "#" + std::to_string(closure);
    for (const auto &arg : args) key += " " + (arg ? type_text(*arg) : std::string("$default"));
    return key;
}

std::string Checker::label_of(const Node &definition, std::size_t closure) const
{
    if (closure) return closures[closure].label;
    if (head(definition) == "fun") return "(fun " + std::string(symbol(definition.children[1])) + ")";
    return "(lambda" + location(definition) + ")";
}

// The result of running a definition's body with arguments of these
// types: the body is checked for each distinct combination of argument
// types it receives. A declared result bounds the result, which is
// otherwise inferred.
Type Checker::specialize(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                std::vector<std::optional<Type>> args, const Node &site)
{
    const auto &body = definition.children.back();
    for (const auto &arg : args)
        if (arg && *arg == never) return never;
    const auto &saved = modules[module].source.saved_procedure_scope;
    if (first == 2 && body.annotation && saved && saved(definition))
        return *body.annotation;
    const auto key = key_of(definition, closure, args);
    if (const auto found = memo.find(key); found != memo.end()) return found->second;
    if (const auto active = std::ranges::find(frames, key, &Frame::key); active != frames.end())
    {
        active->recursive = true;
        const auto index = static_cast<std::size_t>(active - frames.begin());
        for (auto &frame : frames | std::views::drop(index + 1)) frame.lowest = std::min(frame.lowest, index);
        return body.annotation ? *body.annotation : active->assumption;
    }
    if (frames.size() > 400) fail(site, "calls nest too deeply to infer their types; annotate the function");
    const auto index = frames.size();
    frames.push_back({key, never, false, index});
    struct Pop
    {
        std::vector<Frame> &frames;
        ~Pop() { frames.pop_back(); }
    } pop{frames};
    Type result;
    for (int round = 0;; ++round)
    {
        frames[index].recursive = false;
        result = check_body(definition, first, module, closure, args);
        if (body.annotation || !frames[index].recursive || result == frames[index].assumption) break;
        if (round == 8)
        {
            const Switch in(*this, module);
            fail(definition, "cannot infer the result type of " + label_of(definition, closure) +
                 "; annotate its result with -> Type");
        }
        frames[index].assumption = join(frames[index].assumption, result);
    }
    if (frames[index].lowest == index) memo.emplace(key, result);
    else frames[index - 1].lowest = std::min(frames[index - 1].lowest, frames[index].lowest);
    return result;
}

Type Checker::check_body(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                const std::vector<std::optional<Type>> &args)
{
    const Switch in(*this, module);
    const auto &parameters = this->parameters(definition, first);
    const auto &body = definition.children.back();
    std::vector<Type> returns;
    Scope scope;
    scope.returns = &returns;
    scope.result = body.annotation.get();
    if (closure) scope.vars = closures[closure].captured;
    const auto &owner = modules[module];
    const auto &lookup_scope = owner.source.saved_procedure_scope;
    const auto *saved_scope = first == 2 && lookup_scope ? lookup_scope(definition) : nullptr;
    struct RestoreScope
    {
        Checker &checker;
        const EvalTypeScope *scope;
        const SourceText *document;
        std::size_t module;
        ~RestoreScope()
        {
            checker.procedure_scope = scope;
            checker.procedure_document = document;
            checker.procedure_module = module;
        }
    } restore{*this, procedure_scope, procedure_document, procedure_module};
    if (!closure)
    {
        procedure_scope = saved_scope;
        procedure_module = module;
        procedure_document = nullptr;
        if (saved_scope)
            if (const auto found = saved_scope->functions.find(symbol(definition.children[1]));
                found != saved_scope->functions.end())
                procedure_document = found->second.document.get();
    }
    if (saved_scope)
        for (const auto &[name, type] : saved_scope->globals)
            scope.vars.try_emplace(name, Var{type, std::make_shared<const Type>(type)});
    else if (first == 2 && owner.source.environment_procedure && owner.source.environment_procedure(definition))
    {
        scope.vars.insert(owner.environment_globals.begin(), owner.environment_globals.end());
        for (const auto &binding : owner.source.environment_bindings)
            scope.vars.try_emplace(binding.name, Var{binding.type,
                std::make_shared<const Type>(binding.type)});
    }
    for (std::size_t i = 0; i < parameters.size(); ++i)
    {
        const auto &parameter = parameters[i];
        Type type;
        if (i < args.size() && args[i]) type = *args[i];
        else if (parameter.fallback)
        {
            type = expression(*parameter.fallback, scope, parameter.annotation.get());
            if (parameter.annotation) require(type, *parameter.annotation, *parameter.fallback);
        }
        else type = parameter.annotation ? *parameter.annotation : object;
        const auto declared = parameter.rest && parameter.annotation
            ? std::make_shared<const Type>(named("List", {*parameter.annotation})) : parameter.annotation;
        scope.vars.insert_or_assign(parameter.label, Var{type, declared});
    }
    auto result = expression(body, scope, nullptr, true);
    for (const auto &returned : returns)
    {
        if (body.annotation) require(returned, *body.annotation, body);
        result = join(result, returned);
    }
    auto [found, added] = results.try_emplace(&definition, result);
    if (!added) found->second = join(found->second, result);
    if (std::ranges::all_of(args, [](const auto &arg) { return arg && !mentions_closure(*arg); }) &&
        std::ranges::none_of(parameters, &Parameter::rest))
    {
        std::string key;
        std::vector<Type> arguments;
        for (const auto &arg : args)
        {
            key += type_text(*arg) + " ";
            arguments.push_back(*arg);
        }
        auto [proof, fresh] = proofs[&definition][closure].try_emplace(key, Proof{std::move(arguments), result});
        if (!fresh) proof->second.result = join(proof->second.result, result);
    }
    return result;
}

std::vector<Checker::Argument> Checker::argument_list(const std::vector<Node> &p, Scope &scope,
                                    const std::vector<Parameter> *parameters)
{
    std::vector<Argument> result;
    std::size_t positional = 0;
    for (std::size_t i = 1; i < p.size() && !scope.dead; ++i)
    {
        const bool labelled = pair_form(p[i]) && !symbol(p[i].children[1]).empty();
        const auto &value = labelled ? p[i].children[2] : p[i];
        std::string label = labelled ? std::string(symbol(p[i].children[1])) : std::string{};
        const Type *expected = nullptr;
        if (parameters)
        {
            const auto match = labelled
                ? std::ranges::find(*parameters, label, &Parameter::label)
                : parameters->begin() + static_cast<std::ptrdiff_t>(std::min(positional++, parameters->size()));
            if (match != parameters->end() && match->annotation && !match->rest) expected = match->annotation.get();
        }
        auto type = expression(value, scope, expected);
        if (labelled && type != never) note(p[i], tuple);
        result.push_back({&value, std::move(label), std::move(type)});
    }
    return result;
}

// The types a call passes to each parameter, or nothing for a default.
std::vector<std::optional<Type>> Checker::bind_arguments(const std::vector<Parameter> &parameters,
                                                const std::vector<Argument> &args, const Node &node,
                                                std::string_view name) const
{
    std::vector<std::optional<Type>> bound(parameters.size());
    std::vector<bool> given(parameters.size());
    std::vector<Type> extra;
    std::size_t positional = 0;
    const bool rest = !parameters.empty() && parameters.back().rest;
    const auto fixed = parameters.size() - rest;
    for (const auto &arg : args)
    {
        std::size_t index = 0;
        if (!arg.label.empty())
        {
            while (index < fixed && parameters[index].label != arg.label) ++index;
            if (index == fixed) fail(*arg.node, "unknown named argument " + arg.label + " for " + std::string(name));
        }
        else if (positional < fixed) index = positional++;
        else if (rest)
        {
            if (const auto &element = parameters.back().annotation) require(arg.type, *element, *arg.node);
            extra.push_back(arg.type);
            continue;
        }
        else fail(node, "too many arguments for " + std::string(name));
        if (given[index]) fail(*arg.node, "duplicate argument " + parameters[index].label);
        given[index] = true;
        if (parameters[index].annotation) require(arg.type, *parameters[index].annotation, *arg.node);
        bound[index] = arg.type;
    }
    for (std::size_t i = 0; i < fixed; ++i)
        if (!given[i] && !parameters[i].fallback)
            fail(node, "missing argument " + parameters[i].label + " for " + std::string(name));
    if (rest) bound.back() = named("List", {unite(extra)});
    return bound;
}

Type Checker::call_definition(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                     const std::vector<Argument> &args, const Node &node, std::string_view name)
{
    if (std::ranges::any_of(args, [](const Argument &arg) { return arg.type == never; })) return never;
    const auto &parameters = this->parameters(definition, first);
    auto bound = bind_arguments(parameters, args, node, name);
    return specialize(definition, first, module, closure, std::move(bound), node);
}

// Calls a value: a function the checker knows, a function type, a
// generic, or a union of them.
Type Checker::call_value(const Type &type, const std::vector<Argument> &args, const Node &node)
{
    if (type == never || std::ranges::any_of(args, [](const Argument &arg) { return arg.type == never; }))
        return never;
    const auto plain = expand(type);
    if (closure_type(plain))
    {
        const auto id = std::stoul(plain.name.substr(3));
        const auto &closure = closures[id];
        return call_definition(*closure.definition, closure.first, closure.module,
                               closure.captured.empty() ? 0 : id, args, node, closure.label);
    }
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return call_value(member, args, node); });
    if (plain.name == "Function" && !plain.subclass.empty())
    {
        if (args.size() + 1 != plain.subclass.size())
            fail(node, "wrong argument count for a function of type " + show(type));
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            if (!args[i].label.empty()) fail(*args[i].node, "a function value takes no named arguments");
            require(args[i].type, plain.subclass[i], *args[i].node);
        }
        return plain.subclass.back();
    }
    if (plain == generic_type) return object;
    if (plain == callable || plain.name == "Function")
    {
        if (args.empty()) return object;
        fail(node, "a Callable may expect any arguments; give it a function type such as (" +
             std::string(args.size() == 1 ? "Int" : "Int String") + " -> Object) to call it with arguments");
    }
    if (plain.name == "Intersection")
    {
        // A function type a runtime test confirmed bounds the result.
        const Type *function = nullptr;
        for (const auto &member : plain.subclass)
            if (member.name == "Function" && !member.subclass.empty())
            {
                function = &member;
                if (args.size() + 1 == member.subclass.size() &&
                    std::ranges::all_of(std::views::iota(std::size_t{0}, args.size()), [&](std::size_t i) {
                        return args[i].label.empty() && subtype(args[i].type, member.subclass[i]);
                    }))
                    return call_value(member, args, node);
            }
        if (function) return call_value(*function, args, node);
        for (const auto &member : plain.subclass)
            if (closure_type(member) || member.name == "Function" || member == generic_type)
                return call_value(member, args, node);
    }
    fail(node, "cannot call a value of type " + show(type));
}

Type Checker::call(const Node &node, std::string_view op, bool local, Scope &scope, const Type *expected)
{
    const auto &p = node.children;
    const auto &callee = p.front();
    if (!local)
    {
        const auto *primitive = !core_member(node).empty() ? find_primitive(core_member(node)) : nullptr;
        const Node *found = primitive ? nullptr : definition(callee);
        if (!found && !primitive && callee.type == Node::Type::TypeLiteral) found = definition(op);
        if (found && head(*found) == "fun")
        {
            const auto &parameters = this->parameters(*found, 2);
            auto args = argument_list(p, scope, &parameters);
            if (scope.dead) return never;
            return call_definition(*found, 2, owner(*found), 0, args, node, symbol(found->children[1]));
        }
        if (found && binding_form(*found))
            if (auto *operation = generic(callee))
            {
                auto args = argument_list(p, scope);
                if (scope.dead) return never;
                return dispatch(*operation, args, node);
            }
        if (!found)
            if (const auto *named_primitive = primitive ? primitive : find_primitive(op))
                return primitive_call(*named_primitive, node, scope, expected);
    }
    auto function = expression(callee, scope);
    auto args = argument_list(p, scope);
    if (scope.dead) return never;
    return call_value(function, args, node);
}
}
