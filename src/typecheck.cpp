#include "typecheck.hpp"
#include "ast.hpp"
#include "diagnostics.hpp"
#include "runtime.hpp"

#include <charconv>
#include <map>
#include <set>

namespace maindo
{
namespace
{
const Type dynamic{"?", {}};
const Type number{"Number", {}};
const Type none{"Nothing", {}};
const Type boolean{"Boolean", {}};
const Type bottom{"Never", {}};

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

std::string_view head(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front()) : "";
}

struct Binding
{
    Type type;
    std::shared_ptr<const Type> annotation;
};

struct NumericAddition
{
    Type left;
    Type right;
    Type result;
};

struct Environment
{
    std::map<std::string, Binding, std::less<>> names;
    std::vector<Type> *returns = nullptr;
    std::vector<NumericAddition> *additions = nullptr;
    bool top_level = false;
};

struct Signature
{
    std::vector<std::string> labels;
    std::vector<Type> parameters;
    Type result = dynamic;
    std::vector<NumericAddition> additions;
    bool inferring = false;
    bool ready = false;
    const Node *definition = nullptr;
};

struct Method
{
    std::vector<Type> parameters;
    Type result;
};

class Checker
{
public:
    Checker(const SourceText *source, ResolveTypeCall resolve)
        : source(source), resolve_call(std::move(resolve)) {}

    void run(const Node &program)
    {
        const bool sequence = head(program) == "do";
        if (sequence)
        {
            for (const auto &form : program.children) collect(form);
            for (const auto &form : program.children)
            {
                if (head(form) == ":=")
                    expression(form, global);
            }
            for (auto &[name, signature] : functions) infer_function(signature);
            global.names.clear();
            methods.clear();
            legacy.clear();
        }
        global.top_level = true;
        expression(program, global);
    }

private:
    const SourceText *source;
    ResolveTypeCall resolve_call;
    Environment global;
    std::size_t next_variable = 0;
    std::map<std::string, Type> substitutions;
    std::map<std::string, Signature, std::less<>> functions;
    std::map<std::string, std::vector<Method>, std::less<>> methods;
    std::set<std::string, std::less<>> legacy;
    std::set<std::string, std::less<>> commands;
    std::map<std::string, std::size_t, std::less<>> generics;
    std::map<std::string, std::string, std::less<>> class_bindings;
    std::map<std::string, std::vector<std::string>, std::less<>> bases;
    std::map<std::string, std::map<std::string, Type, std::less<>>, std::less<>> fields;

    [[noreturn]] void fail(const Node &node, std::string message) const
    {
        if (source && !source->name.empty())
            throw Diagnostic(std::move(message), source_trace(*source, node.offset, "type check"));
        throw std::runtime_error(std::move(message));
    }

    Type fresh()
    {
        return {"$" + std::to_string(next_variable++), {}};
    }

    static bool variable(const Type &type)
    {
        return type.name.starts_with('$');
    }

    Type resolved(Type type) const
    {
        if (variable(type))
        {
            const auto it = substitutions.find(type.name);
            if (it != substitutions.end()) return resolved(it->second);
        }
        for (auto &parameter : type.subclass) parameter = resolved(std::move(parameter));
        if (type.name == "Union" && !type.subclass.empty() &&
            std::ranges::all_of(type.subclass, [&](const auto &p) { return p == type.subclass.front(); }))
            return type.subclass.front();
        return type;
    }

    static bool contains(const Type &type, std::string_view variable_name)
    {
        return type.name == variable_name || std::ranges::any_of(type.subclass, [&](const auto &item) {
            return contains(item, variable_name);
        });
    }

    bool nominal(std::string_view actual, std::string_view expected, std::set<std::string_view> &seen) const
    {
        if (actual == expected) return true;
        if (!seen.insert(actual).second) return false;
        const auto it = bases.find(actual);
        return it != bases.end() && std::ranges::any_of(it->second, [&](const auto &base) {
            return nominal(base, expected, seen);
        });
    }

