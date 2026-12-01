#include "eval_internal.hpp"
#include "typecheck.hpp"
#include "diagnostics.hpp"
#include "primitives.hpp"
#include "runtime.hpp"

#include <map>
#include <ranges>
#include <set>
#include <unordered_map>

namespace maindo
{
namespace
{
Type named(std::string name, std::vector<Type> parameters = {})
{
    return {std::move(name), std::move(parameters)};
}

const Type object = named("Object");
const Type never = named("Never");
const Type none = named("Nothing");
const Type boolean = named("Boolean");
const Type integer = named("Int");
const Type real = named("Real");
const Type number = named("Number");
const Type text = named("String");
const Type syntax = named("Syntax");
const Type callable = named("Callable");
const Type generic_type = named("Generic");
const Type tuple = named("Tuple");
const Type falsy_values = named("Union", {none, boolean});

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

// A call's head. A primitive reached as maindo.Core.name checks as itself.
std::string_view head(const Node &node)
{
    if (const auto name = core_member(node); !name.empty() && find_primitive(name)) return name;
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front()) : "";
}

std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::Symbol) return node.lexeme;
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return {};
}

bool pair_form(const Node &node)
{
    return node.type == Node::Type::List && node.lexeme == "=" && node.children.size() == 3;
}

// A closure type names one function value whose code the checker knows.
bool closure_type(const Type &type)
{
    return type.name.starts_with("$fn");
}

// A record type that lists its fields, as (Record .name String .age Int).
bool field_record(const Type &type)
{
    return type.name == "Record" && !type.subclass.empty() && type.subclass.front().name.starts_with('.');
}

Type field_entry(std::string_view name, Type type)
{
    return named("." + std::string(name), {std::move(type)});
}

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

// A definition parameter: a name, optionally typed and defaulted. The last
// may be written name... to receive the remaining arguments as a list; its
// type is then the type of each of those arguments.
struct Parameter
{
    std::string label;
    std::shared_ptr<const Type> annotation;
    const Node *fallback = nullptr;
    bool rest = false;
};

std::vector<Parameter> read_parameters(const std::vector<Node> &parts, std::size_t first)
{
    std::vector<Parameter> result;
    for (std::size_t i = first; i + 1 < parts.size(); ++i)
    {
        const auto &parameter = parts[i];
        const bool optional = pair_form(parameter);
        const auto &binding = optional ? parameter.children[1] : parameter;
        Parameter read{std::string(symbol(binding)), binding.annotation, optional ? &parameter.children[2] : nullptr};
        if (!read.annotation && i + 2 < parts.size() && is_type_node(parts[i + 1]))
            read.annotation = parts[++i].annotation;
        if (read.label.size() > 3 && read.label.ends_with("..."))
        {
            read.label.resize(read.label.size() - 3);
            read.rest = true;
        }
        result.push_back(std::move(read));
    }
    return result;
}

struct Branches;

// A local binding as the checker sees it at one point of the program: the
// type it can hold there, its declared type, and the write constraints
// imposed by possible live borrows and active type guards.
struct Var
{
    Type type;
    std::shared_ptr<const Type> annotation{};
    bool global = false;
    std::vector<Type> borrows{};
    std::map<const Node *, Type> guards{};
    // Whether a branch has found the value true (1) or false (-1).
    int truth = 0;
    // What the value bound here says about other bindings while nothing changes.
    std::shared_ptr<const Branches> facts{};
    std::uint64_t facts_version = 0;
};

using Vars = std::map<std::string, Var, std::less<>>;

// The names a block introduces, with the bindings they shadow.
using Block = std::vector<std::pair<std::string, std::optional<Var>>>;

struct Scope
{
    Vars vars;
    bool dead = false;
    bool unevaluated = false;
    std::uint64_t version = 0;
    Block *block = nullptr;
    std::vector<Type> *returns = nullptr;
    const Type *result = nullptr;
    // Every type a binding takes while a try body runs.
    std::map<std::string, Type> *trace = nullptr;
};

// The scopes in which a condition was true and false.
struct Branches
{
    Scope yes;
    Scope no;
    Type type;
};

// A function value whose code the checker knows: a lambda with the types
// of the bindings it captured, or a named function.
struct Closure
{
    const Node *definition = nullptr;
    std::size_t first = 0;
    std::size_t module = 0;
    Vars captured;
    std::string label;
};

struct Module
{
    TypeModule source;
    enum State { Unchecked, Checking, Checked } state = Unchecked;
    // Module bindings that some function body assigns.
    std::set<std::string, std::less<>> assigned_in_functions{};
    Vars environment_globals{};
};

// A module binding's declared type: its annotation, or the union of every
// value the program assigns to it.
struct Global
{
    Type declared = never;
    std::shared_ptr<const Type> annotation;
    bool read = false;
};

struct StaticMethod
{
    std::vector<Type> types;
    const Node *lambda;
    std::size_t module;
    bool class_method = false;
};

// The checker's view of a generic: its declaration and every method the
// program registers for it.
struct StaticGeneric
{
    GenericRef generic;
    std::vector<StaticMethod> methods;
};

struct Frame
{
    std::string key;
    Type assumption = never;
    bool recursive = false;
    std::size_t lowest;
};

struct Failure : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

class Checker final : TypeScope
{
public:
    Checker(const std::vector<TypeModule> &sources, RecordExpressionType record) : record_type(std::move(record))
    {
        for (const auto &source : sources) modules.push_back({source});
    }

    void run()
    {
        for (std::size_t m = 0; m < modules.size(); ++m) index_module(m);
        for (std::size_t m = 0; m < modules.size(); ++m) collect_methods(m);
        for (int pass = 0;; ++pass)
        {
            restart = false;
            memo.clear();
            subtypes.clear();
            recorded.clear();
            for (auto &module : modules)
            {
                module.state = Module::Unchecked;
                module.environment_globals.clear();
            }
            for (std::size_t m = 0; m < modules.size(); ++m) check_module(m);
            if (!restart) break;
            if (pass == 4)
                throw std::runtime_error("the types of module bindings do not settle; annotate the bindings functions assign");
        }
        if (!record_type) return;
        for (const auto &[node, type] : recorded) record_type(*node, type);
        // A function's own node records its type: declared parameter types,
        // or Object, and the results its body produces.
        for (const auto &[definition, result] : results)
        {
            Type function{"Function", {}};
            const auto first = head(*definition) == "fun" ? 2 : 1;
            for (const auto &parameter : parameters(*definition, first))
                function.subclass.push_back(parameter.annotation ? *parameter.annotation : object);
            function.subclass.push_back(result);
            record_type(*definition, function);
        }
    }

    std::string describe_definition(const Node &form)
    {
        const Switch in(*this, owner(form));
        if (head(form) == "fun")
        {
            Type signature{"Function", {}};
            const auto &params = parameters(form, 2);
            for (const auto &param : params)
                signature.subclass.push_back(param.annotation ? *param.annotation : object);
            const auto inferred = results.find(&form);
            const auto &declared = form.children.back().annotation;
            signature.subclass.push_back(declared ? *declared : inferred != results.end() &&
                std::ranges::all_of(params, [](const Parameter &param) { return bool(param.annotation); })
                    ? inferred->second : object);
            return show(signature, true);
        }
        if (const auto *operation = generic(form.children[1]); operation && operation->generic->signature)
            return show(*operation->generic->signature, true);
        return show(definition_type(form, form), true);
    }

private:
    RecordExpressionType record_type;
    std::vector<Module> modules;
    mutable std::size_t current = 0;
    const EvalTypeScope *procedure_scope = nullptr;
    const SourceText *procedure_document = nullptr;
    std::size_t procedure_module = 0;
    std::map<const Node *, std::size_t> module_of;
    std::map<std::pair<std::size_t, std::string>, Global> globals;
    std::map<std::string, const Node *, std::less<>> global_types;
    std::map<std::string, const Node *, std::less<>> global_classes;
    std::map<std::string, const Node *, std::less<>> field_classes;
    mutable std::map<const Node *, StaticGeneric> generics;
    mutable std::map<const Node *, ClassRef> classes;
    std::map<const Node *, std::vector<Parameter>> parameter_cache;
    std::vector<Closure> closures{Closure{}};
    std::map<std::string, std::size_t> closure_ids;
    std::map<std::string, Type> memo;
    std::vector<Frame> frames;
    std::map<const Node *, Type> recorded;
    std::map<const Node *, Type> results;
    std::map<const Node *, std::set<std::string>> mentioned;
    bool restart = false;
    // Methods of classes built while the program runs, checked for any arguments.
    std::vector<std::pair<const Node *, std::size_t>> dynamic_methods;
    mutable std::string closure_failure;

    // ---------------------------------------------------------------- errors

    // The innermost expression being checked that has a source position.
    mutable const Node *located = nullptr;

