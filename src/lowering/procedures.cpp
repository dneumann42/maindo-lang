#include "lowering.hpp"
#include "../profile.hpp"

namespace maindo::lowering_detail
{
namespace
{
struct BindingAnalysis
{
    std::set<std::string_view, std::less<>> addressed;
    std::set<std::string_view, std::less<>> local_references;
    std::set<std::string_view, std::less<>> bound;
    std::set<std::string_view, std::less<>> observed;
    bool eval = false;
    bool returns = false;

    void scan(const Node &node, bool nested = false)
    {
        const auto op = head(node);
        if (op == "quote") return;
        if (op == "eval") eval = true;
        if (op == "return" && !nested) returns = true;
        if (const auto name = symbol(node); !name.empty()) observed.insert(name);
        if (node.children.size() >= 2 &&
            (op == "$set" || op == "$rebind" || op == "$set-field" ||
             op == "move" || op == "ref" || op == "&"))
        {
            auto *target = &node.children[1];
            while (head(*target) == "." && target->children.size() == 3)
                target = &target->children[1];
            if (auto name = symbol(*target); !name.empty()) addressed.insert(name);
        }
        if (!nested && node.children.size() == 3 && (op == "$bind" || op == "$local"))
        {
            const auto name = symbol(node.children[1]);
            if (!bound.insert(name).second) observed.insert(name);
            const auto &value = node.children[2];
            if (value.children.size() == 2 &&
                (head(value) == "&+" || core_member(value) == "&+"))
                local_references.insert(name);
            scan(value);
            return;
        }
        if (!nested && node.children.size() >= 2 &&
            (op == "read-ref" || op == "@" || op == "write-ref" || op == "$set"))
        {
            if (const auto name = symbol(node.children[1]); !name.empty())
            {
                if (op == "write-ref") addressed.insert(name);
                for (std::size_t i = 2; i < node.children.size(); ++i) scan(node.children[i]);
                return;
            }
        }
        // Colliding names in nested scopes may conservatively keep a slot.
        for (const auto &child : node.children) scan(child, nested || op == "lambda");
    }
};
}

Definition Lowering::define(const std::vector<Node> &parts, std::size_t first,
                            bool allow_defaults)
{
    check(parts.size() > first, "missing procedure body");
    Definition result{&parts.back(), {}};
    for (std::size_t i = first; i + 1 < parts.size(); ++i)
    {
        const auto &parameter = parts[i];
        const bool optional = pair_form(parameter);
        check(!optional || allow_defaults, "command parameters cannot have defaults");
        auto name = symbol(optional ? parameter.children[1] : parameter);
        check(!name.empty(), "parameter must be a symbol");
        const bool rest = name.size() > 3 && name.ends_with("...");
        if (rest)
        {
            check(i + 2 == parts.size() || (i + 3 == parts.size() && is_type_node(parts[i + 1])),
                  "only the last parameter can collect the remaining arguments");
            check(!optional, "a parameter that collects the remaining arguments cannot have a default");
            name.remove_suffix(3);
        }
        check_bindable(name);
        for (const auto &previous : result.parameters)
            check(previous.name != name, "duplicate parameter");
        const auto &binding = optional ? parameter.children[1] : parameter;
        auto annotation = binding.annotation;
        // A following type term annotates the parameter, as in `self Vec3`.
        if (!annotation && i + 2 < parts.size() && is_type_node(parts[i + 1]))
        {
            auto type = type_from_node(parts[i + 1]);
            check(type.has_value(), "invalid type application for parameter " + std::string(name));
            annotation = std::make_shared<const Type>(std::move(*type));
            ++i;
        }
        // The type of a rest parameter is that of each argument it collects.
        if (rest && annotation) annotation = std::make_shared<const Type>(Type{"List", {*annotation}});
        result.parameters.push_back({std::string(name), optional ? &parameter.children[2] : nullptr,
                                     std::move(annotation), rest});
    }
    return result;
}

void Lowering::procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures,
                         std::string_view name,
                         const std::map<std::string, Type, std::less<>> *captured_types)
{
    profile::Stage stage("lower procedure");
    Code code{function, &function.add_block(), {}};
    Scope scope;
    BindingAnalysis bindings;
    for (const auto &name : captures) bindings.observed.insert(name);
    bindings.scan(*definition.body);
    for (const auto &parameter : definition.parameters)
    {
        bindings.observed.insert(parameter.name);
        if (parameter.fallback) bindings.scan(*parameter.fallback);
    }
    if (!bindings.eval)
    {
        scope.addressed_bindings = &bindings.addressed;
        std::erase_if(bindings.local_references, [&](auto name) { return bindings.observed.contains(name); });
        scope.local_reference_candidates = &bindings.local_references;
    }
    scope.space = definition.space;
    scope.defining_environment = definition.defining_environment;
    scope.document = definition.document;
    code.document = definition.document;
    code.offset = definition.body->offset;
    code.function_name = name;
    Function::SourceScope source(function, native_emission ? ir_source_note(code.document, *definition.body) : "");
    trace_enter(code, code.function_name, code.document);
    trace_site(code);
    auto args = function.parameter(0);
    List signature;
    const bool rest = !definition.parameters.empty() && definition.parameters.back().rest;
    for (const auto &parameter : definition.parameters)
    {
        if (parameter.rest) signature.items.emplace_back(List{{Symbol{parameter.name}}});
        else if (parameter.fallback) signature.items.emplace_back(String{parameter.name});
        else signature.items.emplace_back(Symbol{parameter.name});
    }
    std::ostringstream encoded_signature;
    encode(encoded_signature, signature);
    const auto serialized = encoded_signature.str();
    args = runtime(code, rest ? "md_bind_rest" : "md_bind_procedure",
                   {args, size(definition.parameters.size()), literal_bytes(serialized), size(serialized.size())});
    for (std::size_t i = 0; i < captures.size(); ++i)
    {
        auto slot = runtime(code, scope.needs_slot(captures[i]) ? "md_pop" : "md_pop_value",
                            {function.parameter(1), size(i)});
        scope.slots.emplace(captures[i], slot);
        if (captured_types)
            if (const auto type = captured_types->find(captures[i]); type != captured_types->end())
                scope.annotations.emplace(type->first, type->second);
        code.locals.push_back(slot);
    }
    for (std::size_t i = 0; i < definition.parameters.size(); ++i)
    {
        const auto &parameter = definition.parameters[i];
        const bool addressable = scope.needs_slot(parameter.name);
        auto slot = runtime(code, addressable ? "md_pop_argument" : "md_pop_value_argument",
                            {args, size(i)});
        if (parameter.fallback)
        {
            auto storage = code.block->stack_slot(ptr());
            code.block->store(slot, storage);
            auto &use_default = function.add_block();
            auto &ready = function.add_block();
            auto missing = code.block->compare(llvm_ir::IntPredicate::Eq, slot, null());
            code.block->branch(missing, use_default, ready);
            code.block = &use_default;
            auto value = scoped(code, scope, *parameter.fallback);
            if (addressable) value = runtime(code, "md_slot", {value});
            code.block->store(value, storage);
            code.block->jump(ready);
            code.block = &ready;
            slot = ready.load(storage);
        }
        if (parameter.annotation) scope.annotations.insert_or_assign(parameter.name, *parameter.annotation);
        scope.slots.insert_or_assign(parameter.name, slot);
        code.locals.push_back(slot);
    }
    effect(code, "md_drop", {args});
    if (!captures.empty()) effect(code, "md_drop", {function.parameter(1)});
    native_integer_entry(code, scope);
    if (!bindings.returns)
    {
        auto value = expression(code, scope, *definition.body);
        cleanup(code, 0);
        trace_leave(*code.block);
        code.block->ret(value);
        return;
    }
    auto result = runtime(code, "md_empty_slot");
    auto &end = function.add_block();
    Target target{end, result, 0};
    scope.target = &target;
    auto value = expression(code, scope, *definition.body);
    effect(code, "md_assign", {result, value});
    cleanup(code, 0);
    code.block->jump(end);
    code.block = &end;
    trace_leave(*code.block);
    code.block->ret(result);
}

