#include "native_int.hpp"

#include "runtime.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <set>
#include <span>

namespace maindo
{
namespace
{
using namespace llvm_ir;
using IRType = llvm_ir::Type;

constexpr std::array<std::string_view, 5> generics{"+", "-", "*", "%", "//"};
constexpr std::array<std::string_view, 5> primitives{
    "number-add", "number-subtract", "number-multiply", "number-remainder", "number-floor-divide"
};

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

std::string_view head(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front())
                                                                 : std::string_view{};
}

std::optional<IntegerOperator> postfix(std::string_view name)
{
    if (name == "+=") return IntegerOperator::Add;
    if (name == "-=") return IntegerOperator::Subtract;
    if (name == "*=") return IntegerOperator::Multiply;
    return {};
}

std::optional<IntPredicate> comparison(std::string_view name)
{
    if (name == "<") return IntPredicate::Slt;
    if (name == "number-less-or-equal") return IntPredicate::Sle;
    if (name == "=") return IntPredicate::Eq;
    return {};
}

bool integer_annotation(const std::shared_ptr<const ::Type> &type)
{
    return !type || exact_int(type) || *type == ::Type{"Number", {}};
}

using LocalNames = std::set<std::string_view>;

struct Analysis
{
    const IntPlan::Resolve &resolve;
    const IntPlan::Available &available;
    IntPlan plan{};

    bool value(const Node &node, const LocalNames &names)
    {
        if (!integer_annotation(node.annotation)) return false;
        if (node.type == Node::Type::Number)
            return integer_spelling(node.lexeme) && parse_numeric<std::int64_t>(node.lexeme).has_value();
        if (node.type == Node::Type::Symbol) return names.contains(symbol(node));

        const auto op = head(node);
        const auto &parts = node.children;
        if (op.empty() || names.contains(op) || !node.lexeme.empty()) return false;
        if (auto arithmetic = integer_operator(op))
        {
            const bool generic = op == integer_generic(*arithmetic);
            if (parts.size() != 3 ||
                !available(op, generic ? IntegerBinding::Generic : IntegerBinding::Primitive)) return false;
            if (generic) plan.operators |= 1u << static_cast<unsigned>(*arithmetic);
        }
        else if (const auto *target = resolve(op, parts.size() - 1))
            plan.calls.emplace(&node, target);
        else
            return false;
        return std::ranges::all_of(std::span(parts).subspan(1), [&](const Node &arg) {
            return value(arg, names);
        });
    }

    bool condition(const Node &node, const LocalNames &names)
    {
        const auto op = head(node);
        const auto &parts = node.children;
        return !node.annotation && node.lexeme.empty() && parts.size() == 3 &&
               comparison(op) && !names.contains(op) && available(op, IntegerBinding::Primitive) &&
               value(parts[1], names) && value(parts[2], names);
    }

    bool statement(const Node &node, LocalNames &names, bool result)
    {
        const auto op = head(node);
        const auto &parts = node.children;
        if (op == "do")
        {
            if (result ? !integer_annotation(node.annotation) : bool(node.annotation)) return false;
            auto local = names;
            if (result && parts.size() == 1) return false;
            for (std::size_t i = 1; i < parts.size(); ++i)
                if (!statement(parts[i], local, result && i + 1 == parts.size())) return false;
            return true;
        }
        if (op == "return")
            return !node.annotation && parts.size() == 2 && value(parts[1], names);
        if (result) return value(node, names);
        if (node.annotation) return false;
        if (op == ":=")
        {
            // := is a Base command; a redefinition is not plain binding.
            if (parts.size() != 3 || symbol(parts[1]).empty() || names.contains(op) ||
                !available(op, IntegerBinding::Postfix) ||
                !integer_annotation(parts[1].annotation) || !value(parts[2], names))
                return false;
            const auto binding = symbol(parts[1]);
            if (names.contains(binding) ? bool(parts[1].annotation) : !available(binding, IntegerBinding::Primitive))
                return false;
            names.insert(binding);
            return true;
        }
        if (auto arithmetic = postfix(op))
        {
            const auto generic = integer_generic(*arithmetic);
            if (parts.size() != 3 || parts[1].annotation || !names.contains(symbol(parts[1])) ||
                names.contains(op) || names.contains(generic) || !available(op, IntegerBinding::Postfix) ||
                !available(generic, IntegerBinding::Generic) || !value(parts[2], names)) return false;
            plan.operators |= 1u << static_cast<unsigned>(*arithmetic);
            return true;
        }
        if (op == "when" || op == "while")
        {
            auto local = names;
            return parts.size() == 3 && condition(parts[1], names) && statement(parts[2], local, false);
        }
        return value(node, names);
    }
};

using Locals = std::map<std::string_view, Value>;
using Address = llvm_ir::Address;

bool assigns(const Node &node, std::string_view name)
{
    const auto op = head(node);
    if ((op == ":=" || postfix(op)) && symbol(node.children[1]) == name) return true;
    return std::ranges::any_of(node.children, [&](const Node &child) { return assigns(child, name); });
}

struct Emit
{
    const IntPlan &plan;
    const std::function<const Function &(const Function *)> &native;
    Function &function;
    Block *block;
    Block &bailout;
    Address failed;

