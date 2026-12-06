#include "checker.hpp"

#include "../eval_internal.hpp"
#include "../profile.hpp"

#include <ranges>

namespace maindo::typecheck_detail
{
namespace
{
std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::Symbol) return node.lexeme;
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return {};
}
}

const Node *Checker::definition(const Node &callee) const
{
    // A name the module cannot reach is reported where it is written.
    if (procedure_scope && current == procedure_module && callee.type == Node::Type::Symbol)
        if (const auto found = procedure_scope->functions.find(symbol(callee));
            found != procedure_scope->functions.end())
            return &found->second.form;
    try
    {
        const auto &source = modules[current].source;
        if (procedure_scope && current == procedure_module && procedure_scope->native_context &&
            source.resolve_saved)
            return source.resolve_saved(procedure_scope->native_context, callee);
        return source.resolve(callee);
    }
    catch (const Diagnostic &) { throw; }
    catch (const std::exception &error) { fail(callee, error.what()); }
}

// The value of a module: a record of its exported values.
std::optional<Type> Checker::module_value(const Node &node)
{
    const auto &lookup = modules[current].source.module_exports;
    const auto exports = lookup ? lookup(node) : std::nullopt;
    if (!exports) return std::nullopt;
    Type result{"Record", {}};
    for (const auto &[name, form] : *exports)
    {
        if (head(*form) != "fun" && !binding_form(*form))
        {
            // A module of a library.
            const auto dot = [&](std::string text) { return Node{Node::Type::Symbol, std::move(text), {}}; };
            if (const auto nested = module_value(Node{Node::Type::List, {}, {dot("."), node, dot(name)}}))
                result.subclass.push_back(field_entry(name, *nested));
            continue;
        }
        const Switch in(*this, owner(*form));
        result.subclass.push_back(field_entry(name, definition_type(*form, node)));
    }
    std::ranges::sort(result.subclass, {}, &Type::name);
    return result;
}

const Node *Checker::definition(std::string_view name) const
{
    return definition(Node{Node::Type::Symbol, std::string(name), {}});
}

// Whether a definition belongs to the module being checked: an eval
// program shares the module it runs in.
bool Checker::own(const Node &form) const
{
    const auto m = owner(form);
    return m == current || (modules[m].source.space && modules[m].source.space == modules[current].source.space);
}

std::size_t Checker::owner(const Node &form) const
{
    const auto found = module_of.find(&form);
    return found == module_of.end() ? current : found->second;
}

bool Checker::binding_form(const Node &form)
{
    return head(form) == "$bind" && form.children.size() == 3 && !symbol(form.children[1]).empty();
}

const Node *Checker::type_declaration(const Node &binding)
{
    if (!binding_form(binding)) return nullptr;
    const auto &form = binding.children[2];
    if (head(form) != "declare-type" || form.children.size() != 3 ||
        !is_type_node(form.children[1]) || !is_type_node(form.children[2])) return nullptr;
    return &form;
}

const Node *Checker::declaration(std::string_view prefix, std::string_view name,
                        const std::map<std::string, const Node *, std::less<>> &fallback) const
{
    if (public_nominal_name(name) == name)
        if (const auto *found = definition(std::string(prefix) + std::string(name))) return found;
    const auto global = fallback.find(name);
    return global == fallback.end() ? nullptr : global->second;
}

const Type *Checker::named_type(std::string_view name) const
{
    const auto *binding = declaration("$type-", name, global_types);
    const auto *form = binding ? type_declaration(*binding) : nullptr;
    return form ? form->children[2].annotation.get() : nullptr;
}

ClassRef Checker::declared_class(std::string_view name) const
{
    const auto *binding = declaration("$class-", name, global_classes);
    return binding && binding_form(*binding) && head(binding->children[2]) == "declare-class"
        ? static_class(*binding) : nullptr;
}

ClassRef Checker::nominal_class(std::string_view name) const
{
    const auto found = field_classes.find(name);
    return found == field_classes.end() ? builtin_class(name) : static_class(*found->second);
}

bool Checker::closure_subtype(const Type &actual, const Type &expected) const
{
    return const_cast<Checker *>(this)->closure_conforms(actual, expected);
}

