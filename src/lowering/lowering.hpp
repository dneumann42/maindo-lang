#pragma once

#include "../eval_internal.hpp"

#include "../compiler.hpp"
#include "../runtime.hpp"
#include "../reader.hpp"
#include "../typecheck/typecheck.hpp"
#include "../primitives.hpp"
#include "../native_int.hpp"
#include "../value_abi.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <sstream>

namespace owl::lowering_detail
{
using llvm_ir::Block;
using llvm_ir::Function;
using llvm_ir::Value;
using IRType = llvm_ir::Type;

inline std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

inline std::string_view head(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front())
                                                                 : std::string_view{};
}

// The entry library's name starts with @ so require cannot spell it.
// Diagnostics show the name the user wrote.
inline std::string shown(std::string_view key)
{
    return std::string(key.starts_with('@') ? key.substr(1) : key);
}

// A capitalized name reads as a type literal, so capitalized module and
// class names come from its annotation.
inline std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return symbol(node);
}

// A module or library name, which may also be spelled as text.
inline std::string_view name_of(const Node &node)
{
    return node.type == Node::Type::String ? std::string_view(node.lexeme) : term_name(node);
}

inline void check(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

inline bool pair_form(const Node &node)
{
    return node.type == Node::Type::List && node.lexeme == ":" &&
           node.children.size() == 3 && head(node) == ":";
}

// A call argument written as (name : value) with a bare symbol key names a
// parameter. Any other argument, including a pair value, is positional.
inline std::string_view argument_name(const Node &node)
{
    return pair_form(node) ? symbol(node.children[1]) : std::string_view{};
}

inline bool has_named_arguments(const std::vector<Node> &parts)
{
    return parts.size() > 1 && std::any_of(parts.begin() + 1, parts.end(),
                                           [](const Node &part) { return !argument_name(part).empty(); });
}

struct Scope;
struct Space;
struct Target
{
    Block &block;
    Value result;
    std::size_t depth;
    bool explicit_return = false;
};

struct Scope
{
    std::map<std::string, Value, std::less<>> slots;
    // Null outside procedures, where bindings may be exposed to the caller.
    const std::set<std::string_view, std::less<>> *addressed_bindings = nullptr;
    const std::set<std::string_view, std::less<>> *local_reference_candidates = nullptr;
    std::set<std::string, std::less<>> local_references;
    bool needs_slot(std::string_view name) const
    {
        return !addressed_bindings || addressed_bindings->contains(name);
    }
    std::map<std::string, Type, std::less<>> annotations;
    std::set<std::string, std::less<>> definitions;
    bool top_level = false;
    Target *target = nullptr;
    const Space *space = nullptr;
    const SourceText *document = nullptr;
    // Present when the program runs with an eval environment. Top-level
    // bindings are written back to it, and environment_names lists which
    // slots were imported from it.
    std::optional<Value> environment;
    std::uint64_t defining_environment = 0;
    std::set<std::string, std::less<>> environment_names;
    // The bindings an eval program receives from the code that runs it,
    // with the types the program was checked with.
    std::map<std::string, Type, std::less<>> imported_types;
};

struct Parameter
{
    std::string name;
    const Node *fallback = nullptr;
    std::shared_ptr<const Type> annotation;
    // A command's last parameter may end in ... to collect the remaining forms.
    bool rest = false;
};

struct Definition
{
    const Node *body;
    std::vector<Parameter> parameters;
    const Space *space = nullptr;
    const SourceText *document = nullptr;
    std::uint64_t defining_environment = 0;
};

struct Entry
{
    const Space *space;
    std::string name;
    const Node *form;
    std::optional<Definition> definition;
    Function *function = nullptr;

    std::uint64_t native_id = 0;
    // Defined by eval or REPL input rather than by the module's source.
    bool overlay = false;

    bool is_command() const { return definition && is_command_declaration(head(*form)); }
    bool is_value() const { return !definition; }
};

struct Space
{
    const SourceModule *source = nullptr;
    Node program;
    std::string key;
    std::string storage_key;
    std::string linkage_key;
    bool already_linked = false;
    const NativeEmission::Module *native = nullptr;
    std::map<std::string, Entry, std::less<>> entries;
    std::map<std::string, const Entry *, std::less<>> imports;
    std::map<std::string, const Space *, std::less<>> aliases;
    std::map<std::string, std::string, std::less<>> foreign;
    std::map<std::string, const Entry *, std::less<>> exports;
    std::vector<const Space *> dependencies;
    Function *initialize = nullptr;
};

using GenericBinding = std::pair<const Space *, std::string>;

struct IntegerFunction
{
    const Definition *definition;
    IntPlan::Names names;
    IntPlan plan;
    Function *native = nullptr;
    // A method's checked entry: its native function, or null when its
    // operator guards or generic sites do not hold right now.
    Function *checked = nullptr;
    // The global holding the dispatch generation in which checked last passed.
    std::optional<Value> checked_generation{};
};

struct Code
{
    Function &function;
    Block *block;
    std::vector<Value> locals;
    bool returned = false;
    Block *unwind = nullptr;
    const SourceText *document = nullptr;
    std::uint32_t offset = no_offset;
    std::string_view function_name{};
};

class Lowering
{
public:
    // A compile-time Lowering builds a library of commands. It compiles only
    // the functions those commands reach and never runs a module's top-level
    // code unless a command reads one of its values.
    enum class Mode { Program, CommandLibrary };

    explicit Lowering(bool enable_eval, Mode mode = Mode::Program)
        : eval_enabled(enable_eval), compile_time(mode == Mode::CommandLibrary) {}

    std::string compile(const SourceLibrary &library, const Bindings &bindings, const Node *overlay,
                        const SourceText *overlay_source, const Bindings *environment = nullptr,
                        SourceDeclarations *declarations = nullptr, const NativeEmission *emission = nullptr,
                        List *module_exports = nullptr);

private:
    enum class LinkPhase { BeforeExpansion, AfterExpansion };

    void prepare_modules(const SourceLibrary &library);
    void link_modules(Space &active, LinkPhase phase);
    void expand_modules(const Space &active, Node &overlay);
    void warm_command_cache();
    void stage_eval_declarations(const Space &active, SourceDeclarations &declarations);
    void collect_generic_bindings(const Space &active, const Node *overlay);
    void lower_entry(const Space &active, const Bindings &bindings, const Bindings *environment);
    void lower_reachable_definitions();

    void version_nominal_types(Node *overlay);

    // Checks the program and every module it reaches, including the
    // built-in ones, before any code is emitted.
    void inspect_exports(const Space &active, List &exports);

    // The types of the names an eval environment supplies, as its values have them.
    void record_environment_types(const Bindings *environment);

    void check_program(const Space &active, const Node *overlay, const Bindings &bindings,
                       const SourceText *overlay_source, const Bindings *environment,
                       std::span<const Node *const> definitions = {}, std::vector<std::string> *types = nullptr);

    static IRType ptr() { return IRType::pointer(); }
    static IRType i64() { return IRType::integer(64); }
    static Value size(std::size_t n) { return Value::unsigned_int(i64(), n); }
    static Value null() { return Value::null_pointer(); }

    void program_body(Function &function, const Space &space, const Node &program,
                      const Bindings &bindings, const SourceText *document,
                      const Bindings *environment = nullptr, bool module_body = false);

    static bool directive(std::string_view name);

    template<class Operation>
    static void at_form(const SourceText *document, const Node &form, std::string_view stage,
                        Operation &&operation)
    {
        try { operation(); }
        catch (const Diagnostic &) { throw; }
        catch (const std::exception &error)
        {
            if (!document || document->name.empty()) throw;
            throw Diagnostic(error.what(), source_trace(*document, form.offset, stage),
                             std::current_exception());
        }
    }

    void register_definitions(Space &space, const Node &program, bool overlay);

    static bool integer_definition(const Definition &definition);
    static bool integer_signature(const Entry *entry);
    // Plans definition as a native integer function in scope. Any
    // same-module integer function may be a callee until inherit_callees
    // checks that it kept a native entry.
    std::optional<IntPlan> plan_integer_function(const Scope &scope, const Definition &definition,
                                                 const IntPlan::Names &parameters, const Entry *self);
    // Adds the operator guards and generic sites of plan's callees to its
    // own. False when a callee has no native entry, so plan cannot have one.
    bool inherit_callees(IntPlan &plan) const;
    // Gives a method's lambda a native integer entry when its body allows one.
    void plan_integer_method(const Scope &scope, const Definition &definition, const Function &function);

    // These forms are lowered before ordinary name resolution, so a
    // definition by one of their names could never be called.
    static bool compiler_form(std::string_view name);

    static bool native_call_name(std::string_view name) { return !compiler_form(name); }

    void prepare_integer_functions();

    void finish_integer_functions();

    void native_integer_entry(Code &code, const Scope &scope);
    // Whether entry's operator guards and generic sites hold, filling the sites.
    Value integer_entry_ready(Block &block, const IntegerFunction &entry);
    void checked_integer_entry(Function &function);

    void compile_procedures(const Space &space);

    const Entry *own(const Space &space, std::string_view name) const;

    const Entry *resolve(const Scope &scope, std::string_view name) const;

    const Entry *find_entry(const Scope &scope, std::string_view name) const;

    Space *find_module(std::string_view library, std::string_view name, const Space *caller = nullptr);

    const Space *find_module(std::string_view library, std::string_view name, const Space *caller = nullptr) const;
    // The error for a module name that does not resolve, listing the modules
    // the library does have.
    std::string unknown_module(std::string_view library, std::string_view shown) const;

    // A name bound in scope or in its module, which then cannot name a
    // module or library.
    bool bound(const Scope &scope, std::string_view name) const;

    std::string_view foreign(const Scope &scope, const Node &node) const;

    const Space *module_ref(const Scope &scope, const Node &node) const;

    const Entry *member(const Scope &scope, const Node &node, const Space **owner = nullptr,
                        bool preliminary = false) const;

    // Resolve owl.Core.name to a primitive when Core has no declaration
    // for that name. The qualified spelling prevents bindings at the call
    // site from shadowing the primitive in command expansions.
    std::string_view core_primitive(const Scope &scope, const Node &callee) const;

    // The names that declare name: the name itself and its class and type
    // companions, as far as names has them.
    static std::vector<std::string> declared_names(const std::map<std::string, const Entry *, std::less<>> &names,
                                                   std::string_view name);

    Space *directive_module(const Space &space, const Node &name);
    void link_requirements(Space &space, const Node &program);
    void link_exports(Space &space, bool preliminary);

    void link_directives(Space &space, const Node &program, bool preliminary);

    // nothing, true and false always read as literals, so binding them
    // would have no effect.
    static void check_bindable(std::string_view name);

    static Definition define(const std::vector<Node> &parts, std::size_t first,
                             bool allow_defaults = true);

    std::optional<Value> emit_call(Code &code, const Function &function, const std::vector<Value> &args);
    Value emit_call_pointer(Code &code, Value target, const std::vector<Value> &args);

    // A program that can evaluate code calls a project module's functions
    // through cells that redefinition updates. Built-in modules and command
    // libraries call their functions directly.
    bool live_mode() const { return eval_enabled && !compile_time; }
    bool live(const Entry &entry) const;
    static std::string live_key(const Entry &entry) { return entry.space->key + "." + entry.name; }
    // The function that calls entry's current definition.
    Function &live_trampoline(const Entry &entry);
    // Publishes the definitions of names, or of every function in space's source.
    void define_live_functions(Code &code, const Space &space,
                               const std::set<std::string, std::less<>> *names = nullptr);
    bool in_module_overlay() const { return native_emission && native_emission->in_module && eval_overlay; }

    std::optional<Value> call(Code &code, std::string_view name, IRType type, std::vector<Value> args);

    const std::vector<Value> &document_args(const SourceText *document);

    void trace_enter(Code &code, std::string_view name, const SourceText *document);

    void trace_site(Code &code);

    void trace_leave(Block &end);

    Value runtime(Code &code, std::string_view name, std::vector<Value> args = {});

    void effect(Code &code, std::string_view name, std::vector<Value> args);

    Value boolean(Code &code, Value value);

    Value literal_bytes(std::string_view text);

    static bool can_share_constant(const Object &value);

    Value constant(Code &code, const Object &value);

    Function *integer_primitive(const Primitive &primitive);

    Value primitive_call(Code &code, const Primitive &primitive, const std::vector<Value> &operands);

    // Lowers (ffi-call library symbol signature arguments...) to a direct
    // call with the C ABI the signature describes.
    Value ffi_call(Code &code, Scope &scope, const std::vector<Node> &parts);

    void cleanup(Code &code, std::size_t depth);

    Value sequence(Code &code, Scope scope, const std::vector<Node> &parts, bool top,
                   const Node **result_form = nullptr);

    // The value a literal node stands for: a number, text, a character, a
    // type, or one of the names nothing, true and false.
    static std::optional<Object> literal(const Node &node);

    // Lowers node in a copy of scope: the names it binds end with it.
    Value scoped(Code &code, Scope scope, const Node &node);

    // ($if condition then else), with else optional: the only branch.
    Value branch(Code &code, const Scope &scope, const Node &condition, const Node &then,
                 const Node *otherwise);

    Value catch_raised(Code &code, const Scope &scope, const std::vector<Node> &parts);

    // ---------------------------------------------------------------------
    // Expansion. A command is compiled like any other code and runs while the
    // program compiles: it receives its arguments as syntax and returns the
    // syntax that replaces the call. Expansion finishes before type checking.

    // The command a form calls: one defined in or imported into the space, or
    // Base's. Local bindings never shadow a command.
    const Entry *command_entry(const Space &space, const Node &form) const;

    // A command that takes no arguments, named alone on a line, is a call.
    // Only such commands: a value with a command's name stays a value.
    Node statement(const Space &space, Node node) const;

    Node expand(const Space &space, Node node, const std::shared_ptr<const SourceText> &document, unsigned depth = 0);

    // At file scope a command may return a block of declarations; its forms
    // join the file instead of opening a scope.
    void expand_top(const Space &space, Node form, const std::shared_ptr<const SourceText> &document, std::vector<Node> &out,
                    unsigned depth = 0);

    Node expand_program(const Space &space, const Node &program, const SourceText *document);

    // Use the call location for diagnostics on generated syntax without a location.
    static void locate(Node &node, std::uint32_t offset);

    Node run_command(const Entry &entry, const Node &form, const std::shared_ptr<const SourceText> &document, unsigned depth);

    void expand_call(const Entry &entry, const Node &form, const std::shared_ptr<const SourceText> &document,
                     unsigned depth, Node &result);

    // The commands a body runs while compiling: calls outside quoted syntax.
    static void compile_time_calls(const Node &node, std::set<std::string_view> &names);

    // Commands of one module compile together, in as few JIT images as their
    // uses of each other allow: a command whose body runs another command of
    // the same module waits for that command's batch.
    std::vector<const Entry *> command_batch(const Entry &command);

    // The loader renames user libraries called owl or std, so only the
    // compiled-in modules carry these names.
    static bool builtin_library(std::string_view name) { return name == "owl"; }

    bool hidden(const Entry &entry) const { return base && &entry == own(*base, ":"); }

    Object command_closure(const Entry &entry);

    static std::string stable_hash(std::string_view text);

    static std::string_view compiler_identity();

    static const std::string &builtin_identity();

    void procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures,
                   std::string_view name,
                   const std::map<std::string, Type, std::less<>> *captured_types = nullptr);

    static bool mentions(const Node &node, std::string_view name);

    // A procedure's runtime type: its declared types, with the result the
    // type checker found for an undeclared one.
    Type procedure_signature(const Definition &definition, const Node &form);

    // The module-level names a function's code reads, as CallableGlobal
    // entries: the names the clean eval scope would resolve differently.
    List code_globals(const Scope &scope, const Node &lambda) const;

    // The encoded CallableCode of a lambda in scope: its source, captured
    // variables, module, name, and globals.
    std::string code_metadata(const Scope &scope, const Node &lambda, const std::vector<std::string> &parameters,
                              std::string_view name) const;

    // Calls md_closure for a procedure made from lambda.
    Value make_closure(Code &code, const Scope &scope, const Node &lambda, Value procedure, Value captures,
                       Type signature, const std::vector<std::string> &parameters, std::string_view name,
                       Value native_int);

    // Registers the code of every function in space, so a saved value can
    // carry the functions its code calls.
    void register_module_code(Code &code, const Space &space);

    static bool generic_entry(const Entry &entry);
    std::optional<GenericBinding> generic_binding(const Scope &scope, const Node &callee,
                                                  const Entry *entry);

    // Calls a generic through a resolution cell: the method the cell holds
    // runs directly, and any other call takes md_invoke.
    Value cached_generic_call(Code &code, Scope &scope, const Node &node, Value callable);

    void record_numeric_method(Code &code, const GenericBinding &binding, const Scope &scope,
                               const Definition &definition, Function &function);

    Value closure(Code &code, const Scope &scope, const Node &lambda,
                  const std::optional<GenericBinding> &method = {});

    const std::pair<Value, Value> &eval_source();

    // A call reaches a function. A command library compiles each function it
    // reaches; a program compiles every function of each module it uses.
    void reach(Code &code, const Scope &scope, const Entry &entry);

    void compile_function(const Entry &entry);

    void use_space(const Space &space);

    void ensure(Code &code, const Scope &scope, const Space &space);

    Value global_slot(Code &code, const Scope &scope, const Entry &entry);

    // A value of the current module, which only its own code may rebind,
    // move or borrow.
    const Entry *module_binding(const Scope &scope, std::string_view name) const;

    // The slot of a local or of a value of the current module.
    std::optional<Value> binding_slot(Code &code, const Scope &scope, std::string_view name);

    std::optional<Value> environment_slot(Code &code, const Scope &scope, std::string_view name);

    void write_environment_slot(Code &code, const Scope &scope, std::string_view name, Value slot);

    Value entry_value(Code &code, const Scope &scope, const Entry &entry);

    Value module_value(Code &code, const Scope &scope, const Space &space);

    Value library_value(Code &code, const Scope &scope, std::string_view name);

    // The method command registers a lambda for a generic. Lowering the lambda
    // as that generic's method lets dispatch call it directly.
    Value primitive_argument(Code &code, Scope &scope, const std::vector<Node> &parts, std::size_t index);

    void push_arguments(Code &code, Scope &scope, Value args, const std::vector<Node> &parts);

    llvm_ir::Address stack_arguments(Code &code, Scope &scope, const std::vector<Node> &parts);
    Value tag_arguments(Code &code, const llvm_ir::Address &storage);
    Value direct_arguments(Code &code, Scope &scope, const std::vector<Node> &parts,
                           std::size_t arity);

    Value expression(Code &code, Scope &scope, const Node &node);

    Value lower_expression(Code &code, Scope &scope, const Node &node);
    Value local_initializer(Code &code, Scope &scope, std::string_view name, const Node &node);

    std::map<std::string, Value, std::less<>> literal_data;
    std::map<const Node *, const Node *> method_candidates;
    std::map<const Node *, Function *> native_methods;
    std::vector<std::function<void()>> pending_method_calls;
    void optimize_ast(const Node *overlay);
    std::set<const Node *> discarded_statements;
    std::map<const Node *, bool> constant_conditions;
    std::map<const Node *, Type> inferred_types;
    std::map<std::uint32_t, Function *> integer_primitives;
    std::set<GenericBinding> generic_bindings;

    llvm_ir::Module module;
    bool eval_enabled;
    bool numeric_aliases_possible = false;
    const SourceLibrary *source = nullptr;
    const NativeEmission *native_emission = nullptr;
    Function *native_entry = nullptr;
    const Node *eval_overlay = nullptr;
    const SourceDeclarations *staged_declarations = nullptr;
    std::map<std::string, Type, std::less<>> environment_types;
    const SourceText *eval_document = nullptr;
    std::map<const SourceText *, std::vector<Value>> documents;
    std::optional<std::pair<Value, Value>> packed_source;
    const Space *base = nullptr;
    const Space *core = nullptr;
    std::map<const Function *, IntegerFunction> integer_functions;
    std::map<unsigned, Function *> integer_guards;
    std::size_t next_integer_function = 0;
    // A generic a native region calls with Int arguments. Each site's entry
    // check stores the method it selected in the site's target global.
    struct IntegerSite
    {
        const Entry *generic;
        std::size_t arity;
    };
    std::vector<IntegerSite> integer_sites;
    Value integer_site_cell(unsigned site) { return module.pointer_global("owl.int-site." + std::to_string(site) + ".cell"); }
    Value integer_site_target(unsigned site) { return module.pointer_global("owl.int-site." + std::to_string(site) + ".target"); }
    // Method definitions outlive closure(), which planned them.
    std::deque<Definition> method_definitions;
    std::set<const Space *> linking, linked;
    std::vector<Space> spaces;
    std::set<const Space *> queued_modules;
    std::vector<const Space *> pending_modules;
    bool compile_time;
    std::map<const Entry *, Object> command_closures;
    std::set<const Entry *> compiling_commands;
    std::deque<Node> expanded_definitions;
    std::vector<const Entry *> pending_functions;
    std::set<const Entry *> queued_functions;
    std::size_t next_lambda = 0;
    std::size_t next_resolution_cell = 0;
    std::map<std::string, Function *, std::less<>> live_trampolines;
    // The names an in-module overlay defines.
    std::set<std::string, std::less<>> overlay_definitions;
};
}