bool Lowering::mentions(const Node &node, std::string_view name)
{
    if (symbol(node) == name) return true;
    if (head(node) == "quote") return false;
    for (const auto &child : node.children)
        if (mentions(child, name)) return true;
    return false;
}

Type Lowering::procedure_signature(const Definition &definition, const Node &form)
{
    if (const auto inferred = inferred_types.find(&form);
        inferred != inferred_types.end() &&
        (inferred->second.name == "Function" || inferred->second.name == "Intersection"))
        return inferred->second;
    // A declared result holds only for the declared parameters: the body was
    // checked for the argument types of its calls, not for any Object.
    Type signature{"Function", {}};
    bool declared = true;
    for (const auto &parameter : definition.parameters)
    {
        signature.subclass.push_back(parameter.annotation ? *parameter.annotation : Type{"Object", {}});
        declared = declared && parameter.annotation;
    }
    signature.subclass.push_back(declared && definition.body->annotation ? *definition.body->annotation
                                                                          : Type{"Object", {}});
    return signature;
}

List Lowering::code_globals(const Scope &scope, const Node &lambda) const
{
    List globals;
    std::set<std::string, std::less<>> seen;
    const auto add = [&](std::string_view spelling, CallableGlobal::Kind kind, const std::string &module,
                         const std::string &name) {
        globals.items.emplace_back(List{{String{std::string(spelling)}, Int{static_cast<std::int64_t>(kind)},
                                         String{module}, String{name}}});
    };
    // A name the clean eval scope resolves the same way needs no binding.
    const auto consider = [&](std::string_view name) -> bool {
        if (name.empty() || scope.slots.contains(name) || !seen.insert(std::string(name)).second) return false;
        if (const auto *entry = resolve(scope, name))
        {
            // Eval definitions belong to their environment, which is saved whole.
            if (entry->is_command() || entry->overlay || entry->native_id) return true;
            if (const auto found = base->exports.find(name); found != base->exports.end() && found->second == entry)
                return true;
            add(name, entry->is_value() ? CallableGlobal::Kind::Value : CallableGlobal::Kind::Function,
                entry->space->storage_key, entry->name);
            return true;
        }
        if (!scope.space || scope.space->foreign.contains(name)) return false;
        const Space *module = nullptr;
        try { module = module_ref(scope, Node{Node::Type::Symbol, std::string(name), {}}); }
        catch (const std::exception &) {}
        if (!module || module->storage_key.empty()) return false;
        add(name, CallableGlobal::Kind::Module, module->storage_key, {});
        return true;
    };
    const auto consider_type = [&](const auto &self, const Type &type) -> void {
        for (const auto &prefix : {"", "$class-", "$type-"})
            consider(std::string(prefix) + type.name);
        for (const auto &argument : type.subclass) self(self, argument);
    };
    const auto walk = [&](const auto &self, const Node &node) -> void {
        if (node.annotation) consider_type(consider_type, *node.annotation);
        if (node.type == Node::Type::Symbol)
        {
            consider(node.lexeme.ends_with("...") ? std::string_view(node.lexeme).substr(0, node.lexeme.size() - 3)
                                                 : std::string_view(node.lexeme));
            return;
        }
        if (node.type != Node::Type::List) return;
        if (head(node) == "quote") return;
        if (head(node) == "." && node.children.size() == 3)
        {
            self(self, node.children[1]);
            if (node.children[2].type == Node::Type::List) self(self, node.children[2]);
            return;
        }
        for (const auto &child : node.children) self(self, child);
    };
    walk(walk, lambda);
    return globals;
}