    bool subtype(const Type &actual, const Type &expected) const
    {
        if (actual == bottom || is_subtype(actual, expected)) return true;
        if (actual.name == "Union")
            return std::ranges::all_of(actual.subclass, [&](const auto &member) {
                return subtype(member, expected);
            });
        if (expected.name == "Union")
            return std::ranges::any_of(expected.subclass, [&](const auto &member) {
                return subtype(actual, member);
            });
        if (actual.name == "List" && expected.name == "List" &&
            actual.subclass.size() == 1 && expected.subclass.size() == 1)
            return subtype(actual.subclass.front(), expected.subclass.front());
        std::set<std::string_view> seen;
        return actual.subclass.empty() && expected.subclass.empty() &&
               nominal(actual.name, expected.name, seen);
    }

    bool unknown(const Type &type) const
    {
        return type == dynamic || type.name == "Any" || variable(type) ||
               (type.name == "List" && type.subclass.empty()) ||
               std::ranges::any_of(type.subclass, [&](const auto &p) { return unknown(p); });
    }

    void require(Type given, Type expected, const Node &where)
    {
        given = resolved(std::move(given));
        expected = resolved(std::move(expected));
        if (given == expected || given == dynamic || expected == dynamic ||
            given.name == "Any" || expected.name == "Any" || given == bottom) return;
        if (variable(expected) || variable(given))
        {
            if (!variable(expected)) std::swap(expected, given);
            if (contains(given, expected.name)) fail(where, "recursive inferred type");
            substitutions.insert_or_assign(expected.name, std::move(given));
            return;
        }
        if (given.name == "Union")
        {
            for (const auto &item : given.subclass) require(item, expected, where);
            return;
        }
        if (given.name == "Function" && expected.name == "Callable") return;
        if (given.name == "Callable" && expected.name == "Function") return;
        if (given.name == "Function" && expected.name == "Function" &&
            given.subclass.size() == expected.subclass.size())
        {
            for (std::size_t i = 0; i + 1 < given.subclass.size(); ++i)
                require(expected.subclass[i], given.subclass[i], where);
            require(given.subclass.back(), expected.subclass.back(), where);
            return;
        }
        if (given.name == "List" && expected.name == "List")
        {
            if (given.subclass.size() == 1 && expected.subclass.size() == 1)
                require(given.subclass.front(), expected.subclass.front(), where);
            return;
        }
        if (!subtype(given, expected))
            fail(where, "expected " + type_text(expected) + ", got " + type_text(given));
    }

    Type join(Type left, Type right)
    {
        left = resolved(std::move(left));
        right = resolved(std::move(right));
        if (subtype(left, right)) return right;
        if (subtype(right, left)) return left;
        if (left.name == "List" && right.name == "List" &&
            left.subclass.size() == 1 && right.subclass.size() == 1)
            return {"List", {join(left.subclass.front(), right.subclass.front())}};
        if (left == dynamic || right == dynamic || left.name == "Any" || right.name == "Any")
            return dynamic;
        Type result{"Union", {}};
        const auto add = [&](Type type) {
            if (std::ranges::find(result.subclass, type) == result.subclass.end())
                result.subclass.push_back(std::move(type));
        };
        for (auto *type : {&left, &right})
        {
            if (type->name == "Union")
                for (auto &member : type->subclass) add(std::move(member));
            else add(std::move(*type));
        }
        return result;
    }

    void validate(const Type &type, const Node &where) const
    {
        if (type.subclass.size() > (type.name == "List" ? 1u : 0u))
            fail(where, "invalid type application " + type_text(type));
        if (type.name == "Never" || type.name == "Union" || type.name == "Function" || type.name.starts_with('$') || type.name == "?")
            fail(where, "reserved type name " + type.name);
        for (const auto &parameter : type.subclass) validate(parameter, where);
    }