    [[noreturn]] void fail(const Node &node, std::string message) const
    {
        const auto *source = current == procedure_module && procedure_document
            ? procedure_document : modules[current].source.source;
        const auto *where = node.offset != UINT32_MAX ? &node : located;
        if (source && !source->name.empty() && where && where->offset <= source->text.size())
            throw Diagnostic(std::move(message), source_trace(*source, where->offset, "type check"));
        throw Failure(std::move(message));
    }

    std::string show(const Type &type, bool summarize_closures = false) const
    {
        if (closure_type(type)) return summarize_closures ? "Callable" : closures[std::stoul(type.name.substr(3))].label;
        if (type.subclass.empty()) return std::string(public_nominal_name(type.name));
        if (field_record(type))
        {
            std::string result = "(Record";
            for (const auto &field : type.subclass)
                result += " " + field.name.substr(1) + " " + show(field.subclass.front(), summarize_closures);
            return result + ")";
        }
        Type shown = type;
        for (auto &parameter : shown.subclass) parameter = named(show(parameter, summarize_closures));
        return type_text(shown);
    }

    struct Switch
    {
        const Checker &checker;
        std::size_t previous;
        Switch(const Checker &checker, std::size_t module) : checker(checker), previous(checker.current)
        {
            checker.current = module;
        }
        ~Switch() { checker.current = previous; }
    };

    // ----------------------------------------------------------- resolution

    const Node *definition(const Node &callee) const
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
    std::optional<Type> module_value(const Node &node)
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

    const Node *definition(std::string_view name) const
    {
        return definition(Node{Node::Type::Symbol, std::string(name), {}});
    }

    // Whether a definition belongs to the module being checked: an eval
    // program shares the module it runs in.
    bool own(const Node &form) const
    {
        const auto m = owner(form);
        return m == current || (modules[m].source.space && modules[m].source.space == modules[current].source.space);
    }

    std::size_t owner(const Node &form) const
    {
        const auto found = module_of.find(&form);
        return found == module_of.end() ? current : found->second;
    }

    static bool binding_form(const Node &form)
    {
        return head(form) == "$bind" && form.children.size() == 3 && !symbol(form.children[1]).empty();
    }

    static const Node *type_declaration(const Node &binding)
    {
        if (!binding_form(binding)) return nullptr;
        const auto &form = binding.children[2];
        if (head(form) != "declare-type" || form.children.size() != 3 ||
            !is_type_node(form.children[1]) || !is_type_node(form.children[2])) return nullptr;
        return &form;
    }

    const Node *declaration(std::string_view prefix, std::string_view name,
                            const std::map<std::string, const Node *, std::less<>> &fallback) const
    {
        if (public_nominal_name(name) == name)
            if (const auto *found = definition(std::string(prefix) + std::string(name))) return found;
        const auto global = fallback.find(name);
        return global == fallback.end() ? nullptr : global->second;
    }

    const Type *named_type(std::string_view name) const override
    {
        const auto *binding = declaration("$type-", name, global_types);
        const auto *form = binding ? type_declaration(*binding) : nullptr;
        return form ? form->children[2].annotation.get() : nullptr;
    }

    ClassRef declared_class(std::string_view name) const override
    {
        const auto *binding = declaration("$class-", name, global_classes);
        return binding && binding_form(*binding) && head(binding->children[2]) == "declare-class"
            ? static_class(*binding) : nullptr;
    }

    ClassRef nominal_class(std::string_view name) const override
    {
        const auto found = field_classes.find(name);
        return found == field_classes.end() ? builtin_class(name) : static_class(*found->second);
    }

    bool closure_subtype(const Type &actual, const Type &expected) const override
    {
        return const_cast<Checker *>(this)->closure_conforms(actual, expected);
    }