// The class ($bind name (declare-class Name (list requirements...) (list fields...)))
// or ($bind name (make-field-class "Name" (list bases...) (list field-specifications...))) declares.
ClassRef Checker::static_class(const Node &binding) const
{
    const auto [found, added] = classes.try_emplace(&binding);
    if (!added || !binding_form(binding)) return found->second;
    // Resolve names in the declaration's scope.
    const Switch in(*this, owner(binding));
    const auto &form = binding.children[2];
    const auto &parts = form.children;
    if (parts.size() != 4 || head(parts[2]) != "list") return nullptr;
    Class klass{{}, {}, {}, std::vector<FieldSpec>{}, true};
    const auto add_field = [&](std::string_view name, std::optional<Type> type) {
        klass.fields->push_back({Symbol{std::string(name)}, std::move(type)});
    };
    if (head(form) == "declare-class" && head(parts[3]) == "list")
    {
        klass.name = term_name(parts[1]);
        for (const auto &requirement : parts[2].children | std::views::drop(1))
        {
            const auto *operation = generic(requirement);
            klass.requirements.push_back(operation ? operation->generic
                : std::make_shared<const Generic>(Generic{std::string(symbol(requirement)), 0}));
        }
        for (const auto &field : parts[3].children | std::views::drop(1))
            if (field.children.size() == 3) add_field(field.children[1].lexeme, type_from_node(field.children[2]));
    }
    else if (head(form) == "make-field-class" && parts[1].type == Node::Type::String)
    {
        klass.name = parts[1].lexeme;
        for (const auto &base : parts[2].children | std::views::drop(1))
            if (const auto *declared = definition(base))
                if (auto capability = static_class(*declared)) klass.capabilities.push_back(std::move(capability));
        if (head(parts[3]) == "list")
            for (const auto &specification : parts[3].children | std::views::drop(1))
            {
                if (head(specification) != "field-specification" || specification.children.size() != 2 ||
                    head(specification.children[1]) != "quote" || specification.children[1].children.size() != 2)
                    continue;
                const auto [name, type] = field_parts(specification.children[1].children[1]);
                add_field(symbol(*name), type);
            }
    }
    else return nullptr;
    return classes[&binding] = std::make_shared<const Class>(std::move(klass));
}

// The generic a ($bind name (declare-generic "name" (list parameters...) result))
// or ($bind name (make-generic "name" arity)) declares, following name := generic aliases.
StaticGeneric *Checker::generic(const Node &callee) const
{
    const auto *binding = definition(callee);
    for (std::size_t depth = 0; binding && depth < 16; ++depth)
    {
        if (!binding_form(*binding)) return nullptr;
        const auto &value = binding->children[2];
        if (value.type == Node::Type::Symbol)
        {
            const Switch in(*this, owner(*binding));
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
            if (!count || *count == 0) return nullptr;
            declared.arity = *count;
        }
        else return nullptr;
        return &(generics[binding] = {std::make_shared<const Generic>(std::move(declared)), {}});
    }
    return nullptr;
}

std::span<const Node> Checker::top_forms(std::size_t m) const
{
    const auto &program = *modules[m].source.program;
    return head(program) == "do" ? std::span(program.children).subspan(1) : std::span(&program, 1);
}

void Checker::index_module(std::size_t m)
{
    const Switch in(*this, m);
    for (const auto &form : top_forms(m))
    {
        module_of.emplace(&form, m);
        if (!binding_form(form)) continue;
        const std::string name(symbol(form.children[1]));
        const auto &value = form.children[2];
        if (const auto *declared = type_declaration(form))
        {
            const auto &type_name = declared->children[1].annotation->name;
            if (builtin_type(public_nominal_name(type_name)) || public_nominal_name(type_name) == "String") fail(form, "reserved type name " + type_name);
            global_types.try_emplace(type_name, &form);
        }
        if (name.starts_with("$class-") && head(value) == "declare-class")
        {
            // Reject built-in class names because type identity uses the name.
            const auto class_name = name.substr(7);
            const auto *source = modules[m].source.source;
            if (builtin_type(class_name) ||
                (class_name == "String" && (!source || source->name != "<builtin>/maindo/core.maindo")))
                fail(form, "reserved type name " + class_name);
            global_classes.try_emplace(value.children.size() > 1 && value.children[1].annotation
                ? value.children[1].annotation->name : class_name, &form);
        }
        if (head(value) == "make-field-class" && value.children.size() == 4 &&
            value.children[1].type == Node::Type::String)
            field_classes.insert_or_assign(value.children[1].lexeme, &form);
    }
    // A module binding is declared by its first binding, which may annotate it.
    for (const auto &form : top_forms(m))
        if (binding_form(form) && definition(form.children[1]) == &form)
        {
            auto &global = globals[{m, std::string(symbol(form.children[1]))}];
            if (form.children[1].annotation && !global.annotation)
            {
                global.annotation = form.children[1].annotation;
                global.declared = *global.annotation;
            }
        }
    for (const auto &form : top_forms(m))
    {
        if (const auto *type = type_declaration(form))
        {
            const auto &name = type->children[1].annotation->name;
            if (refers_to(*type->children[2].annotation, name, *this))
                fail(form, "cyclic type declaration: " + name);
        }
        scan_functions(form, false, m);
    }
}