    void guard(const Value &bad)
    {
        auto &next = function.add_block();
        block->branch(bad, bailout, next);
        block = &next;
    }

    Value value(const Node &node, const Locals &locals)
    {
        if (node.type == Node::Type::Number)
            return Value::signed_int(IRType::integer(64), *parse_numeric<std::int64_t>(node.lexeme));
        if (node.type == Node::Type::Symbol) return locals.at(symbol(node));

        const auto &parts = node.children;
        if (auto callee = plan.calls.find(&node); callee != plan.calls.end())
        {
            std::vector<Value> args;
            for (std::size_t i = 1; i < parts.size(); ++i) args.push_back(value(parts[i], locals));
            args.push_back(failed.pointer());
            const auto result = *block->call(native(callee->second), args);
            guard(block->load(failed));
            return result;
        }
        auto lhs = value(parts[1], locals);
        auto rhs = value(parts[2], locals);
        return arithmetic(*integer_operator(head(node)), lhs, rhs);
    }

    Value arithmetic(IntegerOperator op, const Value &lhs, const Value &rhs)
    {
        if (op == IntegerOperator::Remainder || op == IntegerOperator::FloorDivide)
            return divide(op, lhs, rhs);

        static constexpr std::array ops{IntOp::Add, IntOp::Sub, IntOp::Mul};
        auto [result, overflow] = block->checked_integer(ops[static_cast<unsigned>(op)], lhs, rhs);
        guard(overflow);
        return result;
    }

    Value divide(IntegerOperator op, const Value &lhs, const Value &rhs)
    {
        const auto i64 = IRType::integer(64);
        const auto zero = Value::signed_int(i64, 0);
        const auto one = Value::signed_int(i64, 1);
        guard(block->compare(IntPredicate::Eq, rhs, zero));
        const auto negative_one = block->compare(IntPredicate::Eq, rhs, Value::signed_int(i64, -1));
        if (op == IntegerOperator::Remainder)
        {
            // LLVM's MIN % -1 is undefined. The language returns zero.
            return block->binary(IntOp::SRem, lhs, block->select(negative_one, one, rhs));
        }
        const auto minimum = Value::signed_int(i64, std::numeric_limits<std::int64_t>::min());
        guard(block->binary(IntOp::And, negative_one, block->compare(IntPredicate::Eq, lhs, minimum)));
        const auto quotient = block->binary(IntOp::SDiv, lhs, rhs);
        const auto remainder = block->binary(IntOp::SRem, lhs, rhs);
        const auto nonzero = block->compare(IntPredicate::Ne, remainder, zero);
        const auto different_signs = block->compare(IntPredicate::Slt, block->binary(IntOp::Xor, lhs, rhs), zero);
        const auto round_down = block->binary(IntOp::And, nonzero, different_signs);
        return block->binary(IntOp::Sub, quotient, block->integer_cast(IntCast::ZeroExtend, round_down, i64));
    }