    // The class ($bind name (declare-class Name (list requirements...) (list fields...)))
    // or ($bind name (make-field-class "Name" (list bases...) (list field-specifications...))) declares.
    ClassRef static_class(const Node &binding) const
    {
        const auto [found, added] = classes.try_emplace(&binding);
        if (!added || !binding_form(binding)) return found->second;
        // The names in a declaration mean what they mean where it is.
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
    StaticGeneric *generic(const Node &callee) const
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

    // ------------------------------------------------------- type algebra


    static std::size_t hash_type(const Type &type)
    {
        auto hash = std::hash<std::string>{}(type.name);
        for (const auto &member : type.subclass) hash = hash * 31 + hash_type(member);
        return hash;
    }

    static bool mentions_closure(const Type &type)
    {
        return closure_type(type) || std::ranges::any_of(type.subclass, mentions_closure);
    }

    struct PairHash
    {
        std::size_t operator()(const std::pair<Type, Type> &pair) const
        {
            return hash_type(pair.first) * 1000003 ^ hash_type(pair.second);
        }
    };
    // Subtype judgments between types without closures, which do not change
    // while a pass checks the program.
    mutable std::unordered_map<std::pair<Type, Type>, bool, PairHash> subtypes;

    bool subtype(const Type &actual, const Type &expected) const
    {
        if (actual == expected) return true;
        if (mentions_closure(actual) || mentions_closure(expected)) return is_subtype(actual, expected, *this);
        auto key = std::pair{actual, expected};
        if (const auto found = subtypes.find(key); found != subtypes.end()) return found->second;
        const bool result = is_subtype(actual, expected, *this);
        subtypes.emplace(std::move(key), result);
        return result;
    }

    void require(const Type &given, const Type &expected, const Node &where) const
    {
        closure_failure.clear();
        if (subtype(given, expected)) return;
        auto message = "expected " + show(expected) + ", got " + show(given);
        if (!closure_failure.empty()) message += ": " + closure_failure;
        fail(where, std::move(message));
    }

    // A named type stands for its definition, except a symbol type, which
    // is a type of its own.
    Type expand(const Type &type) const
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

    Type unite(const std::vector<Type> &types) const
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

    Type join(const Type &left, const Type &right) const
    {
        if (left == right || right == never) return left;
        if (left == never) return right;
        return unite({left, right});
    }

    template <class Map>
    Type unite_each(const std::vector<Type> &members, Map map) const
    {
        std::vector<Type> result;
        for (const auto &member : members) result.push_back(map(member));
        return unite(result);
    }

    // The kind of value every member of a type has, when one kind does.
    std::string kind(const Type &type) const
    {
        const auto plain = expand(type);
        const auto &name = plain.name;
        if (is_symbol_type(plain, *this)) return "Symbol";
        if (closure_type(plain) || name == "Function" || name == "Generic" || name == "Callable") return "Callable";
        if (name == "Record" || name == "List" || name == "Type" || is_reference_type(name)) return name;
        for (const auto *builtin : {"Nothing", "Boolean", "Char", "String", "Symbol", "Syntax", "Tuple",
                                    "Environment", "Class", "Int", "Real"})
            if (name == builtin) return name;
        if (const auto klass = plain.subclass.empty() ? class_named(name) : nullptr; klass && has_fields(*klass))
            return "Record";
        return {};
    }

    bool disjoint(const Type &left, const Type &right) const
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
    Type meet(const Type &left, const Type &right) const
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

    // The values of left that do not have type right.
    Type minus(const Type &left, const Type &right) const
    {
        if (subtype(left, right)) return never;
        const auto plain = expand(left);
        if (plain.name == "Union") return unite_each(plain.subclass, [&](const Type &m) { return minus(m, right); });
        if (plain == number)
        {
            if (subtype(integer, right)) return minus(real, right);
            if (subtype(real, right)) return integer;
        }
        return left;
    }

    Type truthy(const Type &type) const { return minus(type, none); }
    Type falsy(const Type &type) const { return meet(type, falsy_values); }

    // ----------------------------------------------------------- scopes

    static void kill(Scope &scope) { scope.dead = true; }

    Scope merge(const Scope &left, const Scope &right) const
    {
        if (left.dead) return right;
        if (right.dead) return left;
        Scope result = left;
        result.version = std::max(left.version, right.version) + 1;
        for (auto &[name, var] : result.vars)
        {
            var.facts.reset();
            const auto other = right.vars.find(name);
            if (other == right.vars.end()) continue;
            var.type = join(var.type, other->second.type);
            for (const auto &type : other->second.borrows)
                if (!std::ranges::contains(var.borrows, type)) var.borrows.push_back(type);
            for (auto guard = var.guards.begin(); guard != var.guards.end();)
                if (const auto match = other->second.guards.find(guard->first); match != other->second.guards.end())
                {
                    guard->second = join(guard->second, match->second);
                    ++guard;
                }
                else guard = var.guards.erase(guard);
            if (var.truth != other->second.truth) var.truth = 0;
            if (!var.annotation) var.annotation = other->second.annotation;
        }
        for (const auto &[name, var] : right.vars)
            if (!result.vars.contains(name)) result.vars.emplace(name, var).first->second.facts.reset();
        return result;
    }

    static bool same(const Scope &left, const Scope &right)
    {
        if (left.dead != right.dead || left.vars.size() != right.vars.size()) return false;
        return std::ranges::equal(left.vars, right.vars, [](const auto &a, const auto &b) {
            return a.first == b.first && a.second.type == b.second.type &&
                a.second.borrows == b.second.borrows && a.second.guards == b.second.guards;
        });
    }

    static void close_block(Scope &scope, Block &block)
    {
        for (auto it = block.rbegin(); it != block.rend(); ++it)
        {
            if (it->second) scope.vars.insert_or_assign(it->first, *it->second);
            else scope.vars.erase(it->first);
        }
    }

    static void narrow(Scope &scope, std::string_view name, const Type &type, int truth = 0)
    {
        const auto found = scope.vars.find(name);
        if (found == scope.vars.end() || !found->second.borrows.empty()) return;
        found->second.type = type;
        if (truth) found->second.truth = truth;
        found->second.facts.reset();
        if (type == never) kill(scope);
    }

    void note(const Node &node, const Type &type)
    {
        auto [found, added] = recorded.try_emplace(&node, type);
        if (!added) found->second = join(found->second, type);
    }

    // ------------------------------------------------------------ modules

    std::span<const Node> top_forms(std::size_t m) const
    {
        const auto &program = *modules[m].source.program;
        return head(program) == "do" ? std::span(program.children).subspan(1) : std::span(&program, 1);
    }

    void index_module(std::size_t m)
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
                // A type is known by its name, so a class cannot take a built-in one.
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
    void scan_functions(const Node &node, bool in_function, std::size_t m)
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

    // The method command expands to (register-typed-method operation types
    // (lambda parameters... body)), or for an untyped method on a class to
    // (register-method class operation (lambda receiver parameters... body)).
    struct MethodForm
    {
        const Node *operation;
        const Node *lambda;
        const Node *klass = nullptr;
    };

    static std::optional<MethodForm> method_form(const Node &node)
    {
        const auto &p = node.children;
        if (p.size() != 4 || head(p[3]) != "lambda" || p[3].children.size() < 2) return {};
        if (head(node) == "register-typed-method") return MethodForm{&p[1], &p[3]};
        if (head(node) == "register-method") return MethodForm{&p[2], &p[3], &p[1]};
        return {};
    }

    void forbid_nested_methods(const Node &node) const
    {
        const auto op = head(node);
        if (op == "quote" || is_command_declaration(op)) return;
        if (method_form(node))
            fail(node, "a method must be registered at the top level of a module, where the type checker sees it");
        for (const auto &child : node.children) forbid_nested_methods(child);
    }

    void collect_methods(std::size_t m)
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

    void check_module(std::size_t m)
    {
        auto &module = modules[m];
        if (module.state != Module::Unchecked) return;
        module.state = Module::Checking;
        const Switch in(*this, m);
        Scope scope;
        for (const auto &binding : module.source.bindings)
            scope.vars.insert_or_assign(binding.name, Var{binding.type,
                binding.fixed ? std::make_shared<const Type>(binding.type) : nullptr});
        for (const auto &form : top_forms(m))
            if (binding_form(form) && definition(form.children[1]) == &form)
            {
                const std::string name(symbol(form.children[1]));
                const auto &global = globals[{m, name}];
                if (!module.assigned_in_functions.contains(name))
                    scope.vars.insert_or_assign(name, Var{never, global.annotation, true});
            }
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
        for (const auto &form : top_forms(m))
            if (const auto method = method_form(form)) check_method(*method, form, m);
        for (const auto &[lambda, owner] : dynamic_methods)
            if (owner == m)
                specialize(*lambda, 1, m, 0, std::vector<std::optional<Type>>(parameters(*lambda, 1).size(), object), *lambda);
        // Functions with declared parameters and every method are checked
        // against their declarations, whether or not the program calls them.
        for (const auto &form : top_forms(m))
            if (head(form) == "fun" && form.children.size() >= 3)
            {
                const auto &parameters = this->parameters(form, 2);
                if (std::ranges::all_of(parameters, [](const Parameter &p) { return bool(p.annotation); }))
                    specialize(form, 2, m, 0, declared_arguments(parameters), form);
            }
        module.state = Module::Checked;
    }

    void check_method(const MethodForm &method, const Node &form, std::size_t m)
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

    static std::vector<std::optional<Type>> declared_arguments(const std::vector<Parameter> &parameters)
    {
        std::vector<std::optional<Type>> args;
        for (const auto &parameter : parameters)
        {
            if (parameter.rest) args.emplace_back(named("List", {*parameter.annotation}));
            else args.emplace_back(*parameter.annotation);
        }
        return args;
    }

    const std::vector<Parameter> &parameters(const Node &definition, std::size_t first)
    {
        const auto [found, added] = parameter_cache.try_emplace(&definition);
        if (added) found->second = read_parameters(definition.children, first);
        return found->second;
    }

    // ----------------------------------------------------- module bindings

    Global *global_of(const Node &binding)
    {
        if (!binding_form(binding)) return nullptr;
        const auto found = globals.find({owner(binding), std::string(symbol(binding.children[1]))});
        return found == globals.end() ? nullptr : &found->second;
    }

    Type read_global(const Node &binding)
    {
        check_module(owner(binding));
        auto *global = global_of(binding);
        if (!global) return never;
        global->read = true;
        return global->declared;
    }

    void assign_global(Global &global, const Type &value, const Node &where, const Scope &scope)
    {
        if (global.annotation) return require(value, *global.annotation, where);
        if (modules[current].source.eval) return require(value, global.declared, where);
        if (scope.unevaluated || subtype(value, global.declared)) return;
        global.declared = join(global.declared, value);
        if (global.read) restart = true;
    }

    // -------------------------------------------------------- expressions

    // The type of an expression's value. A declared type bounds it; the
    // expression has that type unless the caller wants the precise one.
    Type expression(const Node &node, Scope &scope, const Type *expected = nullptr, bool precise = false)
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

    // Evaluates a condition: the scopes in which its value is true and false.
    Branches branch(const Node &node, Scope scope)
    {
        if (scope.dead) return {scope, scope, never};
        const auto op = head(node);
        const auto &p = node.children;
        if (op == "do" && p.size() > 1 && !scope.vars.contains(op))
        {
            Block block;
            auto *outer = std::exchange(scope.block, &block);
            for (std::size_t i = 1; i + 1 < p.size() && !scope.dead; ++i) expression(p[i], scope);
            auto result = branch(p.back(), std::move(scope));
            for (auto *side : {&result.yes, &result.no})
            {
                close_block(*side, block);
                side->block = outer;
            }
            note(node, result.type);
            return result;
        }
        if (op == "$if" && (p.size() == 3 || p.size() == 4) && !scope.vars.contains(op))
        {
            auto condition = branch(p[1], std::move(scope));
            auto yes = branch(p[2], std::move(condition.yes));
            Branches no = p.size() == 4 ? branch(p[3], std::move(condition.no))
                                        : Branches{condition.no, condition.no, none};
            if (p.size() == 3) kill(no.yes);
            const auto reached = [](const Branches &side) { return !side.yes.dead || !side.no.dead; };
            auto type = join(reached(yes) ? yes.type : never, reached(no) ? no.type : never);
            if (type != never) note(node, type);
            return {merge(yes.yes, no.yes), merge(yes.no, no.no), type};
        }
        const auto name = symbol(node);
        if (const auto var = scope.vars.find(name); !name.empty() && var != scope.vars.end())
        {
            Branches result{scope, scope, var->second.type};
            if (var->second.facts && var->second.facts_version == scope.version)
            {
                result.yes = var->second.facts->yes;
                result.no = var->second.facts->no;
                for (auto *side : {&result.yes, &result.no})
                {
                    side->vars.insert_or_assign(std::string(name), var->second);
                    side->block = scope.block;
                    side->version = scope.version;
                }
            }
            if (var->second.truth > 0) kill(result.no);
            if (var->second.truth < 0) kill(result.yes);
            narrow(result.yes, name, truthy(var->second.type), 1);
            narrow(result.no, name, falsy(var->second.type), -1);
            note(node, var->second.type);
            return result;
        }
        auto type = expression(node, scope);
        Branches result{scope, scope, type};
        if (scope.dead) return result;
        // The literals true, false and nothing take only one branch.
        if (name == "true") kill(result.no);
        if (name == "false" || name == "nothing") kill(result.yes);
        if (op == "is" && p.size() == 3 && is_type_node(p[2]))
        {
            const auto &tested = *p[2].annotation;
            narrow_path(result.yes, p[1], [&](const Type &type) { return meet(type, tested); }, &node);
            narrow_path(result.no, p[1], [&](const Type &type) { return minus(type, tested); }, &node);
        }
        // Comparing with nothing or a symbol of its own type tests for that type.
        if (op == "==" && p.size() == 3)
            for (const auto &[left, right] : {std::pair{&p[1], &p[2]}, std::pair{&p[2], &p[1]}})
            {
                const auto other = recorded.find(right);
                if (other == recorded.end()) continue;
                const auto value = expand(other->second);
                if (value != none && !is_symbol_type(value, *this)) continue;
                narrow_path(result.yes, *left, [&](const Type &type) { return meet(type, value); });
                narrow_path(result.no, *left, [&](const Type &type) { return minus(type, value); });
            }
        if (head(node) == ".")
        {
            narrow_path(result.yes, node, [&](const Type &type) { return truthy(type); });
            narrow_path(result.no, node, [&](const Type &type) { return falsy(type); });
        }
        if (truthy(type) == never) kill(result.yes);
        if (falsy(type) == never) kill(result.no);
        return result;
    }

    // Narrows the type of a local binding, or of a field path x.a.b on one:
    // the binding's value then has the narrowed field.
    void narrow_path(Scope &scope, const Node &target, const std::function<Type(const Type &)> &narrowing,
                     const Node *guard = nullptr)
    {
        const auto [name, path] = field_path(target);
        const auto var = scope.vars.find(name);
        if (name.empty() || var == scope.vars.end() || scope.dead) return;
        const Switch quiet(*this, current);
        try
        {
            auto field = var->second.type;
            for (const auto &step : path) field = field_type(field, step, target);
            auto refined = refine(var->second.type, path, narrowing(field));
            auto &binding = var->second;
            if (!binding.borrows.empty())
            {
                if (!guard || !path.empty() || !std::ranges::all_of(binding.borrows,
                        [&](const Type &type) { return subtype(type, refined); }))
                    return;
                binding.type = refined;
                binding.facts.reset();
            }
            else narrow(scope, name, refined);
            if (guard && path.empty()) binding.guards.insert_or_assign(guard, refined);
        }
        catch (const std::exception &) {}
    }

    // A type whose field at path has the narrowed type. A union keeps the
    // members whose field can have it.
    Type refine(const Type &type, std::span<const std::string> path, const Type &narrowed) const
    {
        if (path.empty()) return narrowed;
        const auto plain = expand(type);
        if (plain.name == "Union")
            return unite_each(plain.subclass, [&](const Type &member) { return refine(member, path, narrowed); });
        const auto fields = fields_of(plain);
        if (!fields || !fields->contains(path.front())) return type;
        const auto &old = fields->at(path.front());
        auto field = path.size() == 1 ? meet(old, narrowed) : refine(old, path.subspan(1), narrowed);
        if (field == never) return never;
        Type result{"Record", {}};
        for (const auto &[name, member] : *fields)
            result.subclass.push_back(field_entry(name, name == path.front() ? field : member));
        return result;
    }

    Type infer(const Node &node, Scope &scope, const Type *expected)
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
                {"write-ref", {2, 2}}, {"@=", {2, 2}}};
            if (const auto arity = forms.find(op); arity != forms.end() && !definition(p.front()) &&
                (p.size() - 1 < arity->second.first || p.size() - 1 > arity->second.second))
                fail(node, "wrong argument count for " + std::string(op));
            if (op == "lambda" && p.size() < 2) fail(node, "missing procedure body");
            if (op == "quote" || op == "read")
            {
                if (op == "read") require(expression(p[1], scope), text, p[1]);
                return syntax;
            }
            if (is_command_declaration(op) || op == "fun" || op == "require" || op == "include" ||
                op == "import" || op == "use" || op == "export" || op == "declare-type" ||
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
            if (op == "=" && node.lexeme == "=" && p.size() == 3)
            {
                if (symbol(p[1]).empty()) expression(p[1], scope);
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

    Type name_type(const Node &node, Scope &scope)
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

    static Type primitive_value(const Primitive &primitive)
    {
        const auto &alternatives = primitive_signature(primitive);
        if (alternatives.size() == 1 && !mentions_variable(alternatives.front())) return alternatives.front();
        return callable;
    }

    // The type of the value a definition form gives its name.
    Type definition_type(const Node &form, const Node &where)
    {
        if (head(form) == "fun")
            return closure_of(form, 2, owner(form), {}, "(fun " + std::string(symbol(form.children[1])) + ")");
        if (is_command_declaration(head(form)))
            fail(where, "command " + std::string(symbol(form.children[1])) + " is not a value");
        if (!binding_form(form)) fail(where, "unknown definition");
        const auto &value = form.children[2];
        if (head(value) == "declare-generic" || head(value) == "make-generic") return generic_type;
        if (head(value) == "declare-class" || head(value) == "make-field-class") return named("Class");
        if (head(value) == "declare-type") return none;
        return read_global(form);
    }

    Type block(const Node &node, Scope &scope, const Type *expected)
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

    Type bind_local(const std::vector<Node> &p, Scope &scope)
    {
        auto value = expression(p[2], scope, p[1].annotation.get());
        if (scope.dead) return never;
        if (p[1].annotation) require(value, *p[1].annotation, p[2]);
        const std::string name(symbol(p[1]));
        const auto previous = scope.vars.find(name);
        if (scope.block)
            scope.block->emplace_back(name, previous == scope.vars.end() ? std::nullopt : std::optional(previous->second));
        scope.vars.insert_or_assign(name, Var{value, p[1].annotation});
        ++scope.version;
        return none;
    }

    void trace(Scope &scope, const std::string &name, const Type &type) const
    {
        if (!scope.trace) return;
        auto [found, added] = scope.trace->try_emplace(name, type);
        if (!added) found->second = join(found->second, type);
    }

    // Forms whose value can tell more about other bindings when it is true or false.
    static bool conditional(const Node &node)
    {
        const auto op = head(node);
        return op == "is" || op == "==" || op == "$if" || op == "do" || node.type == Node::Type::Symbol;
    }

    Type bind(const Node &node, Scope &scope, std::string_view op)
    {
        const auto &p = node.children;
        const auto &binding = p[1];
        const std::string name(symbol(binding));
        if (name.empty()) fail(binding, "assignment requires a name");
        auto var = scope.vars.find(name);
        Global *global = nullptr;
        if (var == scope.vars.end() || var->second.global)
            if (const auto *found = definition(binding); found && binding_form(*found) && own(*found))
                global = global_of(*found);
        const bool definition = op == "$bind";
        const bool local_definition = definition && !module_of.contains(&node);
        if (local_definition)
        {
            if (scope.block && std::ranges::any_of(*scope.block, [&](const auto &entry) { return entry.first == name; }))
                fail(binding, "duplicate definition: " + name);
            if (scope.block)
                scope.block->emplace_back(name, var == scope.vars.end() ? std::nullopt : std::optional(var->second));
            global = nullptr;
        }
        if (!definition && var == scope.vars.end() && !global)
            fail(binding, "unknown assignment target: " + name);
        const auto previous = definition ? never : var != scope.vars.end() ? var->second.type : read_global(*this->definition(binding));
        const auto plain = expand(previous);
        if (op == "$set" && is_reference_type(plain.name))
        {
            auto element = referent(previous, binding);
            require(expression(p[2], scope, &element), element, p[2]);
            return scope.dead ? never : none;
        }
        // The declared type every assignment must conform to.
        std::shared_ptr<const Type> declared = binding.annotation;
        if (!local_definition && var != scope.vars.end() && var->second.annotation)
        {
            if (declared && *declared != *var->second.annotation)
                fail(binding, "cannot change the declared type of " + name);
            declared = var->second.annotation;
        }
        if (!declared && global && global->annotation) declared = global->annotation;
        Type value;
        std::shared_ptr<const Branches> facts;
        if (conditional(p[2]) && !declared)
        {
            auto branches = branch(p[2], scope);
            const auto before = scope.vars;
            scope = merge(branches.yes, branches.no);
            restore_guards(scope, before);
            value = branches.type;
            if (value == never) kill(scope);
            else
            {
                note(p[2], value);
                facts = std::make_shared<const Branches>(std::move(branches));
            }
        }
        else value = expression(p[2], scope, declared.get());
        if (scope.dead) return never;
        if (!definition) value = assigned_type(previous, value, p[2], op);
        if (declared) require(value, *declared, p[2]);
        var = scope.vars.find(name);
        if (!definition && var != scope.vars.end()) check_write(var->second, value, p[2]);
        if (global) assign_global(*global, value, p[2], scope);
        ++scope.version;
        trace(scope, name, value);
        for (auto &[other, entry] : scope.vars) entry.facts.reset();
        var = scope.vars.find(name);
        if (local_definition)
            var = scope.vars.insert_or_assign(name, Var{value, declared}).first;
        else if (var == scope.vars.end())
        {
            if (global) return none;
            var = scope.vars.emplace(name, Var{value, declared}).first;
        }
        else
        {
            var->second.type = after_write(var->second, value);
            var->second.annotation = declared;
            var->second.truth = 0;
        }
        var->second.facts = std::move(facts);
        var->second.facts_version = scope.version;
        return none;
    }

    // A field path x.a.b: the binding at its root and the field names.
    static std::pair<std::string, std::vector<std::string>> field_path(const Node &target)
    {
        std::vector<std::string> path;
        const auto *root = &target;
        while (head(*root) == "." && root->children.size() == 3)
        {
            path.emplace_back(symbol(root->children[2]));
            root = &root->children[1];
        }
        std::ranges::reverse(path);
        return {std::string(symbol(*root)), std::move(path)};
    }

    Type assigned_type(const Type &previous, const Type &value, const Node &where, std::string_view op)
    {
        const auto plain = expand(previous);
        if (plain.name == "Union")
            return unite_each(plain.subclass, [&](const Type &member) { return assigned_type(member, value, where, op); });
        if (op == "$set" && is_reference_type(plain.name))
        {
            require(value, referent(previous, where), where);
            return previous;
        }
        if (op == "$set" && previous == object) return object;
        if (op == "$rebind")
        {
            if (previous != none && previous != object && !is_reference_type(plain.name))
                fail(where, "reference replacement requires a reference slot");
            const auto valid = [&](const auto &self, const Type &type) -> bool {
                const auto expanded = expand(type);
                return type == none || is_reference_type(expanded.name) ||
                    (expanded.name == "Union" && std::ranges::all_of(expanded.subclass,
                        [&](const Type &member) { return self(self, member); }));
            };
            if (!valid(valid, value)) fail(where, "reference replacement requires a reference or nothing");
        }
        return value;
    }

    // The type of a value after an assignment to one of its fields.
    Type with_field(const Type &type, std::span<const std::string> path, const Type &value, const Node &where, std::string_view op)
    {
        const auto &name = path.front();
        const auto assigned = [&](const Type &field) {
            return path.size() == 1 ? assigned_type(field, value, where, op) : with_field(field, path.subspan(1), value, where, op);
        };
        if (type == never) return never;
        const auto plain = expand(type);
        if (plain.name == "Union")
            return unite_each(plain.subclass, [&](const Type &member) { return with_field(member, path, value, where, op); });
        // Assigning a record a field it does not have adds the field.
        if (field_record(plain))
        {
            auto result = plain;
            for (auto &field : result.subclass)
                if (field.name.substr(1) == name)
                {
                    field.subclass.front() = assigned(field.subclass.front());
                    return result;
                }
            if (path.size() > 1 || op == "$rebind") fail(where, show(type) + " has no field " + name);
            result.subclass.push_back(field_entry(name, value));
            std::ranges::sort(result.subclass, {}, &Type::name);
            return result;
        }
        if (plain.name == "Record" && plain.subclass.empty()) return type;
        auto field = field_type(type, name, where);
        require(assigned(field), field, where);
        return type;
    }

    Type set_field(const std::vector<Node> &p, Scope &scope, std::string_view op = "$set-field")
    {
        const auto [name, path] = field_path(p[1]);
        if (name.empty() || path.empty()) fail(p[1], "field assignment requires a field path");
        auto value = expression(p[2], scope);
        if (scope.dead) return never;
        if (auto var = scope.vars.find(name); var != scope.vars.end())
        {
            // A declared type reports a mismatch at the field.
            if (var->second.annotation) with_field(*var->second.annotation, path, value, p[2], op);
            auto updated = with_field(var->second.type, path, value, p[2], op);
            if (var->second.annotation) require(updated, *var->second.annotation, p[2]);
            check_write(var->second, updated, p[2]);
            var->second.type = after_write(var->second, updated);
            var->second.truth = 0;
            if (var->second.global)
                if (const auto *found = definition(name); found && binding_form(*found))
                    if (auto *global = global_of(*found)) assign_global(*global, var->second.type, p[2], scope);
            ++scope.version;
            trace(scope, name, var->second.type);
            for (auto &[other, entry] : scope.vars) entry.facts.reset();
            return none;
        }
        const auto *found = definition(name);
        auto *global = found && own(*found) ? global_of(*found) : nullptr;
        if (!global) fail(p[1], "unknown record binding: " + name);
        assign_global(*global, with_field(read_global(*found), path, value, p[2], op), p[2], scope);
        return none;
    }

    void check_write(const Var &binding, const Type &value, const Node &where) const
    {
        for (const auto &[guard, type] : binding.guards) require(value, type, where);
        for (const auto &type : binding.borrows) require(value, type, where);
    }

    Type after_write(const Var &binding, Type value) const
    {
        for (const auto &type : binding.borrows) value = join(value, type);
        return value;
    }

    // move empties a binding, leaving nothing in it; & borrows it.
    Type borrow(std::string_view op, const Node &target, Scope &scope)
    {
        const auto name = symbol(target);
        Type type;
        if (const auto var = scope.vars.find(name); !name.empty() && var != scope.vars.end())
        {
            type = var->second.type;
            if (op == "move")
            {
                if (!var->second.borrows.empty()) fail(target, "cannot move " + std::string(name) + " while it is borrowed");
                var->second.type = none;
                var->second.truth = -1;
                var->second.facts.reset();
                ++scope.version;
                trace(scope, std::string(name), none);
            }
            else
            {
                // A borrowed binding can change through the reference, so it
                // keeps this type from now on.
                auto &binding = var->second;
                if (binding.guards.empty() && binding.annotation) type = *binding.annotation;
                if (binding.guards.empty() && !binding.annotation && binding.borrows.size() == 1)
                    type = binding.borrows.front();
                require(binding.type, type, target);
                for (const auto &existing : binding.borrows)
                    require(named("Ref", {type}), named("Ref", {existing}), target);
                if (!std::ranges::contains(binding.borrows, type)) binding.borrows.push_back(type);
                binding.type = type;
                binding.truth = 0;
                ++scope.version;
            }
            if (var->second.global && op == "move")
                if (auto *global = global_of(*definition(target))) assign_global(*global, none, target, scope);
        }
        else
        {
            type = expression(target, scope);
            const auto *found = name.empty() ? nullptr : definition(target);
            auto *global = found && own(*found) ? global_of(*found) : nullptr;
            if (global && op == "move") assign_global(*global, none, target, scope);
        }
        if (type != never) note(target, type);
        return op == "move" ? type : named("Ref", {type});
    }

    Type referent(const Type &reference, const Node &where) const
    {
        if (reference == never) return never;
        const auto plain = expand(reference);
        if (plain.name == "Union")
            return unite_each(plain.subclass, [&](const Type &member) { return referent(member, where); });
        if (is_reference_type(plain.name) && plain.name != "WeakRef")
            return plain.subclass.size() == 1 ? plain.subclass.front() : object;
        fail(where, "expected a reference, got " + show(reference));
    }

    static void restore_guards(Scope &scope, const Vars &before)
    {
        for (auto &[name, binding] : scope.vars)
            if (const auto original = before.find(name); original != before.end())
                binding.guards = original->second.guards;
    }

    Type choose(const Node &node, Scope &scope, const Type *expected)
    {
        const auto &p = node.children;
        const auto before = scope.vars;
        auto condition = branch(p[1], std::move(scope));
        auto yes = expression(p[2], condition.yes, expected);
        auto no = p.size() == 4 ? expression(p[3], condition.no, expected) : (condition.no.dead ? never : none);
        scope = merge(condition.yes, condition.no);
        restore_guards(scope, before);
        if (condition.yes.dead && condition.no.dead) kill(scope);
        return join(yes, no);
    }

    Type loop(const Node &node, Scope &scope)
    {
        const auto &p = node.children;
        // Each pass starts with the types the previous passes left; the loop
        // is checked until they settle.
        for (int round = 0;; ++round)
        {
            auto condition = branch(p[1], scope);
            auto body = condition.yes;
            expression(p[2], body);
            auto next = merge(scope, body);
            restore_guards(next, scope.vars);
            if (same(next, scope))
            {
                restore_guards(condition.no, scope.vars);
                scope = std::move(condition.no);
                return scope.dead ? never : none;
            }
            if (round == 12)
            {
                std::string names;
                for (const auto &[name, var] : next.vars)
                    if (const auto old = scope.vars.find(name); old != scope.vars.end() && old->second.type != var.type)
                        names += (names.empty() ? "" : ", ") + name;
                fail(node, "the types of " + names + " keep growing in this loop; annotate them");
            }
            scope = std::move(next);
        }
    }

    Type catch_raised(const std::vector<Node> &p, Scope &scope)
    {
        std::map<std::string, Type> assigned;
        auto *outer = std::exchange(scope.trace, &assigned);
        auto handler = scope;
        handler.trace = outer;
        auto result = expression(p[1], scope);
        scope.trace = outer;
        // The handler runs after any part of the body.
        auto after = scope;
        after.dead = false;
        handler = merge(handler, after);
        for (const auto &[name, type] : assigned)
        {
            trace(scope, name, type);
            if (auto var = handler.vars.find(name); var != handler.vars.end() && var->second.borrows.empty())
                var->second.type = join(var->second.type, type);
        }
        const std::string name(symbol(p[2]));
        Block block;
        handler.block = &block;
        const auto previous = handler.vars.find(name);
        block.emplace_back(name, previous == handler.vars.end() ? std::nullopt : std::optional(previous->second));
        handler.vars.insert_or_assign(name, Var{object});
        auto recovered = expression(p[3], handler);
        close_block(handler, block);
        handler.block = scope.block;
        scope = merge(scope, handler);
        return join(result, recovered);
    }

    // ------------------------------------------------------------ closures

    std::size_t closure_id(const Node &definition, std::size_t first, std::size_t module, Vars captured,
                           std::string label)
    {
        std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(&definition));
        for (const auto &[name, var] : captured) key += " " + name + ":" + type_text(var.type);
        const auto [found, added] = closure_ids.try_emplace(key, closures.size());
        if (added)
        {
            for (auto &[name, var] : captured) var.facts.reset();
            closures.push_back({&definition, first, module, std::move(captured), std::move(label)});
        }
        return found->second;
    }

    Type closure_of(const Node &definition, std::size_t first, std::size_t module, Vars captured, std::string label)
    {
        return named("$fn" + std::to_string(closure_id(definition, first, module, std::move(captured), std::move(label))));
    }

    const std::set<std::string> &mentions(const Node &node)
    {
        const auto [found, added] = mentioned.try_emplace(&node);
        if (added)
        {
            const auto visit = [&](const auto &visit, const Node &part) -> void {
                if (part.type == Node::Type::Symbol) found->second.insert(part.lexeme);
                for (const auto &child : part.children) visit(visit, child);
            };
            visit(visit, node);
        }
        return found->second;
    }

    std::string location(const Node &node) const
    {
        const auto *source = modules[current].source.source;
        if (!source || node.offset == UINT32_MAX || node.offset > source->text.size()) return {};
        const auto prefix = std::string_view(source->text).substr(0, node.offset);
        return " at line " + std::to_string(std::ranges::count(prefix, '\n') + 1);
    }

    Type lambda(const Node &node, Scope &scope)
    {
        Vars captured;
        for (const auto &name : mentions(node))
            if (const auto var = scope.vars.find(name); var != scope.vars.end() && !var->second.global)
                captured.emplace(name, var->second);
        const auto id = closure_id(node, 1, current, std::move(captured), "(lambda" + location(node) + ")");
        const auto &parameters = this->parameters(node, 1);
        // A lambda whose parameters are all declared is checked where it is made.
        if (std::ranges::all_of(parameters, [](const Parameter &p) { return bool(p.annotation); }))
            specialize(node, 1, current, id, declared_arguments(parameters), node);
        return named("$fn" + std::to_string(id));
    }

    // Whether a closure can stand where a function of type expected goes.
    // Code may call a Callable with any arguments, so a closure is one when
    // its body accepts any.
    bool closure_conforms(const Type &actual, const Type &expected)
    {
        const auto id = std::stoul(actual.name.substr(3));
        const auto &closure = closures[id];
        const auto &parameters = this->parameters(*closure.definition, closure.first);
        if (expected == callable)
        {
            Type any{"Function", {}};
            for (const auto &parameter : parameters)
                if (!parameter.fallback && !parameter.rest) any.subclass.push_back(object);
            any.subclass.push_back(object);
            return closure_conforms(actual, any);
        }
        if (expected.name != "Function" || expected.subclass.empty()) return false;
        const auto count = expected.subclass.size() - 1;
        std::vector<std::optional<Type>> args;
        std::size_t slot = 0;
        for (const auto &parameter : parameters)
        {
            if (parameter.rest)
            {
                std::vector<Type> extra;
                for (; slot < count; ++slot) extra.push_back(expected.subclass[slot]);
                args.emplace_back(named("List", {unite(extra)}));
                continue;
            }
            if (slot < count) args.emplace_back(expected.subclass[slot++]);
            else if (parameter.fallback) args.emplace_back();
            else return false;
            if (parameter.annotation && args.back() && !subtype(*args.back(), *parameter.annotation))
            {
                closure_failure = "expected " + show(*parameter.annotation) + ", got " + show(*args.back());
                return false;
            }
        }
        if (slot < count) return false;
        try
        {
            const auto result = specialize(*closure.definition, closure.first, closure.module,
                                           closure.captured.empty() ? 0 : id, std::move(args), *closure.definition);
            return subtype(result, expected.subclass.back());
        }
        catch (const std::exception &error)
        {
            closure_failure = error.what();
            return false;
        }
    }

    // ------------------------------------------------------- specialization

    static std::string key_of(const Node &definition, std::size_t closure, const std::vector<std::optional<Type>> &args)
    {
        auto key = std::to_string(reinterpret_cast<std::uintptr_t>(&definition)) + "#" + std::to_string(closure);
        for (const auto &arg : args) key += " " + (arg ? type_text(*arg) : std::string("$default"));
        return key;
    }

    std::string label_of(const Node &definition, std::size_t closure) const
    {
        if (closure) return closures[closure].label;
        if (head(definition) == "fun") return "(fun " + std::string(symbol(definition.children[1])) + ")";
        return "(lambda" + location(definition) + ")";
    }

    // The result of running a definition's body with arguments of these
    // types: the body is checked for each distinct combination of argument
    // types it receives. A declared result bounds the result, which is
    // otherwise inferred.
    Type specialize(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                    std::vector<std::optional<Type>> args, const Node &site)
    {
        const auto &body = definition.children.back();
        for (const auto &arg : args)
            if (arg && *arg == never) return never;
        const auto &saved = modules[module].source.saved_procedure_scope;
        if (first == 2 && body.annotation && saved && saved(definition))
            return *body.annotation;
        const auto key = key_of(definition, closure, args);
        if (const auto found = memo.find(key); found != memo.end()) return found->second;
        if (const auto active = std::ranges::find(frames, key, &Frame::key); active != frames.end())
        {
            active->recursive = true;
            const auto index = static_cast<std::size_t>(active - frames.begin());
            for (auto &frame : frames | std::views::drop(index + 1)) frame.lowest = std::min(frame.lowest, index);
            return body.annotation ? *body.annotation : active->assumption;
        }
        if (frames.size() > 400) fail(site, "calls nest too deeply to infer their types; annotate the function");
        const auto index = frames.size();
        frames.push_back({key, never, false, index});
        struct Pop
        {
            std::vector<Frame> &frames;
            ~Pop() { frames.pop_back(); }
        } pop{frames};
        Type result;
        for (int round = 0;; ++round)
        {
            frames[index].recursive = false;
            result = check_body(definition, first, module, closure, args);
            if (body.annotation || !frames[index].recursive || result == frames[index].assumption) break;
            if (round == 8)
            {
                const Switch in(*this, module);
                fail(definition, "cannot infer the result type of " + label_of(definition, closure) +
                     "; annotate its result with -> Type");
            }
            frames[index].assumption = join(frames[index].assumption, result);
        }
        if (frames[index].lowest == index) memo.emplace(key, result);
        else frames[index - 1].lowest = std::min(frames[index - 1].lowest, frames[index].lowest);
        return result;
    }

    Type check_body(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                    const std::vector<std::optional<Type>> &args)
    {
        const Switch in(*this, module);
        const auto &parameters = this->parameters(definition, first);
        const auto &body = definition.children.back();
        std::vector<Type> returns;
        Scope scope;
        scope.returns = &returns;
        scope.result = body.annotation.get();
        if (closure) scope.vars = closures[closure].captured;
        const auto &owner = modules[module];
        const auto &lookup_scope = owner.source.saved_procedure_scope;
        const auto *saved_scope = first == 2 && lookup_scope ? lookup_scope(definition) : nullptr;
        struct RestoreScope
        {
            Checker &checker;
            const EvalTypeScope *scope;
            const SourceText *document;
            std::size_t module;
            ~RestoreScope()
            {
                checker.procedure_scope = scope;
                checker.procedure_document = document;
                checker.procedure_module = module;
            }
        } restore{*this, procedure_scope, procedure_document, procedure_module};
        if (!closure)
        {
            procedure_scope = saved_scope;
            procedure_module = module;
            procedure_document = nullptr;
            if (saved_scope)
                if (const auto found = saved_scope->functions.find(symbol(definition.children[1]));
                    found != saved_scope->functions.end())
                    procedure_document = found->second.document.get();
        }
        if (saved_scope)
            for (const auto &[name, type] : saved_scope->globals)
                scope.vars.try_emplace(name, Var{type, std::make_shared<const Type>(type)});
        else if (first == 2 && owner.source.environment_procedure && owner.source.environment_procedure(definition))
        {
            scope.vars.insert(owner.environment_globals.begin(), owner.environment_globals.end());
            for (const auto &binding : owner.source.environment_bindings)
                scope.vars.try_emplace(binding.name, Var{binding.type,
                    std::make_shared<const Type>(binding.type)});
        }
        for (std::size_t i = 0; i < parameters.size(); ++i)
        {
            const auto &parameter = parameters[i];
            Type type;
            if (i < args.size() && args[i]) type = *args[i];
            else if (parameter.fallback)
            {
                type = expression(*parameter.fallback, scope, parameter.annotation.get());
                if (parameter.annotation) require(type, *parameter.annotation, *parameter.fallback);
            }
            else type = parameter.annotation ? *parameter.annotation : object;
            const auto declared = parameter.rest && parameter.annotation
                ? std::make_shared<const Type>(named("List", {*parameter.annotation})) : parameter.annotation;
            scope.vars.insert_or_assign(parameter.label, Var{type, declared});
        }
        auto result = expression(body, scope, nullptr, true);
        for (const auto &returned : returns)
        {
            if (body.annotation) require(returned, *body.annotation, body);
            result = join(result, returned);
        }
        auto [found, added] = results.try_emplace(&definition, result);
        if (!added) found->second = join(found->second, result);
        return result;
    }

    // ----------------------------------------------------------------- calls

    struct Argument
    {
        const Node *node;
        std::string label;
        Type type;
    };

    std::vector<Argument> argument_list(const std::vector<Node> &p, Scope &scope,
                                        const std::vector<Parameter> *parameters = nullptr)
    {
        std::vector<Argument> result;
        std::size_t positional = 0;
        for (std::size_t i = 1; i < p.size() && !scope.dead; ++i)
        {
            const bool labelled = pair_form(p[i]) && !symbol(p[i].children[1]).empty();
            const auto &value = labelled ? p[i].children[2] : p[i];
            std::string label = labelled ? std::string(symbol(p[i].children[1])) : std::string{};
            const Type *expected = nullptr;
            if (parameters)
            {
                const auto match = labelled
                    ? std::ranges::find(*parameters, label, &Parameter::label)
                    : parameters->begin() + static_cast<std::ptrdiff_t>(std::min(positional++, parameters->size()));
                if (match != parameters->end() && match->annotation && !match->rest) expected = match->annotation.get();
            }
            auto type = expression(value, scope, expected);
            if (labelled && type != never) note(p[i], tuple);
            result.push_back({&value, std::move(label), std::move(type)});
        }
        return result;
    }

    // The types a call passes to each parameter, or nothing for a default.
    std::vector<std::optional<Type>> bind_arguments(const std::vector<Parameter> &parameters,
                                                    const std::vector<Argument> &args, const Node &node,
                                                    std::string_view name) const
    {
        std::vector<std::optional<Type>> bound(parameters.size());
        std::vector<bool> given(parameters.size());
        std::vector<Type> extra;
        std::size_t positional = 0;
        const bool rest = !parameters.empty() && parameters.back().rest;
        const auto fixed = parameters.size() - rest;
        for (const auto &arg : args)
        {
            std::size_t index = 0;
            if (!arg.label.empty())
            {
                while (index < fixed && parameters[index].label != arg.label) ++index;
                if (index == fixed) fail(*arg.node, "unknown named argument " + arg.label + " for " + std::string(name));
            }
            else if (positional < fixed) index = positional++;
            else if (rest)
            {
                if (const auto &element = parameters.back().annotation) require(arg.type, *element, *arg.node);
                extra.push_back(arg.type);
                continue;
            }
            else fail(node, "too many arguments for " + std::string(name));
            if (given[index]) fail(*arg.node, "duplicate argument " + parameters[index].label);
            given[index] = true;
            if (parameters[index].annotation) require(arg.type, *parameters[index].annotation, *arg.node);
            bound[index] = arg.type;
        }
        for (std::size_t i = 0; i < fixed; ++i)
            if (!given[i] && !parameters[i].fallback)
                fail(node, "missing argument " + parameters[i].label + " for " + std::string(name));
        if (rest) bound.back() = named("List", {unite(extra)});
        return bound;
    }

    Type call_definition(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                         const std::vector<Argument> &args, const Node &node, std::string_view name)
    {
        if (std::ranges::any_of(args, [](const Argument &arg) { return arg.type == never; })) return never;
        const auto &parameters = this->parameters(definition, first);
        auto bound = bind_arguments(parameters, args, node, name);
        return specialize(definition, first, module, closure, std::move(bound), node);
    }

    // Calls a value: a function the checker knows, a function type, a
    // generic, or a union of them.
    Type call_value(const Type &type, const std::vector<Argument> &args, const Node &node)
    {
        if (type == never || std::ranges::any_of(args, [](const Argument &arg) { return arg.type == never; }))
            return never;
        const auto plain = expand(type);
        if (closure_type(plain))
        {
            const auto id = std::stoul(plain.name.substr(3));
            const auto &closure = closures[id];
            return call_definition(*closure.definition, closure.first, closure.module,
                                   closure.captured.empty() ? 0 : id, args, node, closure.label);
        }
        if (plain.name == "Union")
            return unite_each(plain.subclass, [&](const Type &member) { return call_value(member, args, node); });
        if (plain.name == "Function" && !plain.subclass.empty())
        {
            if (args.size() + 1 != plain.subclass.size())
                fail(node, "wrong argument count for a function of type " + show(type));
            for (std::size_t i = 0; i < args.size(); ++i)
            {
                if (!args[i].label.empty()) fail(*args[i].node, "a function value takes no named arguments");
                require(args[i].type, plain.subclass[i], *args[i].node);
            }
            return plain.subclass.back();
        }
        if (plain == generic_type) return object;
        if (plain == callable || plain.name == "Function")
        {
            if (args.empty()) return object;
            fail(node, "a Callable may expect any arguments; give it a function type such as (" +
                 std::string(args.size() == 1 ? "Int" : "Int String") + " -> Object) to call it with arguments");
        }
        if (plain.name == "Intersection")
            for (const auto &member : plain.subclass)
                if (closure_type(member) || member.name == "Function" || member == generic_type)
                    return call_value(member, args, node);
        fail(node, "cannot call a value of type " + show(type));
    }

    Type call(const Node &node, std::string_view op, bool local, Scope &scope, const Type *expected)
    {
        const auto &p = node.children;
        const auto &callee = p.front();
        if (!local)
        {
            const auto *primitive = !core_member(node).empty() ? find_primitive(core_member(node)) : nullptr;
            const Node *found = primitive ? nullptr : definition(callee);
            if (!found && !primitive && callee.type == Node::Type::TypeLiteral) found = definition(op);
            if (found && head(*found) == "fun")
            {
                const auto &parameters = this->parameters(*found, 2);
                auto args = argument_list(p, scope, &parameters);
                if (scope.dead) return never;
                return call_definition(*found, 2, owner(*found), 0, args, node, symbol(found->children[1]));
            }
            if (found && binding_form(*found))
                if (auto *operation = generic(callee))
                {
                    auto args = argument_list(p, scope);
                    if (scope.dead) return never;
                    return dispatch(*operation, args, node);
                }
            if (!found)
                if (const auto *named_primitive = primitive ? primitive : find_primitive(op))
                    return primitive_call(*named_primitive, node, scope, expected);
        }
        auto function = expression(callee, scope);
        auto args = argument_list(p, scope);
        if (scope.dead) return never;
        return call_value(function, args, node);
    }

    // ------------------------------------------------------------- dispatch

    // Every combination of union members the argument types allow.
    std::vector<std::vector<Type>> cases(const std::vector<Type> &args) const
    {
        std::vector<std::vector<Type>> result{{}};
        for (const auto &arg : args)
        {
            auto plain = expand(arg);
            std::vector<Type> members = plain.name == "Union" && result.size() * plain.subclass.size() <= 256
                ? plain.subclass : std::vector<Type>{arg};
            std::vector<std::vector<Type>> next;
            for (const auto &prefix : result)
                for (const auto &member : members)
                {
                    next.push_back(prefix);
                    next.back().push_back(member);
                }
            result = std::move(next);
        }
        return result;
    }

    std::string arguments_text(const std::vector<Type> &args) const
    {
        std::string text;
        for (const auto &arg : args) text += (text.empty() ? "" : " ") + show(arg);
        return "(" + text + ")";
    }

    Type dispatch(StaticGeneric &operation, const std::vector<Argument> &args, const Node &node)
    {
        std::vector<Type> types;
        for (const auto &arg : args)
        {
            if (!arg.label.empty()) fail(*arg.node, "a generic takes no named arguments");
            if (arg.type == never) return never;
            types.push_back(arg.type);
        }
        const auto &generic = *operation.generic;
        if (generic.signature)
        {
            const auto &contract = generic.signature->subclass;
            if (types.size() + 1 != contract.size()) fail(node, "wrong argument count for " + generic.name);
            const auto self = self_binding(*generic.signature, types.size(), [&](std::size_t i) { return types[i]; });
            for (std::size_t i = 0; i < types.size(); ++i)
                if (self || !self_parameter(contract[i]))
                    require(types[i], replace_self(contract[i], self.value_or(object)), *args[i].node);
        }
        else if (types.size() != generic.arity) fail(node, "wrong argument count for " + generic.name);
        Type result = never;
        for (const auto &tuple : cases(types)) result = join(result, dispatch_case(operation, tuple, node));
        return result;
    }

    bool applies(const StaticMethod &method, const std::vector<Type> &args) const
    {
        return std::ranges::equal(args, method.types, [&](const Type &arg, const Type &parameter) {
            return subtype(arg, parameter);
        });
    }

    // The methods that run for arguments of these types: the most specific
    // method that certainly applies, and any narrower one the values may
    // reach instead.
    Type dispatch_case(StaticGeneric &operation, const std::vector<Type> &args, const Node &node)
    {
        const StaticMethod *winner = nullptr;
        for (const bool class_methods : {false, true})
        {
            std::vector<const StaticMethod *> candidates;
            for (const auto &method : operation.methods)
                if (method.class_method == class_methods && applies(method, args)) candidates.push_back(&method);
            if (candidates.empty()) continue;
            std::vector<TypedMethod> views;
            for (const auto *candidate : candidates) views.push_back({candidate->types, {}});
            std::vector<const TypedMethod *> pointers;
            for (const auto &view : views) pointers.push_back(&view);
            bool ambiguous = false;
            const auto *best = most_specific(pointers, [&](std::size_t, const Type &left, const Type &right) {
                return subtype(left, right);
            }, ambiguous);
            if (!best) fail(node, "ambiguous methods for " + operation.generic->name + " on " + arguments_text(args));
            winner = candidates[static_cast<std::size_t>(best - views.data())];
            break;
        }
        if (!winner)
        {
            if (const auto result = required(operation, args)) return *result;
            fail(node, "no applicable method for " + operation.generic->name + " on " + arguments_text(args));
        }
        auto result = method_result(*winner, args, node);
        if (!winner->class_method)
            for (const auto &method : operation.methods)
            {
                if (&method == winner || method.class_method || applies(method, args)) continue;
                std::vector<Type> narrowed;
                bool reachable = true;
                for (std::size_t i = 0; i < args.size() && reachable; ++i)
                {
                    narrowed.push_back(meet(args[i], method.types[i]));
                    reachable = subtype(method.types[i], winner->types[i]) && narrowed.back() != never;
                }
                if (reachable) result = join(result, method_result(method, narrowed, node));
            }
        return result;
    }

    // A value of a class type has a method for each generic the class
    // requires, with the receiver in the generic's one Self position.
    std::optional<Type> required(const StaticGeneric &operation, const std::vector<Type> &args) const
    {
        const auto &signature = operation.generic->signature;
        if (!signature) return std::nullopt;
        const auto &contract = signature->subclass;
        const auto selves = std::ranges::count_if(contract | std::views::take(args.size()),
                                                  [](const Type &type) { return self_parameter(type) != nullptr; });
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            const bool receiver = selves ? selves == 1 && contract[i].name == "Self" : args.size() == 1;
            if (!receiver) continue;
            const auto requires_operation = [&](const auto &requires_operation, const Class &klass) -> bool {
                return std::ranges::find(klass.requirements, operation.generic) != klass.requirements.end() ||
                       std::ranges::any_of(klass.capabilities, [&](const ClassRef &base) {
                           return requires_operation(requires_operation, *base);
                       });
            };
            const auto members = args[i].name == "Intersection" ? args[i].subclass : std::vector<Type>{args[i]};
            for (const auto &member : members)
            {
                const auto klass = member.subclass.empty() ? declared_class(member.name) : nullptr;
                if (klass && requires_operation(requires_operation, *klass)) return replace_self(contract.back(), args[i]);
            }
        }
        return std::nullopt;
    }