std::string Lowering::code_metadata(const Scope &scope, const Node &lambda,
                                    const std::vector<std::string> &parameters, std::string_view name) const
{
    List captured;
    for (const auto &parameter : parameters) captured.items.emplace_back(String{parameter});
    const List metadata{{String{syntax_text(lambda, true)}, std::move(captured),
                         String{scope.space ? scope.space->storage_key : std::string{}}, String{std::string(name)},
                         code_globals(scope, lambda)}};
    std::ostringstream out;
    encode(out, metadata);
    return out.str();
}

Value Lowering::make_closure(Code &code, const Scope &scope, const Node &lambda, Value procedure, Value captures,
                             Type signature, const std::vector<std::string> &parameters, std::string_view name,
                             Value native_int)
{
    const auto metadata = code_metadata(scope, lambda, parameters, name);
    return runtime(code, "md_closure", {procedure, captures, constant(code, signature), literal_bytes(metadata),
                                        size(metadata.size()), native_int, size(scope.defining_environment)});
}

void Lowering::register_module_code(Code &code, const Space &space)
{
    if (space.storage_key.empty()) return;
    List table;
    Scope scope;
    scope.space = &space;
    for (const auto &[name, entry] : space.entries)
    {
        if (!entry.definition || entry.is_command() || entry.overlay || head(*entry.form) != "fun") continue;
        auto lambda = *entry.form;
        lambda.children.erase(lambda.children.begin() + 1);
        lambda.children.front().lexeme = "lambda";
        table.items.emplace_back(List{{String{name}, String{code_metadata(scope, lambda, {}, name)}}});
    }
    if (table.items.empty()) return;
    std::ostringstream out;
    encode(out, table);
    const auto text = out.str();
    effect(code, "md_register_module_code", {literal_bytes(space.storage_key), size(space.storage_key.size()),
                                             literal_bytes(text), size(text.size())});
}

