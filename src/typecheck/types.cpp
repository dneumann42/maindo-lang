#include "checker.hpp"

#include <ranges>

namespace owl::typecheck_detail
{
std::size_t Checker::hash_type(const Type &type)
{
    auto hash = std::hash<std::string>{}(type.name);
    for (const auto &member : type.subclass) hash = hash * 31 + hash_type(member);
    return hash;
}

bool Checker::mentions_closure(const Type &type)
{
    return closure_type(type) || std::ranges::any_of(type.subclass, mentions_closure);
}

bool Checker::subtype(const Type &actual, const Type &expected) const
{
    if (actual == expected) return true;
    if (mentions_closure(actual) || mentions_closure(expected)) return is_subtype(actual, expected, *this);
    auto key = std::pair{actual, expected};
    if (const auto found = subtypes.find(key); found != subtypes.end()) return found->second;
    const auto assumptions = subtype_assumptions();
    const bool result = is_subtype(actual, expected, *this);
    if (assumptions == subtype_assumptions()) subtypes.emplace(std::move(key), result);
    return result;
}

void Checker::require(const Type &given, const Type &expected, const Node &where) const
{
    closure_failure.clear();
    if (subtype(given, expected)) return;
    auto message = "expected " + show(expected) + ", got " + show(given);
    if (!closure_failure.empty()) message += ": " + closure_failure;
    fail(where, std::move(message));
}

// A named type stands for its definition, except a symbol type, which
// is a type of its own.
Type Checker::expand(const Type &type) const
{
    Type result = type;
    for (int depth = 0; depth < 32 && result.subclass.empty() && !is_symbol_type(result, *this); ++depth)
    {
        const auto *definition = named_type(result.name);
        if (!definition) break;
        result = *definition;
    }
    return result;
}

Type Checker::unite(const std::vector<Type> &types) const
{
    std::vector<Type> flat;
    const auto add = [&](const auto &add, const Type &type) -> void {
        if (type.name == "Union") for (const auto &member : type.subclass) add(add, member);
        else if (type != never) flat.push_back(type);
    };
    for (const auto &type : types) add(add, type);
    if (std::ranges::find(flat, object) != flat.end()) return object;
    // Lists, and records with the same fields, merge into one type of
    // their joined members.
    for (std::size_t i = 0; i < flat.size(); ++i)
        for (std::size_t j = i + 1; j < flat.size(); ++j)
        {
            auto &left = flat[i];
            const auto &right = flat[j];
            const bool lists = left.name == "List" && right.name == "List" &&
                left.subclass.size() == 1 && right.subclass.size() == 1;
            const bool records = field_record(left) && field_record(right) &&
                std::ranges::equal(left.subclass, right.subclass, {}, &Type::name, &Type::name);
            if (!lists && !records) continue;
            for (std::size_t k = 0; k < left.subclass.size(); ++k)
            {
                auto &member = lists ? left.subclass[k] : left.subclass[k].subclass.front();
                member = unite({member, lists ? right.subclass[k] : right.subclass[k].subclass.front()});
            }
            flat.erase(flat.begin() + static_cast<std::ptrdiff_t>(j));
            j = i;
        }
    std::vector<Type> kept;
    for (std::size_t i = 0; i < flat.size(); ++i)
    {
        bool subsumed = false;
        for (std::size_t j = 0; j < flat.size() && !subsumed; ++j)
            if (i != j && (flat[i] == flat[j] ? j < i
                           : subtype(flat[i], flat[j]) && (j < i || !subtype(flat[j], flat[i]))))
                subsumed = true;
        if (!subsumed) kept.push_back(flat[i]);
    }
    if (kept.empty()) return never;
    if (kept.size() == 1) return kept.front();
    std::ranges::sort(kept, {}, [](const Type &type) { return type_text(type); });
    return named("Union", std::move(kept));
}

Type Checker::join(const Type &left, const Type &right) const
{
    if (left == right || right == never) return left;
    if (left == never) return right;
    return unite({left, right});
}

// The kind of value every member of a type has, when one kind does.
std::string Checker::kind(const Type &type) const
{
    const auto plain = expand(type);
    const auto &name = plain.name;
    if (is_symbol_type(plain, *this)) return "Symbol";
    if (closure_type(plain) || name == "Function" || name == "Generic" || name == "Callable") return "Callable";
    if (name == "Record" || name == "List" || name == "Type" || is_reference_type(name)) return name;
    for (const auto *builtin : {"Nothing", "Boolean", "Char", "String", "Symbol", "Syntax", "Tuple",
                                "Environment", "Class", "Int", "Real"})
        if (name == builtin) return name;
    if (const auto klass = plain.subclass.empty() ? class_named(name) : nullptr; klass && is_record_class(*klass))
        return "Record";
    return {};
}

bool Checker::disjoint(const Type &left, const Type &right) const
{
    const auto a = kind(left), b = kind(right);
    // Every value of an atomic kind has the same type, so it belongs to
    // a class only if the whole kind does.
    const auto atomic = [](const std::string &kind) {
        return kind == "Nothing" || kind == "Boolean" || kind == "Char" || kind == "String" || kind == "Int" ||
               kind == "Real" || kind == "Syntax" || kind == "Environment" || kind == "Class" || kind == "Tuple";
    };
    if (a.empty() != b.empty()) return atomic(a.empty() ? b : a);
    if (a.empty() || b.empty()) return false;
    if (a == "Symbol" && b == "Symbol")
        return is_symbol_type(left, *this) && is_symbol_type(right, *this) &&
               !subtype(left, right) && !subtype(right, left);
    return a != b;
}

// The values of left that also have type right.
Type Checker::meet(const Type &left, const Type &right) const
{
    if (subtype(left, right)) return left;
    if (subtype(right, left)) return right;
    const auto a = expand(left), b = expand(right);
    if (a.name == "Union") return unite_each(a.subclass, [&](const Type &m) { return meet(m, right); });
    if (b.name == "Union") return unite_each(b.subclass, [&](const Type &m) { return meet(left, m); });
    if (a == number && (b == integer || b == real)) return b;
    if (b == number && (a == integer || a == real)) return a;
    if (disjoint(a, b)) return never;
    return named("Intersection", {left, right});
}

// Whether a type mentions a function type with parameters, which a
// runtime test checks against a function's recorded signature.
bool Checker::tests_signature(const Type &type) const
{
    const auto plain = expand(type);
    if (plain.name == "Function") return !plain.subclass.empty();
    if (plain.name == "Union" || plain.name == "Intersection")
        return std::ranges::any_of(plain.subclass, [&](const Type &member) { return tests_signature(member); });
    return false;
}

// Whether a type includes functions. Static conformance can use the
// function body and argument types. Runtime checks use the recorded
// signature.
bool Checker::holds_functions(const Type &type) const
{
    const auto plain = expand(type);
    if (closure_type(plain) || plain.name == "Function") return true;
    if (plain.name == "Union" || plain.name == "Intersection")
        return std::ranges::any_of(plain.subclass, [&](const Type &member) { return holds_functions(member); });
    return false;
}

// The values of left that do not have type right.
Type Checker::minus(const Type &left, const Type &right) const
{
    if (subtype(left, right)) return holds_functions(left) && tests_signature(right) ? left : never;
    const auto plain = expand(left);
    if (plain.name == "Union") return unite_each(plain.subclass, [&](const Type &m) { return minus(m, right); });
    if (plain == number)
    {
        if (subtype(integer, right)) return minus(real, right);
        if (subtype(real, right)) return integer;
    }
    return left;
}

Type Checker::truthy(const Type &type) const { return minus(type, none); }

Type Checker::falsy(const Type &type) const { return meet(type, falsy_values); }

// The inferred referent type when no type is declared. For example,
// an integer or real gives Number and an empty list gives an
// unparameterized List.
Type Checker::general(const Type &type) const
{
    if (type == integer || type == real) return number;
    if (type == none || type == never) return object;
    if (type.name == "Union" || type.name == "List" || field_record(type))
    {
        Type result = type;
        for (auto &member : result.subclass)
            if (member.name.starts_with('.')) member.subclass.front() = general(member.subclass.front());
            else member = general(member);
        return result.name == "Union" ? unite(result.subclass) : result;
    }
    return type;
}

// The fields required by a record type or class, by name.
std::optional<std::map<std::string, Type>> Checker::fields_of(const Type &type) const
{
    const auto plain = expand(type);
    std::map<std::string, Type> fields;
    if (field_record(plain))
    {
        for (const auto &field : plain.subclass) fields.emplace(field.name.substr(1), field.subclass.front());
        return fields;
    }
    const auto klass = plain.subclass.empty() ? class_named(plain.name) : nullptr;
    if (!klass || !is_record_class(*klass)) return std::nullopt;
    const auto add = [&](const auto &add, const Class &current) -> void {
        if (current.fields)
            for (const auto &field : *current.fields)
                fields.try_emplace(field.name.name, field.annotation.value_or(object));
        for (const auto &base : current.capabilities) add(add, *base);
    };
    add(add, *klass);
    return fields;
}

Type Checker::field_type(const Type &type, std::string_view name, const Node &where) const
{
    if (type == never) return never;
    const auto plain = expand(type);
    const std::string field(name);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return field_type(member, name, where); });
    if (plain.name == "Intersection")
    {
        std::optional<Type> result;
        for (const auto &member : plain.subclass)
            if (const auto fields = fields_of(member); fields && fields->contains(field))
                result = result ? meet(*result, fields->at(field)) : fields->at(field);
        if (result) return *result;
    }
    if (plain.name == "Ref" && plain.subclass.size() == 1) return field_type(plain.subclass.front(), name, where);
    if (plain.name == "Record" && plain.subclass.empty()) return object;
    if (plain.name == "Record" && plain.subclass.size() == 2 && !field_record(plain))
    {
        require(named("Symbol"), plain.subclass[0], where);
        return plain.subclass[1];
    }
    if (const auto fields = fields_of(plain))
    {
        if (const auto found = fields->find(field); found != fields->end()) return found->second;
        fail(where, show(type) + " has no field " + field);
    }
    fail(where, "cannot read field " + field + " of " + show(type) +
         (plain == object ? "; narrow it first with is" : ""));
}