    Value condition(const Node &node, const Locals &locals)
    {
        auto lhs = value(node.children[1], locals);
        auto rhs = value(node.children[2], locals);
        return block->compare(*comparison(head(node)), lhs, rhs);
    }

    void statement(const Node &node, Locals &locals, bool result)
    {
        const auto op = head(node);
        const auto &parts = node.children;
        if (op == "do")
        {
            auto local = locals;
            for (std::size_t i = 1; block && i < parts.size(); ++i)
                statement(parts[i], local, result && i + 1 == parts.size());
            for (auto &[name, current] : locals) current = local.at(name);
        }
        else if (result || op == "return")
        {
            auto returned = value(op == "return" ? parts[1] : node, locals);
            block->ret(returned);
            block = nullptr;
        }
        else if (op == ":=")
            locals.insert_or_assign(symbol(parts[1]), value(parts[2], locals));
        else if (auto operation = postfix(op))
        {
            auto &lhs = locals.at(symbol(parts[1]));
            auto rhs = value(parts[2], locals);
            lhs = arithmetic(*operation, lhs, rhs);
        }
        else if (op == "when")
        {
            auto test = condition(parts[1], locals);
            auto &before = *block;
            auto &yes = function.add_block();
            auto &end = function.add_block();
            before.branch(test, yes, end);
            auto local = locals;
            block = &yes;
            statement(parts[2], local, false);
            if (block)
            {
                block->jump(end);
                for (auto &[name, current] : locals)
                    if (current != local.at(name))
                    {
                        current = end.phi(current, before);
                        end.add_incoming(current, local.at(name), *block);
                    }
            }
            block = &end;
        }
        else if (op == "while")
        {
            auto &before = *block;
            auto &test = function.add_block();
            auto &body = function.add_block();
            auto &end = function.add_block();
            before.jump(test);
            Locals carried;
            for (auto &[name, current] : locals)
                if (assigns(parts[2], name))
                {
                    current = test.phi(current, before);
                    carried.emplace(name, current);
                }
            block = &test;
            auto keep_going = condition(parts[1], locals);
            block->branch(keep_going, body, end);
            auto local = locals;
            block = &body;
            statement(parts[2], local, false);
            if (block)
            {
                block->jump(test);
                for (const auto &[name, phi] : carried) test.add_incoming(phi, local.at(name), *block);
            }
            block = &end;
        }
        else
            value(node, locals);
    }
};
}

std::optional<IntegerOperator> integer_operator(std::string_view name)
{
    for (std::size_t i = 0; i < generics.size(); ++i)
        if (name == generics[i] || name == primitives[i]) return static_cast<IntegerOperator>(i);
    return {};
}

std::string_view integer_generic(IntegerOperator op) { return generics[static_cast<unsigned>(op)]; }
std::string_view integer_primitive(IntegerOperator op) { return primitives[static_cast<unsigned>(op)]; }

bool exact_int(const std::shared_ptr<const ::Type> &type)
{
    return type && *type == ::Type{"Int", {}};
}

std::optional<IntPlan> IntPlan::analyze(const Node &body, const IntPlan::Names &parameters,
                                        const Resolve &resolve, const Available &available)
{
    Analysis analysis{resolve, available};
    LocalNames names(parameters.begin(), parameters.end());
    if (names.size() != parameters.size() || !analysis.statement(body, names, true)) return {};
    return std::move(analysis.plan);
}

void IntPlan::emit(Function &entry, const Node &body, const Names &parameters,
                   const std::function<const Function &(const Function *)> &native) const
{
    auto &start = entry.add_block();
    auto &bailout = entry.add_block();
    auto failed = Address(IRType::integer(1), entry.parameter(parameters.size()));
    bailout.store(Value::boolean(true), failed);
    bailout.ret(Value::signed_int(IRType::integer(64), 0));
    Locals locals;
    for (std::size_t i = 0; i < parameters.size(); ++i) locals.emplace(parameters[i], entry.parameter(i));
    Emit{*this, native, entry, &start, bailout, failed}.statement(body, locals, true);
}
}