    Signature signature(const Node &definition, std::size_t first)
    {
        Signature result;
        result.definition = &definition;
        for (std::size_t i = first; i + 1 < definition.children.size(); ++i)
        {
            const auto &binding = parameter_binding(definition.children[i]);
            if (binding.annotation) validate(*binding.annotation, binding);
            result.labels.emplace_back(symbol(binding));
            result.parameters.push_back(binding.annotation ? *binding.annotation : fresh());
        }
        return result;
    }

    static bool typed_method(const std::vector<Node> &parts)
    {
        return std::any_of(parts.begin() + 2, parts.end() - 1, [](const auto &parameter) {
            return bool(parameter_binding(parameter).annotation);
        });
    }

    void collect(const Node &form)
    {
        const auto &p = form.children;
        if (head(form) == "fun" && p.size() >= 3)
        {
            functions.try_emplace(std::string(symbol(p[1])), signature(form, 2));
        }
        else if (head(form) == "command" && p.size() >= 3)
            commands.emplace(symbol(p[1]));
        else if (head(form) == ":=" && p.size() == 3)
        {
            if (head(p[2]) == "generic" && p[2].children.size() == 3)
            {
                const auto &arity = p[2].children[2];
                std::size_t count;
                const auto *end = arity.lexeme.data() + arity.lexeme.size();
                const auto result = std::from_chars(arity.lexeme.data(), end, count);
                if (arity.type == Node::Type::Number && result.ec == std::errc{} &&
                    result.ptr == end && count > 0)
                    generics.emplace(symbol(p[1]), count);
            }
            if (head(p[2]) == "class" && p[2].children.size() == 4)
            {
                const auto &parts = p[2].children;
                const std::string name(symbol(parts[1]));
                class_bindings.emplace(symbol(p[1]), name);
                auto &parents = bases[name];
                auto &members = fields[name];
                if (head(parts[3]) == "do")
                    for (std::size_t i = 1; i < parts[3].children.size(); ++i)
                    {
                        const auto &field = parts[3].children[i];
                        if (!field.annotation) continue;
                        validate(*field.annotation, field);
                        members.emplace(symbol(field), *field.annotation);
                    }
                if (head(parts[2]) == "list")
                    for (std::size_t i = 1; i < parts[2].children.size(); ++i)
                    {
                        const auto it = class_bindings.find(symbol(parts[2].children[i]));
                        if (it != class_bindings.end()) parents.push_back(it->second);
                    }
            }
        }
    }

    void publish_method(const Node &form, Type result)
    {
        const auto &parts = form.children;
        if (!typed_method(parts))
        {
            legacy.emplace(symbol(parts[1]));
            return;
        }
        Method method;
        for (std::size_t i = 2; i + 1 < parts.size(); ++i)
        {
            const auto &parameter = parameter_binding(parts[i]);
            method.parameters.push_back(parameter.annotation ? *parameter.annotation : Type{"Any", {}});
        }
        if (const auto generic = generics.find(symbol(parts[1])); generic != generics.end() &&
            method.parameters.size() != generic->second)
            fail(form, "wrong method arity for " + std::string(symbol(parts[1])));
        method.result = unknown(result) ? dynamic : std::move(result);
        auto &overloads = methods[std::string(symbol(parts[1]))];
        const auto existing = std::ranges::find_if(overloads, [&](const auto &entry) {
            return entry.parameters == method.parameters;
        });
        if (existing == overloads.end()) overloads.push_back(std::move(method));
        else *existing = std::move(method);
    }

    Type infer_body(Signature &sig, std::size_t first, Environment scope)
    {
        const auto &parts = sig.definition->children;
        if (parts.size() <= first) return dynamic;
        std::vector<Type> returns;
        scope.returns = &returns;
        scope.additions = &sig.additions;
        scope.top_level = false;
        for (std::size_t i = 0; i < sig.parameters.size(); ++i)
        {
            const auto &parameter = parts[first + i];
            const auto &binding = parameter_binding(parameter);
            if (&parameter != &binding)
            {
                auto value = expression(parameter.children[2], scope);
                if (binding.annotation) require(value, *binding.annotation, parameter);
            }
            scope.names.insert_or_assign(sig.labels[i], Binding{sig.parameters[i], binding.annotation});
        }
        const auto &body = parts.back();
        auto result = expression(body, scope);
        for (const auto &returned : returns)
        {
            if (body.annotation) require(returned, *body.annotation, body);
            else result = join(std::move(result), returned);
        }
        return body.annotation ? *body.annotation : std::move(result);
    }