// Records the module bindings that function bodies assign.
void Checker::scan_functions(const Node &node, bool in_function, std::size_t m)
{
    const auto op = head(node);
    if (op == "quote" || is_command_declaration(op)) return;
    if (in_function && node.children.size() >= 2 &&
        (op == "$set" || op == "$rebind" || op == "$set-field" || op == "move" || op == "ref" || op == "&"))
    {
        const auto [name, path] = field_path(node.children[1]);
        if (!name.empty()) modules[m].assigned_in_functions.emplace(name);
    }
    const bool function = in_function || op == "lambda" || op == "fun";
    for (const auto &child : node.children) scan_functions(child, function, m);
}

std::optional<Checker::MethodForm> Checker::method_form(const Node &node)
{
    const auto &p = node.children;
    if (p.size() != 4 || head(p[3]) != "lambda" || p[3].children.size() < 2) return {};
    if (head(node) == "register-typed-method") return MethodForm{&p[1], &p[3]};
    if (head(node) == "register-method") return MethodForm{&p[2], &p[3], &p[1]};
    return {};
}

void Checker::forbid_nested_methods(const Node &node) const
{
    const auto op = head(node);
    if (op == "quote" || is_command_declaration(op)) return;
    if (method_form(node))
        fail(node, "a method must be registered at the top level of a module, where the type checker sees it");
    for (const auto &child : node.children) forbid_nested_methods(child);
}

void Checker::collect_methods(std::size_t m)
{
    const Switch in(*this, m);
    for (const auto &form : top_forms(m))
    {
        const auto method = method_form(form);
        if (!method)
        {
            forbid_nested_methods(form);
            continue;
        }
        for (const auto &child : method->lambda->children) forbid_nested_methods(child);
        auto *operation = generic(*method->operation);
        if (!operation) fail(form, "a method needs a generic declared at the top level of a module");
        const auto &parameters = this->parameters(*method->lambda, 1);
        StaticMethod added{{}, method->lambda, m, method->klass != nullptr};
        bool dynamic = false;
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            Type type = parameters[i].annotation ? *parameters[i].annotation : object;
            if (method->klass && i == 0 && !parameters[i].annotation)
            {
                const auto *declared = definition(*method->klass);
                const auto klass = declared ? static_class(*declared) : nullptr;
                // The values of a class the program builds while it runs
                // have type Object, so no call selects its methods statically.
                if (!klass) dynamic = true;
                else type = named(klass->name);
            }
            added.types.push_back(std::move(type));
        }
        if (dynamic)
        {
            dynamic_methods.emplace_back(method->lambda, m);
            continue;
        }
        if (added.types.size() != operation->generic->arity)
            fail(*method->operation, "wrong method arity for " + operation->generic->name);
        const auto &generic = *operation->generic;
        if (std::ranges::find(generic.methods, added.types, &TypedMethod::types) == generic.methods.end())
            generic.methods.push_back({added.types, {}});
        const auto same = std::ranges::find(operation->methods, added.types, &StaticMethod::types);
        if (same == operation->methods.end()) operation->methods.push_back(std::move(added));
        else *same = std::move(added);
    }
    // A generic signature may mention Self only with a Self parameter.
    for (const auto &form : top_forms(m))
        if (binding_form(form) && head(form.children[2]) == "declare-generic")
            if (const auto *declared = generic(form.children[1]); declared && declared->generic->signature)
            {
                const auto &contract = *declared->generic->signature;
                if (refers_to(contract, "Self", *this) &&
                    std::ranges::none_of(contract.subclass | std::views::take(contract.subclass.size() - 1),
                                         [](const Type &parameter) { return self_parameter(parameter) != nullptr; }))
                    fail(form, "Self requires a Self or (type Self) parameter");
            }
}

