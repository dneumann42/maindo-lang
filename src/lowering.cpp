#include "eval_internal.hpp"

#include "compiler.hpp"
#include "runtime.hpp"
#include "reader.hpp"

#include <map>
#include <sstream>

namespace maindo
{
namespace
{
using llvm_ir::Block;
using llvm_ir::Function;
using llvm_ir::Value;
using IRType = llvm_ir::Type;

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

std::string_view head(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front())
                                                                 : std::string_view{};
}

void check(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Scope;
struct Target
{
    Block &block;
    Value result;
    std::size_t depth;
};

struct Static
{
    Object value;
    std::shared_ptr<const Scope> caller;
};

struct Scope
{
    std::map<std::string, Value, std::less<>> slots;
    std::map<std::string, Static, std::less<>> syntax;
    Target *target = nullptr;
    bool command = false;
};

struct Definition
{
    const Node &body;
    std::vector<std::string> parameters;
};

struct Code
{
    Function &function;
    Block *block;
    std::vector<Value> locals;
    bool returned = false;
};

class Lowering
{
public:
    explicit Lowering(bool enable_eval) : eval_enabled(enable_eval) {}

    std::string compile(const Node &program, const Bindings &bindings)
    {
        register_definitions(program, false);
        static constexpr unsigned char base_source[]{
#include "base.inc"
        };
        static const Node base = Read(std::string_view(
            reinterpret_cast<const char *>(base_source), sizeof(base_source)));
        register_definitions(base, true);
        for (const auto &[name, definition] : bodies)
            procedure(*functions.at(name), definition, {});

        auto &entry = module.declare("maindo_entry", ptr(), {ptr()});
        Code code{entry, &entry.add_block(), {}};
        Scope scope;
        for (std::size_t i = 0; i < bindings.size(); ++i)
            scope.slots.emplace(bindings[i].first, runtime(code, "md_import", {entry.parameter(0), size(i)}));
        auto result = constant(code, Nothing{});
        auto &end = entry.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, program, head(program) == "do");
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        code.block->jump(end);
        end.ret(result);
        return module.str();
    }

private:
    static IRType ptr() { return IRType::pointer(); }
    static IRType i64() { return IRType::integer(64); }
    static Value size(std::size_t n) { return Value::unsigned_int(i64(), n); }
    static Value null() { return Value::null_pointer(); }

    void register_definitions(const Node &program, bool prelude)
    {
        if (head(program) != "do") return;
        for (const auto &form : program.children)
        {
            const auto kind = head(form);
            if (kind != "command" && kind != "fun") continue;
            const auto &parts = form.children;
            check(parts.size() >= 3 && !symbol(parts[1]).empty(), "invalid definition");
            std::string name(symbol(parts[1]));
            if (commands.contains(name) || functions.contains(name))
            {
                if (prelude) continue;
                throw std::runtime_error("duplicate definition: " + name);
            }
            if (!prelude) definitions.items.emplace_back(form);
            auto definition = define(parts, 2);
            if (kind == "command")
                commands.emplace(std::move(name), std::move(definition));
            else
            {
                auto &function = module.declare("maindo.fun." + name, ptr(), {ptr(), ptr()});
                functions.emplace(name, &function);
                bodies.emplace(std::move(name), std::move(definition));
            }
        }
    }

    static Definition define(const std::vector<Node> &parts, std::size_t first)
    {
        check(parts.size() > first, "missing procedure body");
        Definition result{parts.back(), {}};
        for (std::size_t i = first; i + 1 < parts.size(); ++i)
        {
            auto name = symbol(parts[i]);
            check(!name.empty(), "parameter must be a symbol");
            for (const auto &previous : result.parameters)
                check(previous != name, "duplicate parameter");
            result.parameters.emplace_back(name);
        }
        return result;
    }

    std::optional<Value> call(Code &code, std::string_view name, IRType type, std::vector<Value> args)
    {
        std::vector<IRType> types;
        for (const auto &arg : args) types.push_back(arg.type());
        return code.block->call(module.declare(name, type, std::move(types)), args);
    }

    Value runtime(Code &code, std::string_view name, std::vector<Value> args = {})
    {
        return *call(code, name, ptr(), std::move(args));
    }

    void effect(Code &code, std::string_view name, std::vector<Value> args)
    {
        call(code, name, IRType::void_type(), std::move(args));
    }

    Value boolean(Code &code, Value value)
    {
        return *call(code, "md_truth", IRType::integer(1), {value});
    }

    Value constant(Code &code, const Object &value)
    {
        std::ostringstream out;
        encode(out, value);
        auto text = out.str();
        return runtime(code, "md_const", {module.bytes(text), size(text.size())});
    }

    void cleanup(Code &code, std::size_t depth)
    {
        for (std::size_t i = code.locals.size(); i > depth; --i)
            effect(code, "md_drop", {code.locals[i - 1]});
    }

    bool stage_statement(Scope &scope, const Node &node)
    {
        if (!scope.command) return false;
        const auto op = head(node);
        const auto &parts = node.children;
        if (op == ":=" && parts.size() == 3)
        {
            auto name = symbol(parts[1]);
            if (name.empty() || scope.slots.contains(name)) return false;
            if (auto known = stage(scope, parts[2]); known && known->caller)
            {
                scope.syntax.insert_or_assign(std::string(name), std::move(*known));
                return true;
            }
        }
        return false;
    }

    Value sequence(Code &code, Scope scope, const std::vector<Node> &parts, bool top)
    {
        auto depth = code.locals.size();
        auto result = constant(code, Nothing{});
        for (std::size_t i = 1; i < parts.size() && !code.returned; ++i)
        {
            if (top && (head(parts[i]) == "command" || head(parts[i]) == "fun")) continue;
            if (stage_statement(scope, parts[i]))
            {
                if (i + 1 == parts.size())
                {
                    effect(code, "md_drop", {result});
                    result = constant(code, Nothing{});
                }
                continue;
            }
            effect(code, "md_drop", {result});
            result = expression(code, scope, parts[i]);
        }
        cleanup(code, depth);
        code.locals.resize(depth, null());
        return result;
    }

    std::optional<Static> stage(const Scope &scope, const Node &node, unsigned fuel = 32)
    {
        if (fuel == 0) return {};
        --fuel;
        if (scope.slots.contains(symbol(node))) return {};
        if (auto it = scope.syntax.find(symbol(node)); it != scope.syntax.end()) return it->second;
        const auto &parts = node.children;
        const auto op = head(node);
        if (node.type == Node::Type::Number) return Static{Number{std::stod(node.lexeme)}, {}};
        if (node.type == Node::Type::String) return Static{String{node.lexeme}, {}};
        if (symbol(node) == "nothing") return Static{Nothing{}, {}};
        if (symbol(node) == "true" || symbol(node) == "false")
            return Static{Boolean{symbol(node) == "true"}, {}};
        if (op == "quote" && parts.size() == 2)
            return Static{parts[1], scope.command ? std::make_shared<const Scope>(scope) : nullptr};
        if (op == "length" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value) return Static{builtin(op, {value->value}), {}};
        }
        if ((op == "[]" || op == "=") && parts.size() == 3)
        {
            auto lhs = stage(scope, parts[1], fuel);
            auto rhs = stage(scope, parts[2], fuel);
            if (!lhs || !rhs) return {};
            if (op == "=" && (lhs->value.get_if<Node>() || rhs->value.get_if<Node>()))
                return Static{Boolean{lhs->value == rhs->value}, {}};
            return Static{builtin(op, {lhs->value, rhs->value}), lhs->caller};
        }
        if (op == "eval" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value && value->caller)
            {
                if (auto *syntax = value->value.get_if<Node>())
                    return stage(*value->caller, *syntax, fuel);
            }
            return {};
        }
        if (op.empty() || scope.syntax.contains(op) || scope.slots.contains(op))
            return {};
        if (auto command = commands.find(op); command != commands.end())
        {
            Scope local;
            if (!bind_syntax_arguments(local, scope, command->second, parts)) return {};
            if (auto folded = stage_block(local, command->second.body, fuel)) return folded->value;
        }
        else if (auto function = bodies.find(op); function != bodies.end())
        {
            const auto &definition = function->second;
            if (parts.size() != definition.parameters.size() + 1) return {};
            Scope local;
            for (std::size_t i = 0; i < definition.parameters.size(); ++i)
            {
                auto value = stage(scope, parts[i + 1], fuel);
                if (!value) return {};
                local.syntax.emplace(definition.parameters[i], std::move(*value));
            }
            if (auto folded = stage_block(local, definition.body, fuel)) return folded->value;
        }
        return {};
    }

    static bool bind_syntax_arguments(Scope &scope, const Scope &caller,
                                      const Definition &definition, const std::vector<Node> &parts)
    {
        auto context = std::make_shared<const Scope>(caller);
        scope.command = true;
        if (definition.parameters.size() == 1)
        {
            List args;
            for (std::size_t i = 1; i < parts.size(); ++i) args.items.emplace_back(parts[i]);
            scope.syntax.emplace(definition.parameters.front(), Static{std::move(args), context});
        }
        else
        {
            if (parts.size() != definition.parameters.size() + 1) return false;
            for (std::size_t i = 0; i < definition.parameters.size(); ++i)
                scope.syntax.emplace(definition.parameters[i], Static{parts[i + 1], context});
        }
        return true;
    }

    struct Folded
    {
        Static value;
        bool returned = false;
    };

    std::optional<Folded> stage_block(Scope &scope, const Node &node, unsigned fuel)
    {
        if (fuel == 0) return {};
        --fuel;
        const auto op = head(node);
        const auto &parts = node.children;
        const Folded nothing{Static{Nothing{}, {}}};
        if (op == "do")
        {
            std::optional<Folded> result = nothing;
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                result = stage_block(scope, parts[i], fuel);
                if (!result || result->returned) break;
            }
            return result;
        }
        if (op == ":=" && parts.size() == 3 && !symbol(parts[1]).empty())
        {
            auto value = stage(scope, parts[2], fuel);
            if (!value) return {};
            scope.syntax.insert_or_assign(std::string(symbol(parts[1])), std::move(*value));
            return nothing;
        }
        if (op == "return" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value) return Folded{std::move(*value), true};
            return {};
        }
        if (op == "when" && parts.size() == 3)
        {
            auto condition = stage(scope, parts[1], fuel);
            if (!condition) return {};
            if (!truth(condition->value)) return nothing;
            auto branch = scope;
            auto result = stage_block(branch, parts[2], fuel);
            for (auto &[name, value] : scope.syntax)
                value = branch.syntax.at(name);
            return result;
        }
        if (op == "each-syntax" && parts.size() == 4 && !symbol(parts[2]).empty())
        {
            auto value = stage(scope, parts[1], fuel);
            const auto *items = value ? value->value.get_if<List>() : nullptr;
            if (!items || !value->caller) return {};
            const std::string name(symbol(parts[2]));
            for (const auto &item : items->items)
            {
                auto iteration = scope;
                iteration.syntax.insert_or_assign(name, Static{item, value->caller});
                auto result = stage_block(iteration, parts[3], fuel);
                if (!result || result->returned) return result;
                for (auto &[key, binding] : scope.syntax)
                    if (key != name) binding = iteration.syntax.at(key);
            }
            return nothing;
        }
        if (auto value = stage(scope, node, fuel)) return Folded{std::move(*value)};
        return {};
    }

    Value when(Code &code, Scope scope, const Node &condition, const Node &body)
    {
        if (scope.command)
        {
            if (auto known = stage(scope, condition))
            {
                if (!truth(known->value)) return constant(code, Nothing{});
                auto depth = code.locals.size();
                auto value = expression(code, scope, body);
                cleanup(code, depth);
                code.locals.resize(depth, null());
                return value;
            }
        }
        auto result = constant(code, Nothing{});
        auto &yes = code.function.add_block();
        auto &end = code.function.add_block();
        auto test = expression(code, scope, condition);
        const bool condition_returned = code.returned;
        code.block->branch(boolean(code, test), yes, end);
        code.block = &yes;
        auto depth = code.locals.size();
        auto value = expression(code, scope, body);
        effect(code, "md_assign", {result, value});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = condition_returned;
        return result;
    }

    Value expand(Code &code, const Scope &caller, const Definition &definition,
                 const std::vector<Node> &parts)
    {
        check(expansion_depth < 128, "command expansion nesting limit exceeded");
        ++expansion_depth;
        const bool entered_unreachable = code.returned;
        Scope scope;
        check(bind_syntax_arguments(scope, caller, definition, parts), "wrong command argument count");
        auto result = constant(code, Nothing{});
        auto &end = code.function.add_block();
        auto depth = code.locals.size();
        Target target{end, result, depth};
        scope.target = &target;
        auto value = expression(code, scope, definition.body);
        effect(code, "md_assign", {result, value});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = entered_unreachable;
        --expansion_depth;
        return result;
    }

    void procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        auto args = function.parameter(0);
        effect(code, "md_arity", {args, size(definition.parameters.size())});
        auto bind = [&](const auto &names, Value source)
        {
            for (std::size_t i = 0; i < names.size(); ++i)
            {
                auto slot = runtime(code, "md_pop", {source, size(i)});
                scope.slots.insert_or_assign(names[i], slot);
                code.locals.push_back(slot);
            }
        };
        if (!captures.empty())
            bind(captures, function.parameter(1));
        bind(definition.parameters, args);
        effect(code, "md_drop", {args});
        if (!captures.empty()) effect(code, "md_drop", {function.parameter(1)});
        auto result = constant(code, Nothing{});
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, definition.body);
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        code.block->jump(end);
        end.ret(result);
    }

    static bool mentions(const Node &node, std::string_view name)
    {
        if (symbol(node) == name) return true;
        if (head(node) == "quote") return false;
        for (const auto &child : node.children)
            if (mentions(child, name)) return true;
        return false;
    }

    Value closure(Code &code, const Scope &scope, const Definition &definition)
    {
        std::vector<std::string> names;
        for (const auto &[name, slot] : scope.slots)
        {
            if (!mentions(definition.body, name)) continue;
            bool parameter = false;
            for (const auto &argument : definition.parameters)
                if (name == argument) parameter = true;
            if (!parameter) names.push_back(name);
        }
        auto &function = module.declare("maindo.lambda." + std::to_string(next_lambda++), ptr(), {ptr(), ptr()});
        procedure(function, definition, names);
        auto captures = names.empty() ? null() : runtime(code, "md_args");
        for (const auto &name : names)
            effect(code, "md_push", {captures, runtime(code, "md_copy", {scope.slots.at(name)})});
        return runtime(code, "md_closure", {function.address(), captures});
    }

    Value expression(Code &code, Scope &scope, const Node &node, bool top = false)
    {
        if (node.type != Node::Type::List)
        {
            auto name = symbol(node);
            if (auto slot = scope.slots.find(name); slot != scope.slots.end())
                return runtime(code, "md_copy", {slot->second});
            if (auto known = stage(scope, node)) return constant(code, known->value);
            if (auto function = functions.find(name); function != functions.end())
                return runtime(code, "md_closure", {function->second->address(), null()});
            throw std::runtime_error("unknown name: " + node.lexeme);
        }

        const auto &p = node.children;
        const auto op = head(node);
        const auto count = p.empty() ? 0 : p.size() - 1;
        auto arity = [&](std::size_t n) { check(count == n, "wrong argument count for " + std::string(op)); };
        if (p.empty()) return constant(code, List{});
        if (op == "do") return sequence(code, scope, p, top);
        if (op == "quote")
        {
            arity(1);
            return constant(code, p[1]);
        }
        if (op == "read")
        {
            arity(1);
            check(eval_enabled, "dynamic read is disabled");
            return runtime(code, "md_read", {expression(code, scope, p[1])});
        }
        if (op == "eval")
        {
            arity(1);
            if (auto known = stage(scope, p[1]))
            {
                if (known->caller && (known->value.get_if<Node>() || known->value.get_if<List>()))
                {
                    auto caller = *known->caller;
                    return expression(code, caller, syntax_node(known->value));
                }
            }
            check(eval_enabled, "dynamic eval is disabled");
            auto value = expression(code, scope, p[1]);
            auto context = runtime(code, "md_context");
            for (const auto &[name, slot] : scope.slots)
                effect(code, "md_bind", {context, module.bytes(name), slot});
            return runtime(code, "md_eval", {value, context, constant(code, definitions)});
        }
        if (op == ":=")
        {
            arity(2);
            auto name = symbol(p[1]);
            check(!name.empty(), "assignment requires a name");
            if (stage_statement(scope, node)) return constant(code, Nothing{});
            auto value = expression(code, scope, p[2]);
            auto slot = scope.slots.find(name);
            if (slot == scope.slots.end())
            {
                scope.slots.emplace(name, value);
                code.locals.push_back(value);
            }
            else
                effect(code, "md_assign", {slot->second, value});
            return constant(code, Nothing{});
        }
        if (op == "return")
        {
            arity(1);
            auto value = expression(code, scope, p[1]);
            effect(code, "md_assign", {scope.target->result, value});
            cleanup(code, scope.target->depth);
            effect(code, "md_rewind", {scope.target->result});
            code.block->jump(scope.target->block);
            code.block = &code.function.add_block();
            code.returned = true;
            return constant(code, Nothing{});
        }
        if (op == "when")
        {
            arity(2);
            return when(code, scope, p[1], p[2]);
        }
        if (op == "while")
        {
            arity(2);
            auto &test = code.function.add_block();
            auto &body = code.function.add_block();
            auto &end = code.function.add_block();
            code.block->jump(test);
            code.block = &test;
            auto depth = code.locals.size();
            auto test_scope = scope;
            auto condition = expression(code, test_scope, p[1]);
            const bool condition_returned = code.returned;
            cleanup(code, depth);
            code.locals.resize(depth, null());
            code.block->branch(boolean(code, condition), body, end);
            code.block = &body;
            auto body_scope = scope;
            auto value = expression(code, body_scope, p[2]);
            effect(code, "md_drop", {value});
            cleanup(code, depth);
            code.locals.resize(depth, null());
            code.block->jump(test);
            code.block = &end;
            code.returned = condition_returned;
            return constant(code, Nothing{});
        }
        if (op == "each-syntax")
        {
            arity(3);
            const auto name = symbol(p[2]);
            const auto items = stage(scope, p[1]);
            const auto *list = items ? items->value.get_if<List>() : nullptr;
            check(scope.command && !name.empty() && list && items->caller,
                  "each-syntax requires a command syntax list and a binding name");
            for (const auto &item : list->items)
            {
                auto iteration = scope;
                iteration.slots.erase(std::string(name));
                iteration.syntax.insert_or_assign(std::string(name), Static{item, items->caller});
                const auto depth = code.locals.size();
                const auto value = expression(code, iteration, p[3]);
                effect(code, "md_drop", {value});
                cleanup(code, depth);
                code.locals.resize(depth, null());
                if (code.returned) break;
            }
            return constant(code, Nothing{});
        }
        if (op == "lambda") return closure(code, scope, define(p, 1));
        if (op == "move" || op == "read-ref" || op == "write-ref")
        {
            arity(op == "write-ref" ? 2 : 1);
            auto slot = scope.slots.find(symbol(p[1]));
            if (op == "move")
            {
                check(slot != scope.slots.end(), "move requires a binding");
                return runtime(code, "md_move", {slot->second});
            }
            const bool temporary = slot == scope.slots.end();
            auto ref = temporary ? expression(code, scope, p[1]) : slot->second;
            auto value = constant(code, Nothing{});
            if (op == "read-ref")
            {
                effect(code, "md_drop", {value});
                value = runtime(code, "md_read_ref", {ref});
            }
            else
            {
                auto next = expression(code, scope, p[2]);
                effect(code, "md_write_ref", {ref, next});
            }
            if (temporary) effect(code, "md_drop", {ref});
            return value;
        }
        if (op == "fun" || op == "command")
            throw std::runtime_error("definitions belong at program scope");
        if (auto command = commands.find(op); command != commands.end())
            return expand(code, scope, command->second, p);

        if (!scope.syntax.empty())
            if (auto known = stage(scope, node)) return constant(code, known->value);

        static const std::map<std::string_view, int> primitives{
            {"list", -1}, {"to-text", 1}, {"join-text", 2}, {"write", 1}, {"read-line", 0},
            {"number", 1}, {"byte", 1}, {"fail", 1}, {"=", 2}, {"shared", 1}, {"unique", 1}, {"weak", 1},
            {"lock", 1}, {"length", 1}, {"append", 2}, {"record", 1}, {"::", 2}, {".", 2},
            {"[]", 2}, {"+", 2}, {"-", 2}, {"*", 2}, {"/", 2}, {"<", 2}
        };
        auto args = runtime(code, "md_args");
        if (auto primitive = primitives.find(op); primitive != primitives.end())
        {
            if (primitive->second >= 0) arity(static_cast<std::size_t>(primitive->second));
            for (std::size_t i = 1; i < p.size(); ++i)
            {
                auto arg = ((op == "." && i == 2) || (op == "::" && i == 1 && !symbol(p[i]).empty()))
                    ? constant(code, Symbol{p[i].lexeme}) : expression(code, scope, p[i]);
                effect(code, "md_push", {args, arg});
            }
            return runtime(code, "md_builtin", {module.bytes(op == "." ? "[]" : op), args});
        }
        if (auto function = functions.find(op); function != functions.end() && !scope.slots.contains(op))
        {
            for (std::size_t i = 1; i < p.size(); ++i)
                effect(code, "md_push", {args, expression(code, scope, p[i])});
            return *code.block->call(*function->second, {args, null()});
        }

        auto callable = null();
        if (head(p.front()) == "." && p.front().children.size() == 3)
        {
            const auto &member = p.front().children;
            auto receiver = expression(code, scope, member[1]);
            auto lookup = runtime(code, "md_args");
            effect(code, "md_push", {lookup, runtime(code, "md_copy", {receiver})});
            effect(code, "md_push", {lookup, constant(code, Symbol{member[2].lexeme})});
            callable = runtime(code, "md_builtin", {module.bytes("[]"), lookup});
            effect(code, "md_push", {args, receiver});
        }
        else
            callable = expression(code, scope, p.front());
        for (std::size_t i = 1; i < p.size(); ++i)
            effect(code, "md_push", {args, expression(code, scope, p[i])});
        return runtime(code, "md_invoke", {callable, args});
    }

    llvm_ir::Module module;
    bool eval_enabled;
    List definitions;
    std::map<std::string, Definition, std::less<>> commands;
    std::map<std::string, Function *, std::less<>> functions;
    std::map<std::string, Definition, std::less<>> bodies;
    std::size_t expansion_depth = 0;
    std::size_t next_lambda = 0;
};
}

std::string compile_ir(const Node &program, bool enable_eval)
{
    return compile_ir(program, enable_eval, {});
}

std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings)
{
    return Lowering(enable_eval).compile(program, bindings);
}
}