    void infer_function(Signature &sig)
    {
        if (sig.ready || sig.inferring) return;
        sig.inferring = true;
        auto stable = global;
        for (auto &[name, binding] : stable.names)
            if (!binding.annotation) binding.type = dynamic;
        sig.result = infer_body(sig, 2, std::move(stable));
        sig.inferring = false;
        sig.ready = true;
    }

    Type instantiate(Type type, std::map<std::string, Type> &replacements)
    {
        type = resolved(std::move(type));
        if (variable(type))
        {
            auto it = replacements.find(type.name);
            if (it == replacements.end()) it = replacements.emplace(type.name, fresh()).first;
            return it->second;
        }
        for (auto &item : type.subclass) item = instantiate(std::move(item), replacements);
        return type;
    }

    Type call(Signature &sig, const Node &node, Environment &scope)
    {
        infer_function(sig);
        const auto &p = node.children;
        std::map<std::string, Type> replacements;
        std::size_t positional = 0;
        for (std::size_t i = 1; i < p.size(); ++i)
        {
            const auto &binding = parameter_binding(p[i]);
            std::size_t index;
            if (&binding != &p[i])
            {
                const auto it = std::ranges::find(sig.labels, symbol(binding));
                index = static_cast<std::size_t>(it - sig.labels.begin());
            }
            else index = positional++;
            auto value = expression(&binding == &p[i] ? p[i] : p[i].children[2], scope);
            if (index >= sig.parameters.size()) continue;
            auto expected = sig.inferring ? sig.parameters[index] : instantiate(sig.parameters[index], replacements);
            require(value, expected, p[i]);
        }
        if (sig.inferring) return sig.result;
        for (const auto &addition : sig.additions)
        {
            auto left = resolved(instantiate(addition.left, replacements));
            auto right = resolved(instantiate(addition.right, replacements));
            auto result = instantiate(addition.result, replacements);
            if (left == number && right == number) require(number, result, node);
            else if (scope.additions && (variable(left) || variable(right)))
                scope.additions->push_back({std::move(left), std::move(right), std::move(result)});
        }
        return resolved(instantiate(sig.result, replacements));
    }

    Type imported_call(const Node &definition, const Node &call_node, Environment &scope)
    {
        auto imported = signature(definition, 2);
        imported.ready = true;
        const auto &body = definition.children.back();
        imported.result = body.annotation ? *body.annotation : dynamic;
        return call(imported, call_node, scope);
    }

    Type procedure_type(Signature &sig, bool polymorphic)
    {
        auto types = sig.parameters;
        types.push_back(sig.result);
        Type result{"Function", std::move(types)};
        if (!polymorphic) return resolved(std::move(result));
        std::map<std::string, Type> replacements;
        return instantiate(std::move(result), replacements);
    }

    Type indirect_call(Type callee, const std::vector<Type> &args, const Node &node)
    {
        callee = resolved(std::move(callee));
        if (variable(callee))
        {
            const auto result = fresh();
            auto parameters = args;
            parameters.push_back(result);
            require(callee, {"Function", std::move(parameters)}, node);
            return result;
        }
        if (callee.name != "Function" || callee.subclass.size() != args.size() + 1)
            return dynamic;
        for (std::size_t i = 0; i < args.size(); ++i)
            require(args[i], callee.subclass[i], node.children[i + 1]);
        return resolved(std::move(callee.subclass.back()));
    }

    bool exact(const Type &type) const
    {
        return type.name != "Union" && !bases.contains(type.name) &&
               std::ranges::all_of(type.subclass, [&](const auto &item) { return exact(item); });
    }

