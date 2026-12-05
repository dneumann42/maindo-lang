#include "checker.hpp"

#include "../ffi.hpp"

namespace maindo::typecheck_detail
{
namespace
{
// A primitive's signature is written in the language's own type notation:
// alternatives separated by ';', each "Parameters... -> Result". Lowercase
// names are type variables.
class SignatureReader
{
public:
    explicit SignatureReader(std::string_view text) : text(text) {}

    std::vector<Type> alternatives()
    {
        std::vector<Type> result;
        while (skip(), at < text.size())
        {
            result.push_back(function(sequence(';')));
            if (at < text.size()) ++at;
        }
        return result;
    }

private:
    std::string_view text;
    std::size_t at = 0;

    void skip()
    {
        while (at < text.size() && text[at] == ' ') ++at;
    }

    std::vector<Type> sequence(char end)
    {
        std::vector<Type> terms;
        while (skip(), at < text.size() && text[at] != end) terms.push_back(term());
        return terms;
    }

    static Type function(std::vector<Type> terms)
    {
        Type result{"Function", {}};
        for (auto &term : terms)
            if (term.name != "->") result.subclass.push_back(std::move(term));
        return result;
    }

    Type term()
    {
        if (text[at] != '(')
        {
            const auto start = at;
            while (at < text.size() && text[at] != ' ' && text[at] != ')' && text[at] != ';') ++at;
            return named(std::string(text.substr(start, at - start)));
        }
        ++at;
        auto terms = sequence(')');
        ++at;
        if (std::ranges::any_of(terms, [](const Type &term) { return term.name == "->"; }))
            return function(std::move(terms));
        auto constructor = std::move(terms.front().name);
        terms.erase(terms.begin());
        if (constructor == "|") return named("Union", std::move(terms));
        if (constructor == "&") return named("Intersection", std::move(terms));
        if (constructor == "Record" && !terms.empty() && terms.front().name.starts_with('.'))
        {
            Type record{"Record", {}};
            for (std::size_t i = 0; i + 1 < terms.size(); i += 2)
                record.subclass.push_back(field_entry(terms[i].name.substr(1), std::move(terms[i + 1])));
            return record;
        }
        return named(std::move(constructor), std::move(terms));
    }
};

bool type_variable(const Type &type)
{
    return type.subclass.empty() && !type.name.empty() && type.name.front() >= 'a' && type.name.front() <= 'z';
}

bool mentions_variable(const Type &type)
{
    return type_variable(type) || std::ranges::any_of(type.subclass, mentions_variable);
}

const std::vector<Type> &primitive_signature(const Primitive &primitive)
{
    static const auto parsed = [] {
        std::map<std::string_view, std::vector<Type>> signatures;
        for (const auto &entry : primitives())
            signatures.emplace(entry.name, SignatureReader(entry.type).alternatives());
        return signatures;
    }();
    return parsed.at(primitive.name);
}
}

Type Checker::primitive_value(const Primitive &primitive)
{
    const auto &alternatives = primitive_signature(primitive);
    if (alternatives.size() == 1 && !mentions_variable(alternatives.front())) return alternatives.front();
    return callable;
}

// The type of the value a definition form gives its name.
bool Checker::match(const Type &pattern, const Type &actual, std::map<std::string, Type> &bound) const
{
    if (type_variable(pattern))
    {
        const auto [found, added] = bound.try_emplace(pattern.name, actual);
        if (added || subtype(actual, found->second)) return true;
        if (!subtype(found->second, actual)) return false;
        found->second = actual;
        return true;
    }
    if (!mentions_variable(pattern)) return subtype(actual, pattern);
    if (actual == never) return true;
    const auto plain = expand(actual);
    if (plain.name != pattern.name) return false;
    if (plain.subclass.empty())
    {
        for (const auto &parameter : pattern.subclass)
            if (type_variable(parameter)) bound.try_emplace(parameter.name, object);
        return true;
    }
    if (plain.subclass.size() != pattern.subclass.size()) return false;
    for (std::size_t i = 0; i < plain.subclass.size(); ++i)
        if (!match(pattern.subclass[i], plain.subclass[i], bound)) return false;
    return true;
}

Type Checker::substitute(const Type &pattern, const std::map<std::string, Type> &bound) const
{
    if (type_variable(pattern))
    {
        const auto found = bound.find(pattern.name);
        return found == bound.end() ? object : found->second;
    }
    Type result{pattern.name, {}};
    for (const auto &parameter : pattern.subclass) result.subclass.push_back(substitute(parameter, bound));
    return result.name == "Union" ? unite(result.subclass) : result;
}

Type Checker::signature_call(const Primitive &primitive, const std::vector<Type> &args, const Node &node) const
{
    const auto &alternatives = primitive_signature(primitive);
    Type result = never;
    for (const auto &tuple : cases(args))
    {
        bool matched = false;
        for (const auto &alternative : alternatives)
        {
            if (alternative.subclass.size() != tuple.size() + 1) continue;
            std::map<std::string, Type> bound;
            bool all = true;
            for (std::size_t i = 0; i < tuple.size() && all; ++i) all = match(alternative.subclass[i], tuple[i], bound);
            if (!all) continue;
            result = join(result, substitute(alternative.subclass.back(), bound));
            matched = true;
            break;
        }
        if (!matched)
        {
            std::string expected;
            for (const auto &alternative : alternatives)
            {
                Type parameters = alternative;
                parameters.subclass.pop_back();
                expected += (expected.empty() ? "" : " or ") + arguments_text(parameters.subclass);
            }
            fail(node, std::string(primitive.name) + " expects " + expected + ", got " + arguments_text(tuple));
        }
    }
    return result;
}

Type Checker::primitive_call(const Primitive &primitive, const Node &node, Scope &scope, const Type *expected)
{
    const auto &p = node.children;
    const std::string_view op = primitive.name;
    if (primitive.arity >= 0 && p.size() != static_cast<std::size_t>(primitive.arity) + 1)
        fail(node, "wrong argument count for " + std::string(op));
    if (op == "ffi-call")
    {
        if (p.size() < 4) fail(node, "ffi-call expects a library, a symbol, a signature and arguments");
        for (std::size_t i = 1; i <= 3; ++i)
            if (p[i].type != Node::Type::String)
                fail(node, "ffi-call needs its library, symbol and signature as literal text");
        const auto signature = ffi::parse(p[3].lexeme);
        if (!signature) fail(node, "invalid foreign signature: " + p[3].lexeme);
        if (p.size() - 4 != signature->arguments.size())
            fail(node, "wrong argument count for foreign signature " + p[3].lexeme);
        for (std::size_t i = 0; i < signature->arguments.size(); ++i)
        {
            const auto kind = signature->arguments[i];
            const auto argument = expression(p[4 + i], scope);
            if (scope.dead) return never;
            require(argument, ffi::accepts_text(kind) ? text : number, p[4 + i]);
        }
        if (signature->result == ffi::Kind::Void) return none;
        if (signature->result == ffi::Kind::Borrowed || signature->result == ffi::Kind::Owned)
            return named("Union", {text, none});
        return number;
    }
    if (op == "class-of")
    {
        auto probe = scope;
        probe.unevaluated = true;
        probe.block = nullptr;
        probe.returns = nullptr;
        probe.result = nullptr;
        probe.trace = nullptr;
        note(p[1], expression(p[1], probe));
        return named("Class");
    }
    if (op == "as" || op == "unsafe-as")
    {
        const auto actual = expression(p[1], scope);
        if (scope.dead) return never;
        Type target;
        if (is_type_node(p[2])) target = *p[2].annotation;
        else
        {
            const auto descriptor = expression(p[2], scope);
            if (scope.dead) return never;
            require(descriptor, named("Type"), p[2]);
            if (descriptor.name == "Type" && descriptor.subclass.size() == 1)
                target = descriptor.subclass.front();
            else if (op == "unsafe-as") return object;
            else fail(p[2], "as requires a statically known target type");
        }
        if (op == "as" && !subtype(actual, target) &&
            !((target == integer || target == real) && subtype(actual, number)))
            fail(node, "as: cannot safely cast " + show(actual) + " to " + show(target) +
                       "; use unsafe-as for a runtime cast");
        return target;
    }
    if (op == "is" || op == "check-type")
    {
        expression(p[1], scope);
        if (!is_type_node(p[2])) require(expression(p[2], scope), named("Type"), p[2]);
        if (scope.dead) return never;
        if (op == "is") return boolean;
        return is_type_node(p[2]) ? *p[2].annotation : object;
    }
    if (op == "declare-type" || op == "register-typed-method" || op == "register-method") return none;
    if (op == "declare-class") return named("Class");
    if (op == "declare-generic") return generic_type;
    if (op == "make-struct") return make_struct(p, scope);
    if (op == "record") return record(p[1], scope);
    if (op == "&+" || op == "&^")
    {
        const auto *name = op == "&+" ? "SharedRef" : "UniqueRef";
        const Type *element = expected && expected->name == name && expected->subclass.size() == 1
            ? &expected->subclass.front() : nullptr;
        auto value = expression(p[1], scope, element);
        if (scope.dead) return never;
        if (!element) return named(name, {general(value)});
        require(value, *element, p[1]);
        return *expected;
    }
    std::vector<Type> args;
    for (std::size_t i = 1; i < p.size() && !(op == "." && i == 2); ++i) args.push_back(expression(p[i], scope));
    if (scope.dead) return never;
    if (op == "list")
    {
        // Items of a list a declared type expects report their own mismatch.
        if (expected && expected->name == "List" && expected->subclass.size() == 1)
            for (std::size_t i = 0; i < args.size(); ++i) require(args[i], expected->subclass.front(), p[i + 1]);
        return named("List", {unite(args)});
    }
    if (op == ".") return field_type(args[0], symbol(p[2]), node);
    if (op == "[]") return index(args[0], args[1], node);
    return signature_call(primitive, args, node);
}
}