Type Checker::index(const Type &receiver, const Type &key, const Node &node) const
{
    if (receiver == never || key == never) return never;
    const auto plain = expand(receiver);
    if (plain.name == "Union")
        return unite_each(plain.subclass, [&](const Type &member) { return index(member, key, node); });
    if (plain.name == "Ref" && plain.subclass.size() == 1) return index(plain.subclass.front(), key, node);
    if (is_subtype(key, number, *this) && is_subtype(plain, text, *this)) return named("Char");
    if (plain.name == "Record" && plain.subclass.empty()) return object;
    if (plain.name == "Record" && plain.subclass.size() == 2 && !field_record(plain))
    {
        require(key, plain.subclass[0], node);
        return plain.subclass[1];
    }
    if (const auto fields = fields_of(plain))
    {
        std::vector<Type> members;
        for (const auto &[name, type] : *fields) members.push_back(type);
        return unite(members);
    }
    return signature_call(*find_primitive("[]"), {plain, key}, node);
}

// A record literal whose entries are all (pair (symbol "name") value)
// has those fields; any other has the keys and values its entries give it.
// The record command in owl.Core produces that form for a bare
// name : value entry, and passes every other entry through unchanged.
Type Checker::record(const Node &entries, Scope &scope)
{
    if (!is_list_form(entries)) return expression(entries, scope) == never ? never : named("Record");
    std::map<std::string, Type> fields;
    std::vector<Type> keys, values;
    for (const auto &entry : entries.children | std::views::drop(1))
    {
        const auto &key = entry.children.size() == 3 ? entry.children[1] : entry;
        if (head(entry) == "pair" && entry.children.size() == 3 &&
            head(key) == "symbol" && key.children.size() == 2 &&
            key.children[1].type == Node::Type::String)
        {
            keys.push_back(named("Symbol"));
            values.push_back(expression(entry.children[2], scope));
            fields.insert_or_assign(key.children[1].lexeme, values.back());
            if (values.back() != never) note(entry, tuple);
            continue;
        }
        if (pair_form(entry))
        {
            keys.push_back(expression(entry.children[1], scope));
            values.push_back(expression(entry.children[2], scope));
            if (values.back() != never) note(entry, tuple);
            continue;
        }
        values.push_back(expression(entry, scope));
        // An entry that is a pair value supplies its own key and value.
        const bool pair = meet(values.back(), tuple) != never;
        keys.push_back(pair ? object : integer);
        if (pair) values.back() = object;
    }
    if (scope.dead) return never;
    note(entries, named("List", {unite(values)}));
    if (values.empty()) return named("Record");
    if (fields.size() == values.size())
    {
        Type result{"Record", {}};
        for (auto &[name, type] : fields) result.subclass.push_back(field_entry(name, std::move(type)));
        return result;
    }
    return named("Record", {unite(keys), unite(values)});
}