    bool dominates(const Method &left, const Method &right) const
    {
        bool strict = false;
        for (std::size_t i = 0; i < left.parameters.size(); ++i)
        {
            if (!subtype(left.parameters[i], right.parameters[i])) return false;
            strict |= !subtype(right.parameters[i], left.parameters[i]);
        }
        return strict;
    }

    Type generic_call(std::string_view op, const std::vector<Type> &args, const Node &node)
    {
        const auto it = methods.find(op);
        if (it == methods.end()) return dynamic;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const auto &type = args[i];
            if (unknown(type) || !exact(type)) return dynamic;
            if (type.name == "List" && head(node.children[i + 1]) != "list")
                return dynamic;  // A list value can be empty at runtime.
        }
        std::vector<const Method *> matching;
        for (const auto &method : it->second)
        {
            if (method.parameters.size() != args.size()) continue;
            bool applicable = true;
            for (std::size_t i = 0; i < args.size(); ++i)
                applicable &= subtype(args[i], method.parameters[i]);
            if (applicable) matching.push_back(&method);
        }
        const Method *selected = nullptr;
        for (const auto *candidate : matching)
        {
            if (std::ranges::any_of(matching, [&](const auto *other) { return dominates(*other, *candidate); }))
                continue;
            if (selected) fail(node, "ambiguous methods for " + std::string(op));
            selected = candidate;
        }
        if (selected) return selected->result;
        if (generics.contains(op) && !legacy.contains(op))
            fail(node, "no applicable method for " + std::string(op));
        return dynamic;
    }

    Type field_type(std::string_view klass, std::string_view name,
                    std::set<std::string_view> &visited) const
    {
        if (!visited.insert(klass).second) return dynamic;
        if (auto members = fields.find(klass); members != fields.end())
            if (const auto field = members->second.find(name); field != members->second.end())
                return field->second;
        auto parents = bases.find(klass);
        if (parents == bases.end()) return dynamic;
        for (const auto &parent : parents->second)
        {
            auto type = field_type(parent, name, visited);
            if (type != dynamic) return type;
        }
        return dynamic;
    }

    Type field_type(std::string_view klass, std::string_view name) const
    {
        std::set<std::string_view> visited;
        return field_type(klass, name, visited);
    }

    void narrow(const Node &condition, Environment &yes, Environment &no)
    {
        auto name = symbol(condition);
        bool equality = false;
        if (head(condition) == "=" && condition.children.size() == 3)
        {
            const auto &p = condition.children;
            if (symbol(p[2]) == "nothing") name = symbol(p[1]);
            else if (symbol(p[1]) == "nothing") name = symbol(p[2]);
            equality = !name.empty();
        }
        auto truthy = yes.names.find(name);
        if (truthy == yes.names.end()) return;
        auto falsey = no.names.find(name);
        if (equality)
        {
            std::swap(truthy, falsey);
            falsey->second.type = none;
        }
        auto type = resolved(truthy->second.type);
        if (type.name != "Union") return;
        std::erase(type.subclass, none);
        if (type.subclass.size() == 1) type = Type(type.subclass.front());
        truthy->second.type = std::move(type);
    }

    Type expression(const Node &node, Environment &scope)
    {
        if (node.annotation) validate(*node.annotation, node);
        const auto inferred = infer(node, scope);
        if (node.annotation && node.type != Node::Type::TypeLiteral)
        {
            require(inferred, *node.annotation, node);
            return *node.annotation;
        }
        return resolved(inferred);
    }

