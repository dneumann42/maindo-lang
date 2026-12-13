#include "checker.hpp"

namespace owl::typecheck_detail
{
void Checker::note(const Node &node, const Type &type)
{
    auto [found, added] = recorded.try_emplace(&node, type);
    if (!added) found->second = join(found->second, type);
}

// Check the expression against its declared type, if any. With precise
// set, return the inferred type even when a declared type is available.
Type Checker::expression(const Node &node, Scope &scope, const Type *expected, bool precise)
{
    if (scope.dead) return never;
    struct Locate
    {
        const Node *&located;
        const Node *outer;
        ~Locate() { located = outer; }
    } locate{located, located};
    if (node.offset != UINT32_MAX) located = &node;
    const bool annotated = node.annotation && node.type != Node::Type::TypeLiteral && head(node) != "$bind";
    auto type = infer(node, scope, annotated ? node.annotation.get() : expected);
    if (annotated && !scope.dead)
    {
        require(type, *node.annotation, node);
        if (!precise) type = *node.annotation;
    }
    if (type == never) kill(scope);
    else note(node, type);
    return type;
}

Type Checker::infer(const Node &node, Scope &scope, const Type *expected)
{
    switch (node.type)
    {
    case Node::Type::Number: return integer_spelling(node.lexeme) ? integer : real;
    case Node::Type::Char: return named("Char");
    case Node::Type::String: return text;
    case Node::Type::TypeLiteral:
        if (is_symbol_type(*node.annotation, *this)) return *node.annotation;
        return named("Type", {*node.annotation});
    case Node::Type::Symbol: return name_type(node, scope);
    case Node::Type::List: break;
    }
    auto op = head(node);
    const auto &p = node.children;
    if (p.empty()) return none;
    if (op.empty() && p.front().type == Node::Type::TypeLiteral && p.front().annotation &&
        p.front().annotation->subclass.empty())
        op = public_nominal_name(p.front().annotation->name);
    const auto var = scope.vars.find(op);
    const bool local = var != scope.vars.end() && !var->second.global;
    if (!local)
    {
        // The compiler's own forms take a fixed number of operands.
        static const std::map<std::string_view, std::pair<std::size_t, std::size_t>> forms{
            {"quote", {1, 1}}, {"read", {1, 1}}, {"eval", {1, 2}}, {"$repl-input", {2, 2}},
            {"$repl-module-exports", {1, 1}}, {"$bind", {2, 2}}, {"$set-field", {2, 2}},
            {"$set", {2, 2}}, {"$rebind", {2, 2}}, {"$local", {2, 2}}, {"return", {1, 1}}, {"$if", {2, 3}}, {"$while", {2, 2}}, {"catch-raised", {3, 3}},
            {"move", {1, 1}}, {"ref", {1, 1}}, {"&", {1, 1}}, {"read-ref", {1, 1}}, {"@", {1, 1}},
            {"write-ref", {2, 2}}};
        if (const auto arity = forms.find(op); arity != forms.end() && !definition(p.front()) &&
            (p.size() - 1 < arity->second.first || p.size() - 1 > arity->second.second))
            fail(node, "wrong argument count for " + std::string(op));
        if (op == "lambda" && p.size() < 2) fail(node, "missing procedure body");
        if (op == "quote" || op == "read")
        {
            if (op == "read") require(expression(p[1], scope), text, p[1]);
            return syntax;
        }
        if (op == "register-method" && p.size() == 4)
        {
            require(expression(p[1], scope), named("Class"), p[1]);
            return scope.dead ? never : none;
        }
        if (is_command_declaration(op) || op == "fun" || op == "require" || op == "include" ||
            op == "native-library" || op == "import" || op == "use" || op == "export" || op == "declare-type" ||
            op == "register-typed-method" || op == "register-method")
            return none;
        if (op == "declare-class") return named("Class");
        if (op == "declare-generic") return generic_type;
        if (op == ".")
        {
            if (const auto *found = definition(node)) return definition_type(*found, node);
            if (const auto value = module_value(node)) return *value;
        }
        if (op == "do") return block(node, scope, expected);
        if (op == "$local" && p.size() == 3) return bind_local(p, scope);
        if ((op == "$bind" || op == "$set" || op == "$rebind") && p.size() == 3)
        {
            if (op != "$bind" && head(p[1]) == ".") return set_field(p, scope, op);
            return bind(node, scope, op);
        }
        if (op == "$set-field" && p.size() == 3) return set_field(p, scope);
        if (op == "return" && p.size() == 2)
        {
            auto value = expression(p[1], scope, scope.result);
            if (scope.returns && !scope.dead) scope.returns->push_back(value);
            kill(scope);
            return never;
        }
        if (op == "$while" && p.size() == 3) return loop(node, scope);
        if (op == "$if" && (p.size() == 3 || p.size() == 4)) return choose(node, scope, expected);
        if (op == "lambda" && p.size() >= 2) return lambda(node, scope);
        if (op == "catch-raised" && p.size() == 4) return catch_raised(p, scope);
        if (op == "$repl-module-exports")
        {
            require(expression(p[1], scope), text, p[1]);
            return unite({named("List", {named("List", {text})}), text});
        }
        if (op == "eval" || op == "$repl-input")
        {
            // Evaluated code receives the local bindings; it may assign
            // each only a value of the type the binding's value has.
            for (std::size_t i = 1; i < p.size(); ++i) expression(p[i], scope);
            return scope.dead ? never : object;
        }
        if (op == ":" && node.lexeme == ":" && p.size() == 3)
        {
            // Both sides evaluate, like (pair left right). Bare-name record
            // entries were already rewritten by the record command.
            expression(p[1], scope);
            expression(p[2], scope);
            return tuple;
        }
        if ((op == "move" || op == "&" || op == "ref") && p.size() == 2) return borrow(op, p[1], scope);
        if ((op == "@" || op == "read-ref") && p.size() == 2)
            return referent(expression(p[1], scope), p[1]);
        if (op == "write-ref" && p.size() == 3)
        {
            auto element = referent(expression(p[1], scope), p[1]);
            if (scope.dead) return never;
            require(expression(p[2], scope, &element), element, p[2]);
            return none;
        }
    }
    return call(node, op, local, scope, expected);
}

Type Checker::name_type(const Node &node, Scope &scope)
{
    const auto &name = node.lexeme;
    if (const auto var = scope.vars.find(name); var != scope.vars.end()) return var->second.type;
    if (name == "true" || name == "false") return boolean;
    if (name == "nothing") return none;
    if (const auto *found = definition(node)) return definition_type(*found, node);
    if (const auto *primitive = find_primitive(name)) return primitive_value(*primitive);
    if (const auto value = module_value(node)) return *value;
    fail(node, "unknown name: " + name);
}

Type Checker::definition_type(const Node &form, const Node &where)
{
    if (head(form) == "fun")
        return closure_of(form, 2, owner(form), {}, "(fun " + std::string(symbol(form.children[1])) + ")");
    if (is_command_declaration(head(form)))
        fail(where, "command " + std::string(symbol(form.children[1])) + " is not a value");
    if (!binding_form(form)) fail(where, "unknown definition");
    const auto &value = form.children[2];
    if (head(value) == "declare-generic" || head(value) == "make-generic") return generic_type;
    if (head(value) == "declare-class") return named("Class");
    if (head(value) == "declare-type") return none;
    return read_global(form);
}

Type Checker::block(const Node &node, Scope &scope, const Type *expected)
{
    Block block;
    auto *outer = std::exchange(scope.block, &block);
    Type result = none;
    const auto &p = node.children;
    for (std::size_t i = 1; i < p.size() && !scope.dead; ++i)
        result = expression(p[i], scope, i + 1 == p.size() ? expected : nullptr);
    close_block(scope, block);
    scope.block = outer;
    return scope.dead ? never : result;
}
}
