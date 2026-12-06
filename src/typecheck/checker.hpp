#pragma once

#include "typecheck.hpp"
#include "../primitives.hpp"
#include "../runtime.hpp"

#include <map>
#include <set>
#include <unordered_map>

namespace maindo::typecheck_detail
{
inline Type named(std::string name, std::vector<Type> parameters = {})
{
    return {std::move(name), std::move(parameters)};
}

inline const Type object = named("Object");
inline const Type never = named("Never");
inline const Type none = named("Nothing");
inline const Type boolean = named("Boolean");
inline const Type integer = named("Int");
inline const Type real = named("Real");
inline const Type number = named("Number");
inline const Type text = named("String");
inline const Type syntax = named("Syntax");
inline const Type callable = named("Callable");
inline const Type generic_type = named("Generic");
inline const Type tuple = named("Tuple");
inline const Type falsy_values = named("Union", {none, boolean});

inline std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

// A call's head. A primitive reached as maindo.Core.name checks as itself.
inline std::string_view head(const Node &node)
{
    if (const auto name = core_member(node); !name.empty() && find_primitive(name)) return name;
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front()) : "";
}

inline bool pair_form(const Node &node)
{
    return node.type == Node::Type::List && node.lexeme == "=" && node.children.size() == 3;
}

// A closure type identifies a specific function body available to the checker.
inline bool closure_type(const Type &type)
{
    return type.name.starts_with("$fn");
}

// A record type that lists its fields, as (Record .name String .age Int).
inline bool field_record(const Type &type)
{
    return type.name == "Record" && !type.subclass.empty() && type.subclass.front().name.starts_with('.');
}

