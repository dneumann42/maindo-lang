#include "lowering.hpp"
#include "../ui/layout.hpp"

namespace maindo::lowering_detail
{
std::optional<GenericBinding> Lowering::generic_binding(const Scope &scope, const Node &callee,
                                                        const Entry *entry)
{
    if (entry)
    {
        const auto &form = *entry->form;
        if (entry->is_value() && form.children.size() == 3 &&
            head(form.children[2]) == "declare-generic")
            return GenericBinding{entry->space, entry->name};
        return {};
    }
    if (symbol(callee).empty() || !scope.slots.contains(symbol(callee))) return {};
    GenericBinding key{scope.space, symbol(callee)};
    if (generic_bindings.contains(key)) return key;
    return {};
}

bool Lowering::dispatch_subtype(const Type &actual, const Type &expected)
{
    return expected == Type{"Object", {}} || actual == expected ||
           (expected == Type{"Number", {}} &&
            (actual == Type{"Int", {}} || actual == Type{"Real", {}}));
}

Function *Lowering::dispatch_site(const Scope &scope, const std::vector<Node> &parts, const Entry *entry)
{
    auto binding = generic_binding(scope, parts.front(), entry);
    if (!binding) return nullptr;
    std::vector<Type> arguments;
    std::vector<std::string> signature;
    for (std::size_t i = 1; i < parts.size(); ++i)
    {
        const auto &argument = parts[i];
        Type type{"Object", {}};
        if (argument.annotation && argument.type != Node::Type::TypeLiteral)
            type = *argument.annotation;
        else if (argument.type == Node::Type::Number)
            type.name = integer_spelling(argument.lexeme) ? "Int" : "Real";
        else if (argument.type == Node::Type::String)
            type.name = "String";
        else if (argument.type == Node::Type::Char)
            type.name = "Char";
        else if (auto annotation = scope.annotations.find(symbol(argument));
                 annotation != scope.annotations.end())
            type = annotation->second;
        else if (auto inferred = inferred_types.find(&argument); inferred != inferred_types.end())
            type = inferred->second;
        signature.push_back(type_text(type));
        arguments.push_back(std::move(type));
    }
    const auto key = std::pair{*binding, std::move(signature)};
    if (auto known_site = dispatch_wrappers.find(key); known_site != dispatch_wrappers.end())
        return known_site->second;
    auto &wrapper = module.declare("maindo.dispatch." + std::to_string(dispatch_sites.size()),
                                   ptr(), {ptr(), ptr()});
    if (native_emission) wrapper.make_local();
    dispatch_sites.push_back({std::move(*binding), std::move(arguments), &wrapper});
    dispatch_wrappers.emplace(key, &wrapper);
    return &wrapper;
}

void Lowering::optimize_dispatch()
{
    for (const auto &site : dispatch_sites)
    {
        const MethodCandidate *selected = nullptr;
        if (auto methods = method_candidates.find(site.binding); methods != method_candidates.end())
        {
            for (const auto &method : methods->second)
            {
                if (!std::ranges::equal(site.arguments, method.parameters, dispatch_subtype))
                    continue;
                if (!selected || std::ranges::equal(method.parameters, selected->parameters,
                                                    dispatch_subtype))
                    selected = &method;
            }
            if (!selected && methods->second.size() == 1 &&
                methods->second.front().parameters.size() == site.arguments.size())
                selected = &methods->second.front();
        }
        auto &entry = site.wrapper->add_block();
        const auto callable = site.wrapper->parameter(0);
        const auto args = site.wrapper->parameter(1);
        if (!selected)
        {
            auto &invoke = module.declare("md_invoke", ptr(), {ptr(), ptr()});
            entry.ret(*entry.call(invoke, {callable, args}));
            continue;
        }
        auto &prepare = module.declare("md_dispatch_prepare", ptr(), {ptr(), ptr(), ptr()});
        auto &finish = module.declare("md_dispatch_finish", ptr(), {ptr(), ptr()});
        const auto result = *entry.call(prepare, {callable, args, selected->function->address()});
        auto &direct = site.wrapper->add_block();
        auto &fallback = site.wrapper->add_block();
        entry.branch(entry.compare(llvm_ir::IntPredicate::Eq, result, null()), direct, fallback);
        fallback.ret(result);
        auto &completed = site.wrapper->add_block();
        auto &unwind = site.wrapper->add_block();
        site.wrapper->set_personality(module.declare("__gxx_personality_v0", IRType::integer(32), {}, true));
        const auto value = *direct.invoke(*selected->function, {args, null()}, completed, unwind);
        completed.ret(*completed.call(finish, {callable, value}));
        unwind.cleanup_and_resume(module.declare("md_drop", IRType::void_type(), {ptr()}), {callable});
    }
}

void Lowering::record_numeric_method(Code &code, const GenericBinding &binding, const Scope &scope,
                                     const Definition &definition, Function &function)
{
    if (binding.first != core || definition.parameters.size() != 2 ||
        head(*definition.body) != "do" || definition.body->children.size() != 2 ||
        !definition.body->annotation) return;

    const auto op = integer_operator(binding.second);
    const bool integer = op && integer_generic(*op) == binding.second;
    const auto layout = std::ranges::find(layout_operators, binding.second);
    if (!integer && layout == layout_operators.end()) return;
    const bool comparison = binding.second == "<=" || binding.second == ">=";
    if (*definition.body->annotation != Type{comparison ? "Boolean" : "Number", {}}) return;
    const auto &expression = definition.body->children[1];
    const auto primitive = integer ? maindo::integer_primitive(*op)
        : comparison ? "number-less-or-equal" : "number-divide";
    if (head(expression) != primitive || resolve(scope, primitive) || expression.annotation ||
        expression.children.size() != 3) return;
    for (std::size_t i = 0; i < 2; ++i)
    {
        const auto &parameter = definition.parameters[i];
        const auto &argument = expression.children[binding.second == ">=" ? 2 - i : i + 1];
        if (!parameter.annotation || *parameter.annotation != Type{"Number", {}} ||
            parameter.fallback || argument.annotation || parameter.name != symbol(argument) ||
            parameter.name == primitive) return;
    }
    if (integer)
    {
        const auto index = static_cast<unsigned>(*op);
        integer_methods[index] = &function;
        effect(code, "md_note_native_int_operator", {size(index), function.address()});
    }
    if (layout != layout_operators.end())
        effect(code, "md_layout_operator", {size(layout - layout_operators.begin()), function.address()});
}

void Lowering::collect_generic_bindings(const Space &active, const Node *overlay)
{
    const auto collect_local_generics = [&](const Space &space, const Node &program) {
        if (head(program) != "do") return;
        for (const auto &form : program.children)
            if ((head(form) == "$bind" || head(form) == ":=") && form.children.size() == 3 &&
                head(form.children[2]) == "declare-generic")
                generic_bindings.emplace(&space, symbol(form.children[1]));
    };
    for (const auto &space : spaces) collect_local_generics(space, space.program);
    if (overlay) collect_local_generics(active, *overlay);
}
}