Type Checker::make_struct(const std::vector<Node> &p, Scope &scope)
{
    const auto *declared = definition(p[1]);
    const auto klass = declared ? static_class(*declared) : nullptr;
    expression(p[1], scope);
    if (!klass)
    {
        expression(p[2], scope);
        return scope.dead ? never : object;
    }
    const Type type = named(klass->name);
    const bool literal = head(p[2]) == "$record" && p[2].children.size() == 2;
    auto value = literal ? record(p[2].children[1], scope) : expression(p[2], scope);
    if (scope.dead) return never;
    if (literal) note(p[2], value);
    if (!klass->fields)
    {
        require(value, named("Record"), p[2]);
        return named("Record");
    }
    if (const auto fields = fields_of(value); fields && (field_record(value) || literal))
    {
        const auto declared_fields = *fields_of(type);
        for (const auto &[name, field] : *fields)
        {
            const auto found = declared_fields.find(name);
            if (found == declared_fields.end()) fail(p[2], "undeclared field in class " + std::string(public_nominal_name(klass->name)) + ": " + name);
            require(field, found->second, p[2]);
        }
        for (const auto &[name, field] : declared_fields)
            if (!fields->contains(name)) fail(p[2], "missing field: " + name);
    }
    else require(value, type, p[2]);
    return type;
}
}