inline Type field_entry(std::string_view name, Type type)
{
    return named("." + std::string(name), {std::move(type)});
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

struct Branches;

// A local binding as the checker sees it at one point of the program: the
// type it can hold there, its declared type, and the write constraints
// imposed by possible live borrows and active type guards.
struct Var
{
    Type type;
    std::shared_ptr<const Type> annotation{};
    bool global = false;
    // A binding an eval program receives from the code that runs it.
    bool imported = false;
    std::vector<Type> borrows{};
    std::map<const Node *, Type> guards{};
    // Whether a branch has found the value true (1) or false (-1).
    int truth = 0;
    // Type refinements implied by this binding while the relevant values are unchanged.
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

// A function definition available for static checking, with the types
// of its captured bindings if it is a closure.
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
    Checker(const std::vector<TypeModule> &sources, RecordExpressionType record);
    void run();
    std::string describe_definition(const Node &form);

private:
    RecordExpressionType record_type;
    std::map<const Node *, const Node *> method_candidates;
    friend void maindo::check_types(const std::vector<TypeModule> &, RecordExpressionType, RecordMethodCandidate);
    std::vector<Module> modules;
    mutable std::size_t current = 0;
    const EvalTypeScope *procedure_scope = nullptr;
    const SourceText *procedure_document = nullptr;
    std::size_t procedure_module = 0;
    std::map<const Node *, std::size_t> module_of;
    std::map<std::pair<std::size_t, std::string>, Global> globals;
    std::map<std::string, const Node *, std::less<>> global_types;
    std::map<std::string, const Node *, std::less<>> global_classes;
    mutable std::map<const Node *, StaticGeneric> generics;
    mutable std::map<const Node *, ClassRef> classes;
    std::map<const Node *, std::vector<Parameter>> parameter_cache;
    std::vector<Closure> closures{Closure{}};
    std::map<std::string, std::size_t> closure_ids;
    std::map<std::string, Type> memo;
    std::vector<Frame> frames;
    std::map<const Node *, Type> recorded;
    std::map<const Node *, Type> results;
    // The result of each argument types a body was checked with, for each
    // closure of the definition that captures bindings (0 for none).
    struct Proof
    {
        std::vector<Type> arguments;
        Type result;
    };
    std::map<const Node *, std::map<std::size_t, std::map<std::string, Proof>>> proofs;
    Type runtime_signature(const Node &definition, const Type &result);
    std::map<const Node *, std::set<std::string>> mentioned;
    bool restart = false;
    // Methods of classes built while the program runs, checked for any arguments.
    std::vector<std::pair<const Node *, std::size_t>> dynamic_methods;
    mutable std::string closure_failure;

    // The innermost expression being checked that has a source position.
    mutable const Node *located = nullptr;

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

    // The method command expands to (register-typed-method operation types
    // (lambda parameters... body)), or for an untyped method on a class to
    // (register-method class operation (lambda receiver parameters... body)).
    struct MethodForm
    {
        const Node *operation;
        const Node *lambda;
        const Node *klass = nullptr;
    };

    struct Argument
    {
        const Node *node;
        std::string label;
        Type type;
    };

    [[noreturn]] void fail(const Node &node, std::string message) const;
    std::string show(const Type &type, bool summarize_closures = false) const;

    const Node *definition(const Node &callee) const;
    std::optional<Type> module_value(const Node &node);
    const Node *definition(std::string_view name) const;
    bool own(const Node &form) const;
    std::size_t owner(const Node &form) const;
    static bool binding_form(const Node &form);
    static const Node *type_declaration(const Node &binding);
    const Node *declaration(std::string_view prefix, std::string_view name,
                            const std::map<std::string, const Node *, std::less<>> &fallback) const;
    const Type *named_type(std::string_view name) const override;
    ClassRef declared_class(std::string_view name) const override;
    bool closure_subtype(const Type &actual, const Type &expected) const override;
    ClassRef static_class(const Node &binding) const;
    StaticGeneric *generic(const Node &callee) const;
    std::span<const Node> top_forms(std::size_t m) const;
    void index_module(std::size_t m);
    void scan_functions(const Node &node, bool in_function, std::size_t m);
    static std::optional<MethodForm> method_form(const Node &node);
    void forbid_nested_methods(const Node &node) const;
    void collect_methods(std::size_t m);
    void check_module(std::size_t m);
    void check_method(const MethodForm &method, const Node &form, std::size_t m);
    Global *global_of(const Node &binding);
    Type read_global(const Node &binding);
    void assign_global(Global &global, const Type &value, const Node &where, const Scope &scope);

    static std::size_t hash_type(const Type &type);
    static bool mentions_closure(const Type &type);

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

    bool subtype(const Type &actual, const Type &expected) const;
    void require(const Type &given, const Type &expected, const Node &where) const;
    Type expand(const Type &type) const;
    Type unite(const std::vector<Type> &types) const;
    Type join(const Type &left, const Type &right) const;

    template <class Map>
    Type unite_each(const std::vector<Type> &members, Map map) const
    {
        std::vector<Type> result;
        for (const auto &member : members) result.push_back(map(member));
        return unite(result);
    }

    std::string kind(const Type &type) const;
    bool disjoint(const Type &left, const Type &right) const;
    Type meet(const Type &left, const Type &right) const;
    Type minus(const Type &left, const Type &right) const;
    bool tests_signature(const Type &type) const;
    bool holds_functions(const Type &type) const;
    Type truthy(const Type &type) const;
    Type falsy(const Type &type) const;
    Type general(const Type &type) const;
    std::optional<std::map<std::string, Type>> fields_of(const Type &type) const;
    Type field_type(const Type &type, std::string_view name, const Node &where) const;
    Type index(const Type &receiver, const Type &key, const Node &node) const;
    Type record(const Node &entries, Scope &scope);
    Type make_struct(const std::vector<Node> &p, Scope &scope);

    static void kill(Scope &scope);
    Scope merge(const Scope &left, const Scope &right) const;
    static bool same(const Scope &left, const Scope &right);
    static void close_block(Scope &scope, Block &block);
    static void narrow(Scope &scope, std::string_view name, const Type &type, int truth = 0);
    Branches branch(const Node &node, Scope scope);
    void narrow_path(Scope &scope, const Node &target, const std::function<Type(const Type &)> &narrowing,
                     const Node *guard = nullptr);
    Type refine(const Type &type, std::span<const std::string> path, const Type &narrowed) const;
    static void restore_guards(Scope &scope, const Vars &before);
    Type choose(const Node &node, Scope &scope, const Type *expected);
    Type loop(const Node &node, Scope &scope);
    Type catch_raised(const std::vector<Node> &p, Scope &scope);

    void note(const Node &node, const Type &type);
    Type expression(const Node &node, Scope &scope, const Type *expected = nullptr, bool precise = false);
    Type infer(const Node &node, Scope &scope, const Type *expected);
    Type name_type(const Node &node, Scope &scope);
    Type definition_type(const Node &form, const Node &where);
    Type block(const Node &node, Scope &scope, const Type *expected);

    Type bind_local(const std::vector<Node> &p, Scope &scope);
    void trace(Scope &scope, const std::string &name, const Type &type) const;
    static bool conditional(const Node &node);
    Type bind(const Node &node, Scope &scope, std::string_view op);
    static std::pair<std::string, std::vector<std::string>> field_path(const Node &target);
    Type assigned_type(const Type &previous, const Type &value, const Node &where, std::string_view op);
    Type with_field(const Type &type, std::span<const std::string> path, const Type &value, const Node &where, std::string_view op);
    Type set_field(const std::vector<Node> &p, Scope &scope, std::string_view op = "$set-field");
    void check_write(const Var &binding, const Type &value, const Node &where) const;
    Type after_write(const Var &binding, Type value) const;
    Type borrow(std::string_view op, const Node &target, Scope &scope);
    Type referent(const Type &reference, const Node &where) const;

    static std::vector<std::optional<Type>> declared_arguments(const std::vector<Parameter> &parameters);
    const std::vector<Parameter> &parameters(const Node &definition, std::size_t first);
    std::size_t closure_id(const Node &definition, std::size_t first, std::size_t module, Vars captured,
                           std::string label);
    Type closure_of(const Node &definition, std::size_t first, std::size_t module, Vars captured, std::string label);
    const std::set<std::string> &mentions(const Node &node);
    std::string location(const Node &node) const;
    Type lambda(const Node &node, Scope &scope);
    bool closure_conforms(const Type &actual, const Type &expected);
    static std::string key_of(const Node &definition, std::size_t closure, const std::vector<std::optional<Type>> &args);
    std::string label_of(const Node &definition, std::size_t closure) const;
    Type specialize(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                    std::vector<std::optional<Type>> args, const Node &site);
    Type check_body(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                    const std::vector<std::optional<Type>> &args);
    std::vector<Argument> argument_list(const std::vector<Node> &p, Scope &scope,
                                        const std::vector<Parameter> *parameters = nullptr);
    std::vector<std::optional<Type>> bind_arguments(const std::vector<Parameter> &parameters,
                                                    const std::vector<Argument> &args, const Node &node,
                                                    std::string_view name) const;
    Type call_definition(const Node &definition, std::size_t first, std::size_t module, std::size_t closure,
                         const std::vector<Argument> &args, const Node &node, std::string_view name);
    Type call_value(const Type &type, const std::vector<Argument> &args, const Node &node);
    Type call(const Node &node, std::string_view op, bool local, Scope &scope, const Type *expected);

    std::vector<std::vector<Type>> cases(const std::vector<Type> &args) const;
    std::string arguments_text(const std::vector<Type> &args) const;
    Type dispatch(StaticGeneric &operation, const std::vector<Argument> &args, const Node &node);
    bool applies(const StaticMethod &method, const std::vector<Type> &args) const;
    Type dispatch_case(StaticGeneric &operation, const std::vector<Type> &args, const Node &node,
                       const Node *&candidate);
    std::optional<Type> required(const StaticGeneric &operation, const std::vector<Type> &args) const;
    Type method_result(const StaticMethod &method, const std::vector<Type> &args, const Node &node);

    static Type primitive_value(const Primitive &primitive);
    bool match(const Type &pattern, const Type &actual, std::map<std::string, Type> &bound) const;
    Type substitute(const Type &pattern, const std::map<std::string, Type> &bound) const;
    Type signature_call(const Primitive &primitive, const std::vector<Type> &args, const Node &node) const;
    Type primitive_call(const Primitive &primitive, const Node &node, Scope &scope, const Type *expected);
};
}
