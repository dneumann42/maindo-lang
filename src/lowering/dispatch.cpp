#include "lowering.hpp"
#include "../ui/layout.hpp"

namespace maindo::lowering_detail
{
bool Lowering::generic_entry(const Entry &entry)
{
    const auto &form = *entry.form;
    return entry.is_value() && form.children.size() == 3 && head(form.children[2]) == "declare-generic";
}

std::optional<GenericBinding> Lowering::generic_binding(const Scope &scope, const Node &callee,
                                                        const Entry *entry)
{
    if (entry)
    {
        if (generic_entry(*entry)) return GenericBinding{entry->space, entry->name};
        return {};
    }
    if (symbol(callee).empty() || !scope.slots.contains(symbol(callee))) return {};
    GenericBinding key{scope.space, symbol(callee)};
    if (generic_bindings.contains(key)) return key;
    return {};
}

Value Lowering::cached_generic_call(Code &code, Scope &scope, const std::vector<Node> &parts, Value callable)
{
    const auto count = parts.size() - 1;
    const auto storage = code.block->entry_slots(ptr(), count);
    for (std::size_t i = 0; i < count; ++i)
    {
        // Lowering an argument can move code.block, so read it afterwards.
        auto value = expression(code, scope, parts[i + 1]);
        code.block->store(value, code.block->offset(storage, size(i)));
    }
    const auto cell = module.pointer_global("maindo.resolution." + std::to_string(next_resolution_cell++));
    const auto target = runtime(code, "md_resolution_target", {cell, callable, storage.pointer(), size(count)});

    auto &direct = code.function.add_block();
    auto &regular = code.function.add_block();
    auto &done = code.function.add_block();
    code.block->branch(code.block->compare(llvm_ir::IntPredicate::Ne, target, null()), direct, regular);

    // The method receives the arguments in place, as a direct function call does.
    code.block = &direct;
    effect(code, "md_drop", {callable});
    trace_site(code);
    const auto address = code.block->pointer_cast(storage.pointer(), i64());
    const auto args = code.block->pointer_cast(
        code.block->binary(llvm_ir::IntOp::Or, address, size(value_abi::arguments_tag)), ptr());
    const auto direct_result = emit_call_pointer(code, target, {args, null()});
    auto &direct_end = *code.block;
    direct_end.jump(done);

    code.block = &regular;
    const auto list = runtime(code, "md_args");
    for (std::size_t i = 0; i < count; ++i)
        effect(code, "md_push", {list, code.block->load(code.block->offset(storage, size(i)))});
    const auto regular_result = runtime(code, "md_invoke", {callable, list});
    auto &regular_end = *code.block;
    regular_end.jump(done);

    code.block = &done;
    const auto result = done.phi(direct_result, direct_end);
    done.add_incoming(result, regular_result, regular_end);
    return result;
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
