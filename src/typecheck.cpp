#include "typecheck.hpp"
#include "ast.hpp"
#include "diagnostics.hpp"
#include "primitives.hpp"
#include "runtime.hpp"

#include <limits>
#include <map>
#include <ranges>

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
const Type any{"Any", {}};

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

// The checker's static view of a generic: its declaration and the methods
// this program registers at top level.
struct StaticGeneric
{
    GenericRef generic;
    bool local = false;     // declared by this program
    bool unseen = false;    // registered methods the checker cannot see
    bool extended = false;  // this program adds methods to it
};

// The checker answers type judgments from the definitions its program
// resolves names to, with the rules the runtime uses.
class Checker : TypeScope
{
public:
    Checker(const SourceText *source, ResolveTypeCall resolve, RecordExpressionType record)
        : source(source), resolve_call(std::move(resolve)), record_type(std::move(record))
    {
        open_records = true;
    }

    void run(const Node &program)
    {
        const bool sequence = head(program) == "do";
        if (sequence)
        {
            for (const auto &form : program.children) collect_binding(form);
            for (const auto &form : program.children) collect(form);
            for (const auto &form : program.children) scan_methods(form, true);
            for (auto &[binding, generic] : generics) reset(generic);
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
            for (auto &[binding, generic] : generics) reset(generic);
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
    // The program's top-level bindings by name, and its field classes by type name.
    std::map<std::string, const Node *, std::less<>> locals;
    std::map<std::string, const Node *, std::less<>> field_classes;
    mutable std::map<std::string, const Node *, std::less<>> definitions;
    // Generics and classes by the binding that declares them.
    mutable std::map<const Node *, StaticGeneric> generics;
    mutable std::map<const Node *, ClassRef> classes;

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

    // The binding a name or module member resolves to: one of this program's
    // own top-level bindings, or whatever the program links the name to.
    const Node *definition(const Node &callee) const
    {
        if (callee.type == Node::Type::Symbol)
            if (const auto found = locals.find(callee.lexeme); found != locals.end()) return found->second;
        return resolve_call(callee);
    }

    const Node *definition(const std::string &name) const
    {
        const auto [found, added] = definitions.try_emplace(name);
        if (added) found->second = definition(Node{Node::Type::Symbol, name, {}});
        return found->second;
    }

    bool local(const Node &binding) const
    {
        if (binding.children.size() < 2) return false;
        const auto found = locals.find(symbol(binding.children[1]));
        return found != locals.end() && found->second == &binding;
    }

    static const Node *type_declaration(const Node &binding)
    {
        if (head(binding) != "$bind" || binding.children.size() != 3) return nullptr;
        const auto &form = binding.children[2];
        if (head(form) != "declare-type" || form.children.size() != 3 ||
            !is_type_node(form.children[1]) || !is_type_node(form.children[2])) return nullptr;
        return &form;
    }

    const Type *named_type(std::string_view name) const override
    {
        const auto *binding = definition("$type-" + std::string(name));
        const auto *form = binding ? type_declaration(*binding) : nullptr;
        return form ? form->children[2].annotation.get() : nullptr;
    }

    ClassRef declared_class(std::string_view name) const override
    {
        const auto *binding = definition("$class-" + std::string(name));
        return binding && local(*binding) && head(binding->children[2]) == "declare-class"
            ? static_class(*binding) : nullptr;
    }

    ClassRef nominal_class(std::string_view name) const override
    {
        const auto found = field_classes.find(name);
        return found == field_classes.end() ? builtin_class(name) : static_class(*found->second);
    }

    // The class a callee names, when this program declares it.
    ClassRef class_at(const Node &callee) const
    {
        const auto *binding = definition(callee);
        return binding && local(*binding) ? static_class(*binding) : nullptr;
    }

    // The class ($bind name (declare-class Name (list requirements...) (list fields...)))
    // or ($bind name (make-field-class "Name" (list bases...) (list field-specifications...))) declares.
    ClassRef static_class(const Node &binding) const
    {
        const auto [found, added] = classes.try_emplace(&binding);
        if (!added || head(binding) != "$bind" || binding.children.size() != 3) return found->second;
        const auto &form = binding.children[2];
        const auto &parts = form.children;
        if (parts.size() != 4 || head(parts[2]) != "list") return nullptr;
        Class klass{{}, {}, {}, std::vector<FieldSpec>{}, true};
        // An untyped field holds any value, as it does at runtime.
        const auto add_field = [&](std::string_view name, std::optional<Type> type, const Node &where) {
            if (type) validate(*type, where);
            klass.fields->push_back({Symbol{std::string(name)}, std::move(type)});
        };
        if (head(form) == "declare-class" && head(parts[3]) == "list")
        {
            klass.name = term_name(parts[1]);
            for (const auto &requirement : parts[2].children | std::views::drop(1))
            {
                const auto *generic = this->generic(requirement);
                klass.requirements.push_back(generic ? generic->generic
                    : std::make_shared<const Generic>(Generic{std::string(symbol(requirement)), 0}));
            }
            for (const auto &field : parts[3].children | std::views::drop(1))
                if (field.children.size() == 3)
                    add_field(field.children[1].lexeme, type_from_node(field.children[2]), field.children[2]);
        }
        else if (head(form) == "make-field-class" && parts[1].type == Node::Type::String)
        {
            klass.name = parts[1].lexeme;
            for (const auto &base : parts[2].children | std::views::drop(1))
                if (auto capability = class_at(base)) klass.capabilities.push_back(std::move(capability));
            if (head(parts[3]) == "list")
                for (const auto &specification : parts[3].children | std::views::drop(1))
                {
                    if (head(specification) != "field-specification" || specification.children.size() != 2 ||
                        head(specification.children[1]) != "quote" || specification.children[1].children.size() != 2)
                        continue;
                    const auto [name, type] = field_parts(specification.children[1].children[1]);
                    add_field(symbol(*name), type, *name);
                }
        }
        else return nullptr;
        return classes[&binding] = std::make_shared<const Class>(std::move(klass));
    }

    // The generic a ($bind name (declare-generic "name" (list parameters...) result))
    // or ($bind name (make-generic "name" arity)) declares, following name := generic aliases.
    StaticGeneric *generic(const Node &callee) const
    {
        const auto *binding = definition(callee);
        for (std::size_t depth = 0; binding && depth <= locals.size(); ++depth)
        {
            if (head(*binding) != "$bind" || binding->children.size() != 3) return nullptr;
            const auto &value = binding->children[2];
            if (value.type == Node::Type::Symbol && local(*binding))
            {
                binding = definition(value);
                continue;
            }
            if (const auto found = generics.find(binding); found != generics.end()) return &found->second;
            const auto &parts = value.children;
            Generic declared{parts.size() > 1 ? parts[1].lexeme : std::string{}, 0};
            if (head(value) == "declare-generic" && parts.size() == 4 && head(parts[2]) == "list" &&
                is_type_node(parts[3]) && std::ranges::all_of(parts[2].children | std::views::drop(1), is_type_node))
            {
                Type contract{"Function", {}};
                for (const auto &parameter : parts[2].children | std::views::drop(1))
                    contract.subclass.push_back(*type_from_node(parameter));
                contract.subclass.push_back(*type_from_node(parts[3]));
                declared.arity = contract.subclass.size() - 1;
                declared.signature = std::move(contract);
            }
            else if (head(value) == "make-generic" && parts.size() == 3 && parts[2].type == Node::Type::Number)
            {
                const auto count = parse_numeric<std::size_t>(parts[2].lexeme);
                if (!count || *count == 0 || *count > std::numeric_limits<int>::max()) return nullptr;
                declared.arity = *count;
            }
            else return nullptr;
            // Other modules may add methods to a generic declared elsewhere.
            const bool here = local(*binding);
            auto &made = generics[binding] = {std::make_shared<const Generic>(std::move(declared)), here, !here};
            reset(made);
            return &made;
        }
        return nullptr;
    }

    // A method the checker cannot see accepts anything and returns an unknown result.
    static TypedMethod unseen_method(std::size_t arity)
    {
        std::vector<Type> types(arity, any);
        auto signature = types;
        signature.push_back(dynamic);
        return {std::move(types), Callable{{}, Type{"Function", std::move(signature)}}};
    }

    static void add_method(const Generic &generic, TypedMethod method)
    {
        const auto existing = std::ranges::find(generic.methods, method.types, &TypedMethod::types);
        if (existing == generic.methods.end()) generic.methods.push_back(std::move(method));
        else *existing = std::move(method);
    }

    static void reset(const StaticGeneric &generic)
    {
        generic.generic->methods.clear();
        if (generic.unseen) add_method(*generic.generic, unseen_method(generic.generic->arity));
    }

    bool subtype(const Type &actual, const Type &expected) const
    {
        return is_subtype(actual, expected, *this);
    }

    bool numeric(const Type &type) const
    {
        return subtype(type, number);
    }

    bool external_class(const Type &type) const
    {
        const auto *binding = definition("$class-" + type.name);
        return binding && !local(*binding) && head(*binding) == "$bind" && binding->children.size() == 3 &&
               head(binding->children[2]) == "declare-class";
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

    // Records a top-level binding. A type declaration is checked here, as
    // other declarations' types may name it.
    void collect_binding(const Node &binding)
    {
        if (head(binding) != "$bind" || binding.children.size() != 3) return;
        const std::string name(symbol(binding.children[1]));
        if (const auto *form = type_declaration(binding))
        {
            const auto &declared = form->children[1].annotation->name;
            if (builtin_type(declared)) fail(binding, "reserved type name " + declared);
            validate(*form->children[2].annotation, binding);
            if (locals.contains(name)) fail(binding, "duplicate type declaration: " + declared);
        }
        const auto &value = binding.children[2];
        if (head(value) == "make-field-class" && value.children.size() == 4 &&
            value.children[1].type == Node::Type::String)
            field_classes.insert_or_assign(value.children[1].lexeme, &binding);
        locals.insert_or_assign(name, &binding);
    }

    void collect(const Node &form)
    {
        const auto &p = form.children;
        if (head(form) == "fun" && p.size() >= 3)
            functions.try_emplace(std::string(symbol(p[1])), signature(form, 2));
        if (head(form) != "$bind" || p.size() != 3) return;
        if (const auto *type = type_declaration(form))
        {
            const auto &name = type->children[1].annotation->name;
            if (refers_to(*type->children[2].annotation, name, *this))
                fail(form, "cyclic type declaration: " + name);
        }
        if (const auto *declared = generic(p[1]); declared && declared->local && declared->generic->signature)
        {
            const auto &contract = *declared->generic->signature;
            validate(contract, form, true);
            if (contains(contract, "Self") &&
                std::ranges::none_of(contract.subclass | std::views::take(contract.subclass.size() - 1),
                                     [](const auto &parameter) { return self_parameter(parameter) != nullptr; }))
                fail(form, "Self requires a Self or (type Self) parameter");
        }
        static_class(form);
    }

    void scan_methods(const Node &node, bool top_level)
    {
        if (const auto method = method_form(node))
            if (auto *operation = generic(*method->operation))
            {
                operation->extended = true;
                // Methods registered off the top level exist only once that code runs.
                operation->unseen |= !top_level;
            }
        for (const auto &child : node.children) scan_methods(child, false);
    }

    void publish_method(const MethodForm &form, Type result)
    {
        const auto *operation = generic(*form.operation);
        if (!operation) return;
        const auto &generic = *operation->generic;
        const auto &parts = form.lambda->children;
        // An untyped method on a class dispatches on the receiver's class, which types do not show.
        if (form.klass && parts.size() > 2 && !typed_method(parts, 1))
        {
            add_method(generic, unseen_method(generic.arity));
            return;
        }
        std::vector<Type> parameters;
        for_parameters(parts, 1, [&](const Node &parameter, const Node *tag)
        {
            auto annotation = parameter_type(parameter, tag);
            parameters.push_back(annotation ? *annotation : any);
        });
        if (parameters.size() != generic.arity)
            fail(*form.operation, "wrong method arity for " + generic.name);
        if (generic.signature)
        {
            const auto &contract = generic.signature->subclass;
            require(result, replace_self(contract.back(), self_type(*generic.signature, parameters)), *form.operation);
        }
        auto signature = parameters;
        signature.push_back(unknown(result) ? dynamic : std::move(result));
        add_method(generic, {std::move(parameters), Callable{{}, Type{"Function", std::move(signature)}}});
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
        return !named_type(type.name) && type != number && type.name != "Union" && type.name != "Intersection" &&
               !field_classes.contains(type.name) && !declared_class(type.name) && !external_class(type) &&
               std::ranges::all_of(type.subclass, [&](const auto &item) { return exact(item); });
    }

    static Type self_type(const Type &signature, const std::vector<Type> &args)
    {
        return self_binding(signature, args.size(), [&](std::size_t i) { return args[i]; }).value_or(dynamic);
    }

    Type generic_call(const StaticGeneric *operation, const std::vector<Type> &args, const Node &node)
    {
        if (!operation) return dynamic;
        const auto &generic = *operation->generic;
        Type fallback = dynamic;
        if (generic.signature)
        {
            const auto &contract = generic.signature->subclass;
            if (args.size() + 1 != contract.size())
                fail(node, "wrong argument count for " + generic.name);
            const auto self = self_type(*generic.signature, args);
            for (std::size_t i = 0; i < args.size(); ++i)
                if (!(contract[i].name == "Type" && self == dynamic && args[i] == Type{"Type", {}}))
                    require(args[i], replace_self(contract[i], self), node.children[i + 1]);
            fallback = replace_self(contract.back(), self);
        }
        if (generic.methods.empty()) return fallback;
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
        if (std::ranges::any_of(generic.methods, [&](const auto &method) {
            return std::ranges::any_of(method.types, [&](const auto &parameter) {
                return external_specializer(external_specializer, parameter);
            });
        })) return fallback;
        std::vector<const TypedMethod *> matching;
        for (const auto &method : generic.methods)
            if (std::ranges::equal(args, method.types, [&](const auto &arg, const auto &parameter) {
                return subtype(arg, parameter);
            })) matching.push_back(&method);
        bool ambiguous = false;
        const auto *selected = most_specific(matching, [&](std::size_t, const Type &left, const Type &right) {
            return subtype(left, right);
        }, ambiguous);
        if (!selected)
        {
            // A method the checker cannot see may be narrower than the ambiguous ones.
            if (ambiguous && operation->unseen) return fallback;
            fail(node, (ambiguous ? "ambiguous methods for " : "no applicable method for ") + generic.name);
        }
        // The runtime checks the result against the contract, so a Self-bound
        // contract result can be more precise than the method's own.
        const auto &result = selected->implementation.signature->subclass.back();
        return unknown(result) || subtype(fallback, result) ? fallback : result;
    }

    Type field_type(std::string_view klass, std::string_view name) const
    {
        const auto found = class_named(klass);
        const auto *field = found ? find_field(*found, name) : nullptr;
        return !field ? dynamic : field->annotation ? *field->annotation : any;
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
            if (is_symbol_type(*node.annotation, *this)) return *node.annotation;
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
                if (const auto klass = class_at(*method->klass))
                    sig.parameters.front() = {klass->name, {}};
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
            // Declaring a generic again starts it without methods.
            if (const auto redeclared = generics.find(&node); scope.top_level && redeclared != generics.end())
                reset(redeclared->second);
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
            if (const auto klass = class_at(p[1]))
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
                            const auto expected = field_type(klass->name, symbol(entry.children[1]));
                            require(expression(entry.children[2], scope), expected, entry.children[2]);
                        }
                        else expression(entry, scope);
                    }
                }
                else expression(record, scope);
                return {klass->name, {}};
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
        const auto *operation = !p.empty() && p.front().type == Node::Type::Symbol ? generic(p.front()) : nullptr;
        const bool contracted = operation && operation->local && operation->generic->signature;
        if (!scope.names.contains(op) && contracted) return generic_call(operation, args, node);
        if (!p.empty() && (op.empty() || scope.names.contains(op)))
        {
            auto callee = expression(p.front(), scope);
            if (callee.name == "Generic" && (scope.top_level || contracted))
                return generic_call(operation, args, node);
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
            const bool extended = operation && operation->extended;
            if (known_numeric && !extended)
                return arithmetic_result(op, args[0], args[1], &p[2]);
            const auto numeric_operand = [&](const Type &type) { return numeric(type) || variable(type); };
            if (op == "+" || op == "%" || op == "//" || op == "**" || extended ||
                !numeric_operand(args[0]) || !numeric_operand(args[1]))
            {
                auto result = generic_call(operation, args, node);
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
        if (const auto *primitive = find_primitive(op); primitive && !primitive->result.empty())
            return {std::string(primitive->result), {}};
        return generic_call(operation, args, node);
    }
};
}

void check_types(const Node &program, const SourceText *source, ResolveTypeCall resolve,
                 RecordExpressionType record)
{
    Checker(source, std::move(resolve), std::move(record)).run(program);
}
}