    Type infer(const Node &node, Environment &scope)
    {
        switch (node.type)
        {
        case Node::Type::Number: return number;
        case Node::Type::String: return {"String", {}};
        case Node::Type::TypeLiteral: return {"Type", {}};
        case Node::Type::Symbol:
        {
            if (node.lexeme == "true" || node.lexeme == "false") return boolean;
            if (node.lexeme == "nothing") return none;
            const auto it = scope.names.find(node.lexeme);
            if (it != scope.names.end()) return it->second.type;
            auto function = functions.find(node.lexeme);
            if (function == functions.end()) return dynamic;
            infer_function(function->second);
            return procedure_type(function->second, !function->second.inferring);
        }
        case Node::Type::List: break;
        }
        const auto op = head(node);
        const auto &p = node.children;
        if (op == "quote" || op == "command" || op == "class" ||
            op == "require" || op == "include" || op == "import" || op == "use" || op == "export")
            return dynamic;
        if (op == "fun" && p.size() >= 3)
        {
            const auto it = functions.find(symbol(p[1]));
            if (it != functions.end()) infer_function(it->second);
            return none;
        }
        if (op == "lambda" && p.size() >= 2)
        {
            auto sig = signature(node, 1);
            sig.result = infer_body(sig, 1, scope);
            return procedure_type(sig, false);
        }
        if (op == "method" && p.size() >= 4)
        {
            const auto first = typed_method(p) ? 2u : 3u;
            auto sig = signature(node, first);
            if (first == 3 && !sig.parameters.empty() && !parameter_binding(p[3]).annotation)
                if (const auto klass = class_bindings.find(symbol(p[2])); klass != class_bindings.end())
                    sig.parameters.front() = {klass->second, {}};
            auto result = infer_body(sig, first, scope);
            if (scope.top_level) publish_method(node, std::move(result));
            return none;
        }
        if (op == "do")
        {
            Type result = none;
            for (std::size_t i = 1; i < p.size(); ++i)
            {
                result = expression(p[i], scope);
                if (result == bottom) break;
            }
            return result;
        }
        if (op == ":=" && p.size() == 3)
        {
            auto value = expression(p[2], scope);
            const auto &binding = p[1];
            const std::string name(symbol(binding));
            if (scope.top_level)
            {
                methods.erase(name);
                legacy.erase(name);
            }
            auto it = scope.names.find(name);
            auto annotation = binding.annotation;
            if (it != scope.names.end() && it->second.annotation)
            {
                if (annotation && *annotation != *it->second.annotation)
                    fail(binding, "cannot change the declared type of " + name);
                annotation = it->second.annotation;
            }
            if (annotation)
            {
                validate(*annotation, binding);
                require(value, *annotation, p[2]);
            }
            scope.names.insert_or_assign(name, Binding{annotation ? *annotation : std::move(value), annotation});
            return none;
        }
        if (op == "return" && p.size() == 2)
        {
            auto result = expression(p[1], scope);
            if (scope.returns) scope.returns->push_back(result);
            return bottom;
        }
        if (op == "when" || op == "while" || op == "if")
        {
            if (p.size() < 3) return dynamic;
            expression(p[1], scope);
            auto branch = scope;
            auto alternative = scope;
            branch.top_level = false;
            alternative.top_level = false;
            if (op != "while") narrow(p[1], branch, alternative);
            auto yes = expression(p[2], branch);
            // A literal true loop has no fall-through. Explicit returns
            // have already been collected while checking its body.
            if (op == "while" && symbol(p[1]) == "true" && !scope.names.contains("true"))
                return bottom;
            auto no = op == "if" && p.size() == 5 ? expression(p[4], alternative) : none;
            for (auto &[name, binding] : scope.names)
            {
                if (yes == bottom) binding.type = alternative.names.at(name).type;
                else if (no == bottom) binding.type = branch.names.at(name).type;
                else if (!binding.annotation)
                    binding.type = join(branch.names.at(name).type, alternative.names.at(name).type);
            }
            return op == "if" ? join(std::move(yes), std::move(no)) : none;
        }
        const auto fun = functions.find(op);
        if (fun != functions.end() && !scope.names.contains(op)) return call(fun->second, node, scope);
        if (commands.contains(op) && !scope.names.contains(op)) return dynamic;
        if (!p.empty() && !scope.names.contains(op))
        {
            const auto *definition = resolve_call(p.front());
            if (definition && head(*definition) == "fun")
                return imported_call(*definition, node, scope);
            if (definition && head(*definition) == "command" &&
                op != "echo" && op != "print" && op != "assert" && op != "and" &&
                op != "or" && op != "try" && op != "cond")
                return dynamic;
        }

        if (op == "struct" && p.size() == 3)
        {
            auto klass = class_bindings.find(symbol(p[1]));
            if (klass != class_bindings.end())
            {
                expression(p[1], scope);
                const auto &record = p[2];
                if (head(record) == "record" && record.children.size() == 2 &&
                    head(record.children[1]) == "list")
                {
                    const auto &entries = record.children[1].children;
                    for (std::size_t i = 1; i < entries.size(); ++i)
                    {
                        const auto &entry = entries[i];
                        if (head(entry) == "=" && entry.lexeme == "=" &&
                            entry.children.size() == 3)
                        {
                            const auto expected = field_type(klass->second, symbol(entry.children[1]));
                            require(expression(entry.children[2], scope), expected, entry.children[2]);
                        }
                        else expression(entry, scope);
                    }
                }
                else expression(record, scope);
                return {klass->second, {}};
            }
        }
        std::vector<Type> args;
        for (std::size_t i = 1; i < p.size(); ++i) args.push_back(expression(p[i], scope));
        if (op == "eval")
        {
            for (auto &[name, binding] : scope.names)
                if (!binding.annotation) binding.type = dynamic;
            return dynamic;
        }
        if (!p.empty() && (op.empty() || scope.names.contains(op)))
        {
            auto callee = expression(p.front(), scope);
            if (scope.top_level && callee.name == "Generic")
                return generic_call(op, args, node);
            return indirect_call(std::move(callee), args, node);
        }
        if (op == "list")
        {
            Type item = bottom;
            for (auto &type : args) item = join(std::move(item), std::move(type));
            return {"List", {std::move(item)}};
        }
        if (op == "." && args.size() == 2)
            return field_type(args[0].name, symbol(p[2]));
        if (op == "[]" && args.size() == 2 && args[0].name == "List")
        {
            require(args[1], number, p[2]);
            if (args[0].subclass.size() == 1 && args[0].subclass[0] != bottom)
                return args[0].subclass[0];
        }
        if (op == "+" && args.size() == 2)
        {
            if (args[0] == number && args[1] == number) return number;
            if (scope.additions && (variable(args[0]) || variable(args[1])))
            {
                auto result = fresh();
                scope.additions->push_back({args[0], args[1], result});
                return result;
            }
        }
        if (op == "-" || op == "*" || op == "/" || op == "<")
        {
            if (args.size() == 2)
            {
                require(args[0], number, p[1]);
                require(args[1], number, p[2]);
            }
            return op == "<" ? boolean : number;
        }
        if (op == "number" || op == "length") return op == "length" ? number : dynamic;
        if ((op == "=" && node.lexeme.empty()) || op == "not" ||
            op == "supports" || op == "starts-with") return boolean;
        if (op == "to-text" || op == "to-source" || op == "join-text" || op == "class-name")
            return {"String", {}};
        if (op == "append" && args.size() == 2)
        {
            auto item = args[1];
            if (args[0].name == "List" && args[0].subclass.size() == 1)
                item = join(args[0].subclass[0], item);
            else if (args[0] == dynamic || args[0].name == "Any")
                item = dynamic;
            else if (variable(args[0]))
            {
                auto element = fresh();
                require(args[0], {"List", {element}}, p[1]);
                item = join(element, item);
            }
            return {"List", {std::move(item)}};
        }
        if (op == "record") return {"Record", {}};
        if (op == "generic") return {"Generic", {}};
        if (op == "fail" || op == "raise" || op == "raise-value") return bottom;
        return scope.top_level ? generic_call(op, args, node) : dynamic;
    }
};
}

void check_types(const Node &program, const SourceText *source, ResolveTypeCall resolve)
{
    Checker(source, std::move(resolve)).run(program);
}
}
