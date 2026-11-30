#include "typecheck.hpp"
#include "ast.hpp"
#include "diagnostics.hpp"
#include "primitives.hpp"
#include "runtime.hpp"

#include <limits>
#include <map>
#include <ranges>
#include <set>

namespace maindo
{
namespace
{
const Type dynamic{"?", {}};
const Type number{"Number", {}};
const Type integer{"Int", {}};
const Type real{"Real", {}};
const Type none{"Nothing", {}};
const Type boolean{"Boolean", {}};
const Type bottom{"Never", {}};
const Type record{"Record", {}};

bool numeric(const Type &type)
{
    return is_subtype(type, number);
}

Type arithmetic_result(std::string_view op, const Type &left, const Type &right,
                       const Node *exponent = nullptr)
{
    if (op == "/" || op == "number-divide" || op == "real-power" ||
        left == real || right == real) return real;
    if (op == "**")
    {
        if (exponent && exponent->type == Node::Type::Number && right == integer)
        {
            const auto value = parse_numeric<std::int64_t>(exponent->lexeme);
            if (value && *value < 0) return real;
            if (value && left == integer) return integer;
        }
        return number;
    }
    return left == integer && right == integer ? integer : number;
}

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

// A call's head. A primitive reached as maindo.Core.name checks as itself.
std::string_view head(const Node &node)
{
    if (const auto name = core_member(node); !name.empty() && find_primitive(name)) return name;
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front()) : "";
}

// Class names are capitalized, so they read as type literals.
std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::Symbol) return node.lexeme;
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return {};
}

// A definition parameter is a name optionally followed by a type term, as
// in `self Vec3`. The visitor receives the binding node and, when present,
// the type term that annotates it.
template <typename Visit>
void for_parameters(const std::vector<Node> &parts, std::size_t first, Visit visit)
{
    for (std::size_t i = first; i + 1 < parts.size(); ++i)
    {
        const Node *tag = nullptr;
        const auto &parameter = parts[i];
        if (i + 2 < parts.size() && is_type_node(parts[i + 1]))
            tag = &parts[++i];
        visit(parameter, tag);
    }
}