void Checker::check_module(std::size_t m)
{
    auto &module = modules[m];
    if (module.state != Module::Unchecked) return;
    module.state = Module::Checking;
    const Switch in(*this, m);
    Scope scope;
    for (const auto &binding : module.source.bindings)
    {
        Var var{binding.type, binding.fixed ? std::make_shared<const Type>(binding.type) : nullptr};
        var.imported = binding.fixed;
        scope.vars.insert_or_assign(binding.name, std::move(var));
    }
    for (const auto &form : top_forms(m))
        if (binding_form(form) && definition(form.children[1]) == &form)
        {
            const std::string name(symbol(form.children[1]));
            const auto &global = globals[{m, name}];
            if (!module.assigned_in_functions.contains(name))
                scope.vars.insert_or_assign(name, Var{never, global.annotation, true});
        }
    {
        profile::Stage stage("check: top-level expressions");
        for (const auto &form : top_forms(m))
        {
            if (scope.dead) break;
            expression(form, scope);
            if (module.source.environment && binding_form(form))
            {
                const std::string name(symbol(form.children[1]));
                if (const auto found = scope.vars.find(name); found != scope.vars.end())
                    module.environment_globals.insert_or_assign(name, Var{found->second.type,
                        std::make_shared<const Type>(found->second.type)});
            }
        }
    }
    {
        profile::Stage stage("check: methods");
        for (const auto &form : top_forms(m))
            if (const auto method = method_form(form)) check_method(*method, form, m);
        for (const auto &[lambda, owner] : dynamic_methods)
            if (owner == m)
                specialize(*lambda, 1, m, 0, std::vector<std::optional<Type>>(parameters(*lambda, 1).size(), object), *lambda);
    }
    // Functions with declared parameters and every method are checked
    // against their declarations, whether or not the program calls them.
    {
        profile::Stage stage("check: declared functions");
        for (const auto &form : top_forms(m))
            if (head(form) == "fun" && form.children.size() >= 3)
            {
                const auto &parameters = this->parameters(form, 2);
                if (std::ranges::all_of(parameters, [](const Parameter &p) { return bool(p.annotation); }))
                    specialize(form, 2, m, 0, declared_arguments(parameters), form);
            }
    }
    module.state = Module::Checked;
}

void Checker::check_method(const MethodForm &method, const Node &form, std::size_t m)
{
    const auto *operation = generic(*method.operation);
    const auto found = std::ranges::find(operation->methods, method.lambda, &StaticMethod::lambda);
    if (found == operation->methods.end()) return;
    std::vector<std::optional<Type>> args(found->types.begin(), found->types.end());
    auto result = specialize(*method.lambda, 1, m, 0, std::move(args), form);
    if (const auto &signature = operation->generic->signature)
    {
        const auto self = self_binding(*signature, found->types.size(), [&](std::size_t i) { return found->types[i]; });
        require(result, replace_self(signature->subclass.back(), self.value_or(object)), *method.operation);
    }
}

Global *Checker::global_of(const Node &binding)
{
    if (!binding_form(binding)) return nullptr;
    const auto found = globals.find({owner(binding), std::string(symbol(binding.children[1]))});
    return found == globals.end() ? nullptr : &found->second;
}

Type Checker::read_global(const Node &binding)
{
    check_module(owner(binding));
    auto *global = global_of(binding);
    if (!global) return never;
    global->read = true;
    return global->declared;
}

void Checker::assign_global(Global &global, const Type &value, const Node &where, const Scope &scope)
{
    if (global.annotation) return require(value, *global.annotation, where);
    if (modules[current].source.eval) return require(value, global.declared, where);
    if (scope.unevaluated || subtype(value, global.declared)) return;
    global.declared = join(global.declared, value);
    if (global.read) restart = true;
}
}
