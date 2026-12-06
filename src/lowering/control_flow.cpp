#include "lowering.hpp"

namespace maindo::lowering_detail
{
void Lowering::cleanup(Code &code, std::size_t depth)
{
    for (std::size_t i = code.locals.size(); i > depth; --i)
        effect(code, "md_drop", {code.locals[i - 1]});
}

Value Lowering::sequence(Code &code, Scope scope, const std::vector<Node> &parts, bool top,
                         const Node **result_form)
{
    if (result_form) *result_form = nullptr;
    scope.definitions.clear();
    scope.top_level = top;
    auto depth = code.locals.size();
    std::optional<Value> result;
    for (std::size_t i = 1; i < parts.size() && !code.returned; ++i)
    {
        if (top && (is_command_declaration(head(parts[i])) || head(parts[i]) == "fun" || directive(head(parts[i])))) continue;
        if (!top && discarded_statements.contains(&parts[i])) continue;
        if (result) effect(code, "md_drop", {*result});
        if (result_form) *result_form = &parts[i];
        result = expression(code, scope, parts[i]);
    }
    cleanup(code, depth);
    code.locals.resize(depth, null());
    return result ? *result : constant(code, Nothing{});
}

std::optional<Object> Lowering::literal(const Node &node)
{
    if (node.type == Node::Type::Number)
    {
        if (integer_spelling(node.lexeme))
        {
            const auto value = parse_numeric<std::int64_t>(node.lexeme);
            check(value.has_value(), "integer literal out of range");
            return Int{*value};
        }
        const auto value = parse_numeric<double>(node.lexeme);
        check(value.has_value(), "invalid number literal");
        return Real{*value};
    }
    if (node.type == Node::Type::TypeLiteral && node.annotation) return *node.annotation;
    if (node.type == Node::Type::Char)
    {
        check(!node.lexeme.empty(), "invalid Char syntax");
        const auto rune = utf8::decode(node.lexeme);
        check(rune.valid && rune.size == node.lexeme.size(), "invalid Char syntax");
        return Char{rune.value};
    }
    if (node.type == Node::Type::String) return String{node.lexeme};
    if (symbol(node) == "nothing") return Nothing{};
    if (symbol(node) == "true" || symbol(node) == "false") return Boolean{symbol(node) == "true"};
    return {};
}

Value Lowering::scoped(Code &code, Scope scope, const Node &node)
{
    scope.definitions.clear();
    scope.top_level = false;
    const auto depth = code.locals.size();
    auto value = expression(code, scope, node);
    cleanup(code, depth);
    code.locals.resize(depth, null());
    return value;
}

Value Lowering::branch(Code &code, const Scope &scope, const Node &condition, const Node &then,
                       const Node *otherwise)
{
    if (const auto folded = constant_conditions.find(&condition); folded != constant_conditions.end())
    {
        const auto name = symbol(condition);
        if (!scope.slots.contains(name) && !(scope.defining_environment && environment_types.contains(name)))
        {
            const auto *body = folded->second ? &then : otherwise;
            return body ? scoped(code, scope, *body) : constant(code, Nothing{});
        }
    }
    auto &yes = code.function.add_block();
    auto *no = otherwise ? &code.function.add_block() : nullptr;
    auto &end = code.function.add_block();
    const auto depth = code.locals.size();
    auto test_scope = scope;
    auto test = expression(code, test_scope, condition);
    const bool condition_returned = code.returned;
    auto truthy = boolean(code, test);
    auto &condition_end = *code.block;
    code.block->branch(truthy, yes, no ? *no : end);
    const auto arm = [&](Block &block, const Node &body) {
        code.block = &block;
        code.returned = condition_returned;
        // Each arm binds in its own scope: a name made in one arm does not
        // exist on the other path.
        const auto value = scoped(code, test_scope, body);
        code.block->jump(end);
        return std::pair{value, code.block};
    };
    const auto [yes_value, yes_end] = arm(yes, then);
    const auto [no_value, no_end] = no ? arm(*no, *otherwise)
        : std::pair{constant(code, Nothing{}), &condition_end};
    code.block = &end;
    const auto result = end.phi(yes_value, *yes_end);
    end.add_incoming(result, no_value, *no_end);
    cleanup(code, depth);
    code.locals.resize(depth, null());
    code.returned = condition_returned;
    return result;
}

Value Lowering::catch_raised(Code &code, const Scope &scope, const std::vector<Node> &parts)
{
    const std::string name(symbol(parts[2]));
    check(!name.empty(), "catch binding must be a symbol");
    check_bindable(name);

    auto result = runtime(code, "md_empty_slot");
    auto trace_mark = *call(code, "md_trace_depth", i64(), {});
    auto &caught = code.function.add_block();
    auto &end = code.function.add_block();
    code.function.set_personality(module.declare("__gxx_personality_v0", IRType::integer(32), {}, true));
    auto *outer = std::exchange(code.unwind, &caught);
    const bool entered_returned = code.returned;
    const auto depth = code.locals.size();
    auto body_scope = scope;
    auto value = expression(code, body_scope, parts[1]);
    code.unwind = outer;
    effect(code, "md_assign", {result, value});
    cleanup(code, depth);
    code.locals.resize(depth, null());
    code.block->jump(end);
    const bool body_returned = code.returned;

    code.block = &caught;
    code.returned = entered_returned;
    auto error = runtime(code, "md_catch", {caught.caught_exception(), result, trace_mark});
    code.locals.push_back(error);
    auto handler_scope = scope;
    handler_scope.slots.insert_or_assign(name, error);
    handler_scope.imported_types.erase(name);
    auto recovery = expression(code, handler_scope, parts[3]);
    effect(code, "md_assign", {result, recovery});
    cleanup(code, depth);
    code.locals.resize(depth, null());
    code.block->jump(end);
    code.block = &end;
    code.returned = body_returned && code.returned;
    return result;
}
}