// The type a parameter carries: from a following type term, or from the
// annotation attached to the binding (possibly inside a default pair).
std::optional<Type> parameter_type(const Node &node, const Node *tag)
{
    if (tag) return type_from_node(*tag);
    const auto &binding = parameter_binding(node);
    if (binding.annotation) return *binding.annotation;
    return std::nullopt;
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
    std::vector<std::shared_ptr<const Type>> annotations;
    std::vector<const Node *> bindings;
    Type result = dynamic;
    std::vector<NumericAddition> additions;
    bool inferring = false;
    bool ready = false;
    bool rest = false;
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
    Checker(const SourceText *source, ResolveTypeCall resolve, RecordExpressionType record)
        : source(source), resolve_call(std::move(resolve)), record_type(std::move(record)) {}

    void run(const Node &program)
    {
        const bool sequence = head(program) == "do";
        if (sequence)
        {
            for (const auto &form : program.children) collect_type(form);
            for (const auto &form : program.children) check_type_cycles(form);
            for (const auto &form : program.children) collect(form);
            for (const auto &form : program.children) scan_methods(form, true);
            // Global bindings and function bodies see every top-level method;
            // an unannotated result stays unknown until the method is checked.
            for (const auto &form : program.children)
                if (const auto method = method_form(form))
                {
                    const auto &body = method->lambda->children.back();
                    publish_method(*method, body.annotation ? *body.annotation : dynamic);
                }
            for (const auto &form : program.children)
                if (head(form) == "$bind") expression(form, global);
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
    RecordExpressionType record_type;
    Environment global;
    std::size_t next_variable = 0;
    std::map<std::string, Type> substitutions;
    std::map<std::string, Signature, std::less<>> functions;
    std::map<std::string, std::vector<Method>, std::less<>> methods;
    std::set<std::string, std::less<>> legacy;
    // Operations that get methods in this file, and those whose methods are
    // registered off the top level, which exist only once that code runs.
    std::set<std::string, std::less<>> method_operations;
    std::set<std::string, std::less<>> runtime_methods;
    std::map<std::string, std::string, std::less<>> aliases;
    mutable std::map<std::string, std::optional<Type>, std::less<>> imported_contracts;
    std::set<std::string, std::less<>> commands;
    std::map<std::string, std::size_t, std::less<>> generics;
    std::map<std::string, Type, std::less<>> contracts;
    std::map<std::string, Type, std::less<>> named_types;
    std::map<std::string, std::vector<std::string>, std::less<>> requirements;
    mutable std::vector<std::pair<Type, Type>> active_classes;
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

    const Type *type_definition(std::string_view name) const
    {
        if (const auto found = named_types.find(name); found != named_types.end()) return &found->second;
        const auto *binding = resolve_call(Node{Node::Type::Symbol, "$type-" + std::string(name), {}});
        const auto *form = binding ? type_declaration(*binding) : nullptr;
        return form ? form->children[2].annotation.get() : nullptr;
    }

    static const Node *type_declaration(const Node &binding)
    {
        if (head(binding) != "$bind" || binding.children.size() != 3) return nullptr;
        const auto &form = binding.children[2];
        if (head(form) != "declare-type" || form.children.size() != 3 ||
            !is_type_node(form.children[1]) || !is_type_node(form.children[2])) return nullptr;
        return &form;
    }

    bool symbol_type(const Type &type) const
    {
        if (!type.subclass.empty()) return false;
        const auto *definition = type_definition(type.name);
        if (!definition) return is_symbol_type(type);
        return *definition == Type{"Symbol", {}} || symbol_type(*definition);
    }

    void collect_type(const Node &binding)
    {
        const auto *form = type_declaration(binding);
        if (!form) return;
        const auto &parts = form->children;
        const auto &name = *parts[1].annotation;
        const auto &definition = *parts[2].annotation;
        static constexpr std::string_view reserved[]{
            "Any", "Never", "Self", "Nothing", "Boolean", "Int", "Real", "Number", "Char", "String",
            "Symbol", "Syntax", "List", "Record", "Tuple", "Ref", "SharedRef", "UniqueRef", "WeakRef",
            "Callable", "Function", "Type", "Union", "Intersection", "Environment", "Class", "Generic"
        };
        if (std::ranges::find(reserved, name.name) != std::end(reserved))
            fail(binding, "reserved type name " + name.name);
        validate(definition, binding);
        if (!named_types.try_emplace(name.name, definition).second)
            fail(binding, "duplicate type declaration: " + name.name);
    }

    void check_type_cycles(const Node &binding) const
    {
        const auto *form = type_declaration(binding);
        if (!form) return;
        std::set<std::string_view> active, checked;
        const auto visit = [&](const auto &visit, const Type &type) -> void {
            if (const auto *definition = type_definition(type.name); definition && !checked.contains(type.name))
            {
                if (!active.insert(type.name).second) fail(binding, "cyclic type declaration: " + type.name);
                visit(visit, *definition);
                active.erase(type.name);
                checked.insert(type.name);
            }
            for (const auto &member : type.subclass) visit(visit, member);
        };
        visit(visit, *form->children[1].annotation);
    }

    bool subtype(const Type &actual, const Type &expected) const
    {
        if (actual == bottom || is_subtype(actual, expected)) return true;
        if (actual.name == "Type" && expected.name == "Type")
            return expected.subclass.empty();
        if (actual.subclass.empty())
            if (const auto *definition = type_definition(actual.name))
                if (subtype(*definition, expected)) return true;
        if (expected.subclass.empty())
            if (const auto *definition = type_definition(expected.name); definition && !symbol_type(expected))
                return subtype(actual, *definition);
        if (actual.name == "Union")
            return std::ranges::all_of(actual.subclass, [&](const auto &member) {
                return subtype(member, expected);
            });
        if (expected.name == "Intersection")
            return std::ranges::all_of(expected.subclass, [&](const auto &member) {
                return subtype(actual, member);
            });
        if (expected.name == "Union")
            return std::ranges::any_of(expected.subclass, [&](const auto &member) {
                return subtype(actual, member);
            });
        if (actual.name == "Intersection")
            return std::ranges::any_of(actual.subclass, [&](const auto &member) {
                return subtype(member, expected);
            });
        if (actual.name == expected.name && !actual.subclass.empty() &&
            actual.subclass.size() == expected.subclass.size())
        {
            if (is_reference_type(actual.name)) return false;
            for (std::size_t i = 0; i < actual.subclass.size(); ++i)
            {
                if (actual.name == "Function" && i + 1 < actual.subclass.size())
                {
                    if (!subtype(expected.subclass[i], actual.subclass[i])) return false;
                }
                else if (!subtype(actual.subclass[i], expected.subclass[i])) return false;
            }
            return true;
        }
        // A struct with fields is also a record of them.
        if (expected == record && actual.subclass.empty() && has_fields(actual.name)) return true;
        if (const auto found = requirements.find(expected.name); found != requirements.end())
        {
            using Query = std::pair<Type, Type>;
            const Query query{actual, expected};
            if (std::ranges::find(active_classes, query) != active_classes.end()) return false;
            active_classes.push_back(query);
            struct Pop { std::vector<Query> &active; ~Pop() { active.pop_back(); } } pop{active_classes};
            // A record's fields are not known statically; the runtime checks them.
            const bool fields_unknown = actual == record;
            if (const auto target = fields.find(expected.name); target != fields.end() && !fields_unknown)
                for (const auto &[name, type] : target->second)
                {
                    const auto member = field_type(actual.name, name);
                    if (member == dynamic || !subtype(member, type)) return false;
                }
            return std::ranges::all_of(found->second, [&](const auto &name) {
                const auto operation = canonical(name);
                if (runtime_methods.contains(operation)) return true;
                const auto overloads = methods.find(operation);
                if (overloads == methods.end()) return false;
                const auto *signature = contract(operation);
                return std::ranges::any_of(overloads->second, [&](const auto &method) {
                    for (std::size_t i = 0; i < method.parameters.size(); ++i)
                    {
                        const auto *parameter = signature ? &signature->subclass[i] : nullptr;
                        const auto &specializer = method.parameters[i];
                        if (parameter && parameter->name == "Type" && self_parameter(*parameter) &&
                            symbol_type(actual) && specializer.name == "Type" && specializer.subclass.size() == 1)
                        {
                            if (!subtype(actual, specializer.subclass.front())) return false;
                        }
                        else
                        {
                            const auto domain = !parameter || parameter->name == "Any"
                                ? actual : replace_self(*parameter, actual);
                            // A record may match a field class structurally.
                            if (!subtype(domain, specializer) &&
                                !(fields_unknown && domain == record && has_fields(specializer.name)))
                                return false;
                        }
                    }
                    return true;
                });
            });
        }
        std::set<std::string_view> seen;
        return actual.subclass.empty() && expected.subclass.empty() &&
               nominal(actual.name, expected.name, seen);
    }

    bool has_fields(std::string_view klass) const
    {
        if (const auto members = fields.find(klass); members != fields.end() && !members->second.empty())
            return true;
        const auto parents = bases.find(klass);
        return parents != bases.end() &&
               std::ranges::any_of(parents->second, [&](const auto &base) { return has_fields(base); });
    }

    bool external_class(const Type &type) const
    {
        if (requirements.contains(type.name)) return false;
        const auto *definition = resolve_call(
            Node{Node::Type::Symbol, "$class-" + type.name, {}});
        return definition && head(*definition) == "$bind" && definition->children.size() == 3 &&
               head(definition->children[2]) == "declare-class";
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
        if (expected.name == "Intersection")
        {
            for (const auto &item : expected.subclass) require(given, item, where);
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
        if (given.name == expected.name && is_reference_type(given.name) &&
            given.subclass.size() == 1 && expected.subclass.size() == 1 &&
            (unknown(given.subclass.front()) || unknown(expected.subclass.front())))
            return;
        if (given.name == "List" && expected.name == "List")
        {
            if (given.subclass.size() == 1 && expected.subclass.size() == 1)
                require(given.subclass.front(), expected.subclass.front(), where);
            return;
        }
        if (external_class(expected) || (given.name == "Record" && expected.name == "Record")) return;
        if (!subtype(given, expected))
            fail(where, "expected " + type_text(expected) + ", got " + type_text(given));
    }

    Type join(Type left, Type right)
    {
        left = resolved(std::move(left));
        right = resolved(std::move(right));
        if (subtype(left, right)) return right;
        if (subtype(right, left)) return left;
        if (numeric(left) && numeric(right)) return number;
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

    void validate(const Type &type, const Node &where, bool allow_self = false) const
    {
        const auto count = type.subclass.size();
        const bool valid = is_reference_type(type.name) ? count <= 1 :
            type.name == "List" ? count <= 1 :
            type.name == "Record" ? count == 0 || count == 2 :
            type.name == "Function" ? count >= 1 :
            type.name == "Union" ? count >= 1 :
            type.name == "Intersection" ? count >= 2 :
            type.name == "Type" ? count <= 1 : count == 0;
        if (!valid) fail(where, "invalid type application " + type_text(type));
        if ((!allow_self && type.name == "Self") || type.name.starts_with('$') || type.name == "?")
            fail(where, "reserved type name " + type.name);
        for (const auto &parameter : type.subclass) validate(parameter, where, allow_self);
    }

    Signature signature(const Node &definition, std::size_t first)
    {
        Signature result;
        result.definition = &definition;
        for_parameters(definition.children, first, [&](const Node &parameter, const Node *tag)
        {
            const auto &binding = parameter_binding(parameter);
            auto annotation = parameter_type(parameter, tag);
            if (annotation) validate(*annotation, binding);
            auto label = symbol(binding);
            // A last parameter written name... receives the remaining arguments as a list.
            if (label.size() > 3 && label.ends_with("..."))
            {
                label.remove_suffix(3);
                result.rest = true;
                annotation = Type{"List", {}};
            }
            result.labels.emplace_back(label);
            result.parameters.push_back(annotation ? *annotation : fresh());
            result.annotations.push_back(annotation ? std::make_shared<const Type>(*annotation)
                                                    : binding.annotation);
            result.bindings.push_back(&parameter);
        });
        return result;
    }

    static bool typed_method(const std::vector<Node> &parts, std::size_t first)
    {
        bool typed = false;
        for_parameters(parts, first, [&](const Node &parameter, const Node *tag)
        {
            typed |= bool(tag) || bool(parameter_binding(parameter).annotation);
        });
        return typed;
    }

    // The method command expands to (register-typed-method operation types
    // (lambda parameters... body)), or for an untyped method on a class to
    // (register-method class operation (lambda receiver parameters... body)).
    struct MethodForm
    {
        const Node *operation;
        const Node *lambda;
        const Node *klass = nullptr;
    };

    static std::optional<MethodForm> method_form(const Node &node)
    {
        const auto &p = node.children;
        if (p.size() != 4 || head(p[3]) != "lambda" || p[3].children.size() < 2) return {};
        if (head(node) == "register-typed-method") return MethodForm{&p[1], &p[3]};
        if (head(node) == "register-method") return MethodForm{&p[2], &p[3], &p[1]};
        return {};
    }

    // An untyped field holds any value, as it does at runtime.
    void add_field(std::map<std::string, Type, std::less<>> &members, std::string_view name,
                   std::optional<Type> type, const Node &where) const
    {
        if (type) validate(*type, where);
        members.emplace(name, type ? std::move(*type) : Type{"Any", {}});
    }

    // The contract of ($bind name (declare-generic name (list parameters...) result)).
    static std::optional<Type> generic_contract(const Node &binding)
    {
        if (head(binding) != "$bind" || binding.children.size() != 3) return {};
        const auto &form = binding.children[2];
        const auto &parts = form.children;
        if (head(form) != "declare-generic" || parts.size() != 4 || head(parts[2]) != "list" ||
            !is_type_node(parts[3]) || !std::ranges::all_of(parts[2].children | std::views::drop(1), is_type_node))
            return {};
        Type contract{"Function", {}};
        for (std::size_t i = 1; i < parts[2].children.size(); ++i)
            contract.subclass.push_back(*type_from_node(parts[2].children[i]));
        contract.subclass.push_back(*type_from_node(parts[3]));
        return contract;
    }

    // The generic an operation name denotes, following name := generic aliases.
    std::string_view canonical(std::string_view op) const
    {
        const auto alias = aliases.find(op);
        return alias == aliases.end() ? op : std::string_view(alias->second);
    }

    // The contract of a generic declared in this file or resolved from another module.
    const Type *contract(std::string_view op) const
    {
        op = canonical(op);
        if (const auto found = contracts.find(op); found != contracts.end()) return &found->second;
        if (op.empty() || generics.contains(op)) return nullptr;
        auto [imported, added] = imported_contracts.try_emplace(std::string(op));
        if (added)
            if (const auto *binding = resolve_call(Node{Node::Type::Symbol, std::string(op), {}}))
                imported->second = generic_contract(*binding);
        return imported->second ? &*imported->second : nullptr;
    }

    void collect(const Node &form)
    {
        const auto &p = form.children;
        if (head(form) == "fun" && p.size() >= 3)
        {
            functions.try_emplace(std::string(symbol(p[1])), signature(form, 2));
        }
        else if (is_command_declaration(head(form)) && p.size() >= 3)
            commands.emplace(symbol(p[1]));
        else if (head(form) == "$bind" && p.size() == 3)
        {
            // name := generic shares the generic, its contract, and its methods.
            if (const auto target = canonical(symbol(p[2])); !target.empty() && symbol(p[1]) != target &&
                (generics.contains(target) || contract(target)))
                aliases.try_emplace(std::string(symbol(p[1])), target);
            if (auto declared = generic_contract(form))
            {
                auto &contract = contracts[std::string(symbol(p[1]))];
                contract = std::move(*declared);
                validate(contract, form, true);
                if (contains(contract, "Self") &&
                    std::ranges::none_of(contract.subclass | std::views::take(contract.subclass.size() - 1),
                                         [](const auto &parameter) { return self_parameter(parameter) != nullptr; }))
                    fail(form, "Self requires a Self or (type Self) parameter");
                generics.insert_or_assign(std::string(symbol(p[1])), contract.subclass.size() - 1);
            }
            if (head(p[2]) == "declare-class" && p[2].children.size() == 4 &&
                head(p[2].children[2]) == "list" && head(p[2].children[3]) == "list")
            {
                const auto &parts = p[2].children;
                const std::string name(term_name(parts[1]));
                class_bindings.emplace(symbol(p[1]), name);
                auto &operations = requirements[name];
                auto &members = fields[name];
                operations.clear();
                members.clear();
                for (std::size_t i = 1; i < parts[2].children.size(); ++i)
                    operations.emplace_back(symbol(parts[2].children[i]));
                for (std::size_t i = 1; i < parts[3].children.size(); ++i)
                    if (const auto &field = parts[3].children[i].children; field.size() == 3)
                        add_field(members, field[1].lexeme, type_from_node(field[2]), field[2]);
            }
            if (head(p[2]) == "make-generic" && p[2].children.size() == 3)
            {
                const auto &arity = p[2].children[2];
                if (arity.type == Node::Type::Number)
                    if (const auto count = parse_numeric<std::size_t>(arity.lexeme);
                        count && *count > 0 && *count <= std::numeric_limits<int>::max())
                        generics.emplace(symbol(p[1]), *count);
            }
            // class Name bases { fields } expands to
            // (make-field-class "Name" bases [(field-specification 'field) ...]).
            if (head(p[2]) == "make-field-class" && p[2].children.size() == 4 &&
                p[2].children[1].type == Node::Type::String)
            {
                const auto &parts = p[2].children;
                const std::string name(parts[1].lexeme);
                class_bindings.emplace(symbol(p[1]), name);
                auto &parents = bases[name];
                auto &members = fields[name];
                if (head(parts[3]) == "list")
                    for (std::size_t i = 1; i < parts[3].children.size(); ++i)
                    {
                        const auto &specification = parts[3].children[i];
                        if (head(specification) != "field-specification" || specification.children.size() != 2 ||
                            head(specification.children[1]) != "quote" || specification.children[1].children.size() != 2)
                            continue;
                        // A field is a bare symbol or a name followed by a type term.
                        const auto &field = specification.children[1].children[1];
                        const bool tagged = field.type == Node::Type::List && field.lexeme.empty() &&
                                            field.children.size() == 2 &&
                                            field.children[0].type == Node::Type::Symbol &&
                                            is_type_node(field.children[1]);
                        const auto &binding = parameter_binding(tagged ? field.children[0] : field);
                        add_field(members, symbol(binding), tagged ? type_from_node(field.children[1])
                                                                   : parameter_type(field, nullptr), binding);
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

    std::string_view method_operation(const Node &operation) const
    {
        if (const auto name = symbol(operation); !name.empty()) return name;
        if (head(operation) != "." || operation.children.size() != 3) return {};
        const auto &name = operation.children.back();
        const auto *definition = resolve_call(operation);
        return definition && definition == resolve_call(name) ? symbol(name) : std::string_view{};
    }

    void scan_methods(const Node &node, bool top_level)
    {
        if (const auto method = method_form(node))
        {
            const std::string op(canonical(method_operation(*method->operation)));
            method_operations.insert(op);
            if (!top_level) runtime_methods.insert(op);
        }
        for (const auto &child : node.children) scan_methods(child, false);
    }

    void publish_method(const MethodForm &form, Type result)
    {
        const auto &parts = form.lambda->children;
        const auto op = canonical(method_operation(*form.operation));
        if (op.empty()) return;
        if (form.klass && parts.size() > 2 && !typed_method(parts, 1))
        {
            legacy.emplace(op);
            return;
        }
        Method method;
        for_parameters(parts, 1, [&](const Node &parameter, const Node *tag)
        {
            auto annotation = parameter_type(parameter, tag);
            method.parameters.push_back(annotation ? *annotation : Type{"Any", {}});
        });
        const auto *signature = contract(op);
        const auto generic = generics.find(op);
        if ((generic != generics.end() && method.parameters.size() != generic->second) ||
            (signature && method.parameters.size() + 1 != signature->subclass.size()))
            fail(*form.operation, "wrong method arity for " + std::string(op));
        if (signature)
        {
            const auto &contract = signature->subclass;
            require(result, replace_self(contract.back(), self_binding(contract, method.parameters)), *form.operation);
        }
        method.result = unknown(result) ? dynamic : std::move(result);
        auto &overloads = methods[std::string(op)];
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
            const auto &parameter = *sig.bindings[i];
            const auto &binding = parameter_binding(parameter);
            if (&parameter != &binding)
            {
                auto value = expression(parameter.children[2], scope);
                if (binding.annotation) require(value, *binding.annotation, parameter);
            }
            scope.names.insert_or_assign(sig.labels[i], Binding{sig.parameters[i], sig.annotations[i]});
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
            if (!binding.annotation && binding.type.name != "Generic") binding.type = dynamic;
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
            if (index >= sig.parameters.size() || (sig.rest && index + 1 >= sig.parameters.size())) continue;
            auto expected = sig.inferring ? sig.parameters[index] : instantiate(sig.parameters[index], replacements);
            require(value, expected, p[i]);
        }
        if (sig.inferring) return sig.result;
        for (const auto &addition : sig.additions)
        {
            auto left = resolved(instantiate(addition.left, replacements));
            auto right = resolved(instantiate(addition.right, replacements));
            auto result = instantiate(addition.result, replacements);
            if (numeric(left) && numeric(right)) require(arithmetic_result("+", left, right), result, node);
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
        if (type.name == "Type" && type.subclass.size() == 1) return true;
        return !type_definition(type.name) && type != number && type.name != "Union" && type.name != "Intersection" &&
               !bases.contains(type.name) && !requirements.contains(type.name) && !external_class(type) &&
               std::ranges::all_of(type.subclass, [&](const auto &item) { return exact(item); });
    }

    // The type a call binds to Self: the argument in the first Self or
    // (type Self) parameter of the contract.
    static Type self_binding(const std::vector<Type> &contract, const std::vector<Type> &args)
    {
        for (std::size_t i = 0; i < args.size() && i + 1 < contract.size(); ++i)
            if (self_parameter(contract[i]))
            {
                if (contract[i].name == "Self") return args[i];
                if (args[i].name == "Type" && args[i].subclass.size() == 1) return args[i].subclass.front();
                break;
            }
        return dynamic;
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
        op = canonical(op);
        Type fallback = dynamic;
        if (const auto *signature = contract(op))
        {
            const auto &contract = signature->subclass;
            if (args.size() + 1 != contract.size())
                fail(node, "wrong argument count for " + std::string(op));
            const auto self = self_binding(contract, args);
            for (std::size_t i = 0; i < args.size(); ++i)
                if (!(contract[i].name == "Type" && self == dynamic && args[i] == Type{"Type", {}}))
                    require(args[i], replace_self(contract[i], self), node.children[i + 1]);
            fallback = replace_self(contract.back(), self);
        }
        const auto it = methods.find(op);
        if (it == methods.end()) return fallback;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const auto &type = args[i];
            if (unknown(type) || !exact(type)) return fallback;
            if (type.name == "List" && head(node.children[i + 1]) != "list")
                return dynamic;  // A list value can be empty at runtime.
        }
        const auto external_specializer = [&](const auto &recurse, const Type &type) -> bool {
            return external_class(type) || std::ranges::any_of(type.subclass, [&](const auto &member) {
                return recurse(recurse, member);
            });
        };
        if (std::ranges::any_of(it->second, [&](const auto &method) {
            return std::ranges::any_of(method.parameters, [&](const auto &parameter) {
                return external_specializer(external_specializer, parameter);
            });
        })) return fallback;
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
        // The runtime checks the result against the contract, so a Self-bound
        // contract result can be more precise than the method's own.
        if (selected)
            return unknown(selected->result) || subtype(fallback, selected->result) ? fallback : selected->result;
        if (generics.contains(op) && !legacy.contains(op) && !runtime_methods.contains(op))
            fail(node, "no applicable method for " + std::string(op));
        return fallback;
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
        if (head(condition) == "==" && condition.children.size() == 3)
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
        if (node.annotation) validate(*node.annotation, node, node.type == Node::Type::TypeLiteral);
        const auto inferred = infer(node, scope);
        if (node.annotation && node.type != Node::Type::TypeLiteral)
        {
            require(inferred, *node.annotation, node);
            if (record_type) record_type(node, *node.annotation);
            return *node.annotation;
        }
        auto result = resolved(inferred);
        if (record_type) record_type(node, result);
        return result;
    }

    Type infer(const Node &node, Environment &scope)
    {
        switch (node.type)
        {
        case Node::Type::Number: return integer_spelling(node.lexeme) ? integer : real;
        case Node::Type::Char: return {"Char", {}};
        case Node::Type::String: return {"String", {}};
        case Node::Type::TypeLiteral:
            validate(*node.annotation, node, true);
            if (symbol_type(*node.annotation)) return *node.annotation;
            return {"Type", {*node.annotation}};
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
        auto op = head(node);
        const auto &p = node.children;
        if (op.empty() && !p.empty() && p.front().type == Node::Type::TypeLiteral &&
            p.front().annotation && p.front().annotation->subclass.empty())
            op = p.front().annotation->name;
        if (op == "declare-type") return none;
        if (op == "quote" || is_command_declaration(op) || op == "class" ||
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
        if (const auto method = method_form(node))
        {
            const auto &lambda = method->lambda->children;
            auto sig = signature(*method->lambda, 1);
            if (method->klass && !sig.parameters.empty() && !parameter_binding(lambda[1]).annotation)
                if (const auto klass = class_bindings.find(symbol(*method->klass)); klass != class_bindings.end())
                    sig.parameters.front() = {klass->second, {}};
            auto result = infer_body(sig, 1, scope);
            if (scope.top_level) publish_method(*method, std::move(result));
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
        if (op == "$local" && p.size() == 3)
        {
            scope.names.insert_or_assign(std::string(symbol(p[1])), Binding{expression(p[2], scope), nullptr});
            return none;
        }
        if (op == "$set-field" && p.size() == 3)
        {
            auto value = expression(p[2], scope);
            const auto &binding = p[1];
            require(value, infer(binding, scope), p[2]);
            if (binding.annotation)
            {
                validate(*binding.annotation, binding);
                require(value, *binding.annotation, p[2]);
            }
            return none;
        }
        if (op == "$bind" && p.size() == 3)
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
        if ((op == "$while" || op == "$if") && p.size() < 3) return dynamic;
        if (op == "$while")
        {
            // Each iteration starts with the types the previous one left, so
            // check the body until they stop changing. A type that keeps
            // changing becomes unknown.
            constexpr int widen_after = 8;
            for (int round = 0; round <= widen_after; ++round)
            {
                expression(p[1], scope);
                auto body = scope;
                body.top_level = false;
                if (expression(p[2], body) == bottom) break;
                bool changed = false;
                for (auto &[name, binding] : scope.names)
                {
                    if (binding.annotation) continue;
                    auto joined = join(binding.type, body.names.at(name).type);
                    if (joined == resolved(binding.type)) continue;
                    binding.type = round < widen_after ? std::move(joined) : dynamic;
                    changed = true;
                }
                if (!changed) break;
            }
            // A literal true loop has no fall-through. Explicit returns
            // have already been collected while checking its body.
            return symbol(p[1]) == "true" && !scope.names.contains("true") ? bottom : none;
        }
        if (op == "$if")
        {
            expression(p[1], scope);
            auto branch = scope;
            auto alternative = scope;
            branch.top_level = false;
            alternative.top_level = false;
            narrow(p[1], branch, alternative);
            auto yes = expression(p[2], branch);
            auto no = p.size() == 4 ? expression(p[3], alternative) : none;
            for (auto &[name, binding] : scope.names)
            {
                if (yes == bottom) binding.type = alternative.names.at(name).type;
                else if (no == bottom) binding.type = branch.names.at(name).type;
                else if (!binding.annotation)
                    binding.type = join(branch.names.at(name).type, alternative.names.at(name).type);
            }
            return p.size() == 4 ? join(std::move(yes), std::move(no)) : none;
        }
        const auto fun = functions.find(op);
        if (fun != functions.end() && !scope.names.contains(op)) return call(fun->second, node, scope);
        // Expansion has replaced every command call; these are ordinary calls.
        if (!p.empty() && !scope.names.contains(op))
            if (const auto *definition = resolve_call(p.front()); definition && head(*definition) == "fun")
                return imported_call(*definition, node, scope);

        if (op == "make-struct" && p.size() == 3)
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
        if (!scope.names.contains(op) && contracts.contains(canonical(op)))
            return generic_call(op, args, node);
        if (!p.empty() && (op.empty() || scope.names.contains(op)))
        {
            auto callee = expression(p.front(), scope);
            if (callee.name == "Generic" && (scope.top_level || contracts.contains(canonical(op))))
                return generic_call(op, args, node);
            return indirect_call(std::move(callee), args, node);
        }
        if ((op == "ref" || op == "&") && args.size() == 1)
        {
            const auto binding = scope.names.find(symbol(p[1]));
            return {"Ref", {binding != scope.names.end() && binding->second.annotation
                ? *binding->second.annotation : dynamic}};
        }
        if (op == "lock" && args.size() == 1 && args[0].name == "WeakRef" &&
            args[0].subclass.size() == 1)
            return {"Union", {{"SharedRef", args[0].subclass}, none}};
        if ((op == "@" || op == "read-ref" || op == "@=" || op == "write-ref") &&
            !args.empty() && is_reference_type(args[0].name) && args[0].name != "WeakRef" &&
            args[0].subclass.size() == 1)
        {
            const auto &element = args[0].subclass.front();
            if (args.size() == 1) return element;
            require(args[1], element, p[2]);
            return none;
        }
        if (op == "list")
        {
            Type item = bottom;
            for (auto &type : args) item = join(std::move(item), std::move(type));
            return {"List", {std::move(item)}};
        }
        if (op == "." && args.size() == 2)
        {
            auto receiver = resolved(args[0]);
            if (receiver.name == "Ref" && receiver.subclass.size() == 1)
                receiver = Type(receiver.subclass.front());
            if (receiver.name == "Record" && receiver.subclass.size() == 2)
                return receiver.subclass[1];
            return field_type(receiver.name, symbol(p[2]));
        }
        if (op == "[]" && args.size() == 2 && resolved(args[0]).name == "String")
        {
            require(args[1], number, p[2]);
            return {"Char", {}};
        }
        if (op == "[]" && args.size() == 2 && args[0].name == "List")
        {
            require(args[1], number, p[2]);
            if (args[0].subclass.size() == 1 && args[0].subclass[0] != bottom)
                return args[0].subclass[0];
        }
        if (op == "+" && args.size() == 2)
        {
            if (scope.additions && (variable(args[0]) || variable(args[1])))
            {
                auto result = fresh();
                scope.additions->push_back({args[0], args[1], result});
                return result;
            }
        }
        const bool arithmetic = op == "+" || op == "-" || op == "*" || op == "/" ||
                                op == "%" || op == "//" || op == "**";
        if (arithmetic && args.size() == 2)
        {
            const bool known_numeric = numeric(args[0]) && numeric(args[1]);
            if (known_numeric && !method_operations.contains(op))
                return arithmetic_result(op, args[0], args[1], &p[2]);
            const auto numeric_operand = [&](const Type &type) { return numeric(type) || variable(type); };
            if (op == "+" || op == "%" || op == "//" || op == "**" || method_operations.contains(op) ||
                !numeric_operand(args[0]) || !numeric_operand(args[1]))
            {
                auto result = generic_call(op, args, node);
                return unknown(result) && known_numeric ? arithmetic_result(op, args[0], args[1], &p[2]) : result;
            }
        }
        const bool numeric_comparison = op == "<" || op == "number-less-or-equal";
        if (numeric_comparison || op == "-" || op == "*" || op == "/" ||
            op == "number-add" || op == "number-subtract" ||
            op == "number-multiply" || op == "number-divide" ||
            op == "number-remainder" || op == "number-floor-divide" ||
            op == "real-power")
        {
            if (args.size() != 2) return numeric_comparison ? boolean : number;
            require(args[0], number, p[1]);
            require(args[1], number, p[2]);
            return numeric_comparison ? boolean
                : arithmetic_result(op, resolved(args[0]), resolved(args[1]), &p[2]);
        }
        if (op == "length" || op == "codepoint") return integer;
        if (op == "char") return {"Char", {}};
        if (op == "number") return dynamic;
        if (op == "==" || op == "supports" || op == "starts-with") return boolean;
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
        if (op == "make-generic" || op == "declare-generic") return {"Generic", {}};
        if (op == "is") return boolean;
        if (op == "fail" || op == "raise-value") return bottom;
        return scope.top_level || methods.contains(canonical(op)) || contract(op) ? generic_call(op, args, node) : dynamic;
    }
};
}

void check_types(const Node &program, const SourceText *source, ResolveTypeCall resolve,
                 RecordExpressionType record)
{
    Checker(source, std::move(resolve), std::move(record)).run(program);
}
}