Value Lowering::closure(Code &code, const Scope &scope, const Node &lambda,
                        const std::optional<GenericBinding> &method)
{
    const auto definition = define(lambda.children, 1);
    std::vector<std::string> names;
    for (const auto &[name, slot] : scope.slots)
    {
        bool used_in_default = false;
        bool shadowed = false;
        for (const auto &parameter : definition.parameters)
        {
            if (parameter.fallback && mentions(*parameter.fallback, name))
                used_in_default = true;
            if (parameter.name == name)
            {
                shadowed = true;
                break;
            }
        }
        if (used_in_default || (!shadowed && mentions(*definition.body, name)))
            names.push_back(name);
    }
    auto &function = module.declare("maindo.lambda." + std::to_string(next_lambda++), ptr(), {ptr(), ptr()});
    if (native_emission) function.make_local();
    auto local = definition;
    local.space = scope.space;
    local.document = scope.document;
    local.defining_environment = scope.defining_environment;
    // Only a method that captures nothing can be selected without its closure.
    const bool native_method = method && names.empty();
    const auto &body = native_method ? method_definitions.emplace_back(std::move(local)) : local;
    if (native_method)
    {
        native_methods.emplace(&lambda, &function);
        record_numeric_method(code, *method, scope, definition, function);
        plan_integer_method(scope, body, function);
    }
    procedure(function, body, names, "<lambda>", &scope.annotations);
    if (native_method) checked_integer_entry(function);
    // A generic site calls the method's checked entry, never its native code
    // directly, so a region entered elsewhere still runs the method's checks.
    const auto integer = integer_functions.find(&function);
    const auto native_int = integer != integer_functions.end() && integer->second.checked
        ? integer->second.checked->address() : null();
    auto captures = names.empty() ? null() : runtime(code, "md_args");
    std::vector<std::string> parameters;
    for (const auto &name : names)
    {
        effect(code, "md_push", {captures, runtime(code, "md_copy", {scope.slots.at(name)})});
        auto annotation = scope.annotations.find(name);
        parameters.push_back(annotation == scope.annotations.end() ? name :
                             name + " " + type_text(annotation->second));
    }
    return make_closure(code, scope, lambda, function.address(), captures, procedure_signature(definition, lambda),
                        parameters, {}, native_int);
}
}