    Type method_result(const StaticMethod &method, const std::vector<Type> &args, const Node &node)
    {
        std::vector<std::optional<Type>> bound;
        for (std::size_t i = 0; i < args.size(); ++i) bound.emplace_back(meet(args[i], method.types[i]));
        return specialize(*method.lambda, 1, method.module, 0, std::move(bound), node);
    }

    // ----------------------------------------------------------- primitives

    bool match(const Type &pattern, const Type &actual, std::map<std::string, Type> &bound) const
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

    Type substitute(const Type &pattern, const std::map<std::string, Type> &bound) const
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

    Type signature_call(const Primitive &primitive, const std::vector<Type> &args, const Node &node) const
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

    Type primitive_call(const Primitive &primitive, const Node &node, Scope &scope, const Type *expected)
    {
        const auto &p = node.children;
        const std::string_view op = primitive.name;
        if (primitive.arity >= 0 && p.size() != static_cast<std::size_t>(primitive.arity) + 1)
            fail(node, "wrong argument count for " + std::string(op));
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

    // The general type of a value: a reference made without a declared type
    // holds any value of it, as any number for a number and any list for an
    // empty list.
    Type general(const Type &type) const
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

    // The fields of a record or struct type, by name.
    std::optional<std::map<std::string, Type>> fields_of(const Type &type) const
    {
        const auto plain = expand(type);
        std::map<std::string, Type> fields;
        if (field_record(plain))
        {
            for (const auto &field : plain.subclass) fields.emplace(field.name.substr(1), field.subclass.front());
            return fields;
        }
        const auto klass = plain.subclass.empty() ? class_named(plain.name) : nullptr;
        if (!klass || !has_fields(*klass)) return std::nullopt;
        const auto add = [&](const auto &add, const Class &current) -> void {
            if (current.fields)
                for (const auto &field : *current.fields)
                    fields.try_emplace(field.name.name, field.annotation.value_or(object));
            for (const auto &base : current.capabilities) add(add, *base);
        };
        add(add, *klass);
        return fields;
    }

    Type field_type(const Type &type, std::string_view name, const Node &where) const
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

    Type index(const Type &receiver, const Type &key, const Node &node) const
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

    // A record literal with only name = value entries has those fields;
    // any other has the keys and values its entries give it.
    Type record(const Node &entries, Scope &scope)
    {
        if (!is_list_form(entries)) return expression(entries, scope) == never ? never : named("Record");
        std::map<std::string, Type> fields;
        std::vector<Type> keys, values;
        for (const auto &entry : entries.children | std::views::drop(1))
        {
            if (pair_form(entry))
            {
                const auto name = symbol(entry.children[1]);
                keys.push_back(name.empty() ? expression(entry.children[1], scope) : named("Symbol"));
                values.push_back(expression(entry.children[2], scope));
                if (!name.empty()) fields.insert_or_assign(std::string(name), values.back());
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

    Type make_struct(const std::vector<Node> &p, Scope &scope)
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
        const bool literal = head(p[2]) == "record" && p[2].children.size() == 2;
        auto value = literal ? record(p[2].children[1], scope) : expression(p[2], scope);
        if (scope.dead) return never;
        if (literal) note(p[2], value);
        if (const auto fields = fields_of(value); fields && field_record(value))
        {
            const auto declared_fields = *fields_of(type);
            for (const auto &[name, field] : *fields)
            {
                const auto found = declared_fields.find(name);
                if (found == declared_fields.end()) fail(p[2], "undeclared field in class " + klass->name + ": " + name);
                require(field, found->second, p[2]);
            }
            for (const auto &[name, field] : declared_fields)
                if (!fields->contains(name)) fail(p[2], "missing field: " + name);
        }
        else require(value, type, p[2]);
        return type;
    }
};
}

void check_types(const std::vector<TypeModule> &modules, RecordExpressionType record)
{
    Checker(modules, std::move(record)).run();
}
std::vector<std::string> describe_definition_types(const std::vector<TypeModule> &modules,
                                                   std::span<const Node *const> definitions)
{
    Checker checker(modules, {});
    checker.run();
    std::vector<std::string> types;
    types.reserve(definitions.size());
    for (const auto *form : definitions) types.push_back(checker.describe_definition(*form));
    return types;
}

}
