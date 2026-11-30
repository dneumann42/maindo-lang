#include "eval_internal.hpp"

#include "compiler.hpp"
#include "runtime.hpp"
#include "reader.hpp"
#include "typecheck.hpp"
#include "primitives.hpp"
#include "native_int.hpp"
#include "value_abi.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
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

// A capitalized name reads as a type literal, so capitalized module and
// class names come from its annotation.
std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return symbol(node);
}

void check(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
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

struct Static
{
    Object value;
    std::shared_ptr<const Scope> caller;
};

std::optional<std::vector<Object>> syntax_items(const Static &syntax)
{
    if (!syntax.caller) return {};
    if (const auto *list = syntax.value.get_if<List>()) return list->items;
    if (const auto *block = syntax.value.get_if<Node>(); block && head(*block) == "do")
        return std::vector<Object>(block->children.begin() + 1, block->children.end());
    return {};
}

struct Scope
{
    std::map<std::string, Value, std::less<>> slots;
    std::map<std::string, Type, std::less<>> annotations;
    std::map<std::string, Static, std::less<>> syntax;
    Target *target = nullptr;
    bool command = false;
    const Space *space = nullptr;
    const SourceText *document = nullptr;
    // Present when the program runs with an eval environment. Top-level
    // bindings are written back to it, and environment_names lists which
    // slots were imported from it.
    std::optional<Value> environment;
    std::set<std::string, std::less<>> environment_names;
    // Set on the snapshot of the scope a command was called from. Code spliced
    // into that snapshot at the call level binds new names in `live`, so they
    // stay visible after the expansion. live_top marks a file-scope statement.
    Scope *live = nullptr;
    const Function *live_function = nullptr;
    unsigned live_branch = 0;
    bool live_top = false;
    // In a command body: the scope the command was called from, for in-caller.
    std::shared_ptr<const Scope> caller_context;
};

struct Parameter
{
    std::string name;
    const Node *fallback = nullptr;
    std::shared_ptr<const Type> annotation;
};

bool pair_form(const Node &node)
{
    return node.type == Node::Type::List && node.lexeme == "=" &&
           node.children.size() == 3 && head(node) == "=";
}

struct Definition
{
    const Node *body;
    std::vector<Parameter> parameters;
    const Space *space = nullptr;
    const SourceText *document = nullptr;
};

struct Entry
{
    const Space *space;
    std::string name;
    const Node *form;
    std::optional<Definition> definition;
    Function *function = nullptr;

    bool is_command() const { return definition && !function; }
    bool is_value() const { return !definition; }
};

struct Space
{
    const SourceModule *source = nullptr;
    Node program;
    std::string key;
    std::map<std::string, Entry, std::less<>> entries;
    std::map<std::string, const Entry *, std::less<>> imports;
    std::map<std::string, const Space *, std::less<>> aliases;
    std::map<std::string, std::string, std::less<>> foreign;
    std::map<std::string, const Entry *, std::less<>> exports;
    std::vector<const Space *> dependencies;
    Function *initialize = nullptr;
};

using GenericBinding = std::pair<const Space *, std::string>;

struct MethodCandidate
{
    Function *function;
    std::vector<Type> parameters;
};

struct IntegerFunction
{
    const Definition *definition;
    IntPlan::Names names;
    IntPlan plan;
    Function *native = nullptr;
};

struct DispatchSite
{
    GenericBinding binding;
    std::vector<Type> arguments;
    Function *wrapper;
};

enum class Numeric { Unknown, Int, Real, Number };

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
    std::optional<std::pair<Value, Numeric>> numeric_result{};
    // Runtime branches entered so far: when bodies, loops, and catch blocks.
    unsigned branch = 0;
    // Slots bound in a command's caller, waiting for that expansion to finish
    // so the caller's block owns them.
    std::vector<std::pair<const Scope *, Value>> escaped{};

    Value prove(Value value, Numeric kind)
    {
        numeric_result.emplace(value, kind);
        return value;
    }

    Numeric proof(const Value &value) const
    {
        return numeric_result && numeric_result->first == value ? numeric_result->second : Numeric::Unknown;
    }
};

class Lowering
{
public:
    explicit Lowering(bool enable_eval) : eval_enabled(enable_eval) {}

    std::string compile(const SourceLibrary &library, const Bindings &bindings, const Node *overlay,
                        const SourceText *overlay_source, const Bindings *environment = nullptr)
    {
        source = &library;
        numeric_aliases_possible = eval_enabled || !bindings.empty() || environment || overlay;
        Node expanded_overlay;
        if (overlay) expanded_overlay = *overlay;
        eval_overlay = overlay ? &expanded_overlay : nullptr;
        eval_document = overlay_source;
        const auto &builtins = builtin_modules();
        spaces.reserve(library.modules.size() + builtins.size());
        for (const auto &definition : library.modules)
            spaces.emplace_back().source = &definition;
        for (const auto &definition : builtins)
            if (!find_module(definition.library, definition.name))
                spaces.emplace_back().source = &definition;
        for (auto &space : spaces)
        {
            space.program = space.source->program;
            if (!space.source->name.empty())
            {
                space.key = space.source->library + ":" + space.source->name;
                space.initialize = &module.declare("maindo.init." + space.key, ptr());
            }
        }
        base = find_module("maindo", "Base");
        auto &active = spaces.at(library.entry);
        const auto link = [&](bool preliminary) {
            for (auto &space : spaces) register_definitions(space, space.program, false);
            if (eval_overlay) register_definitions(active, *eval_overlay, true);
            for (auto &space : spaces) link_exports(space, preliminary);
            for (auto &space : spaces) space.foreign.emplace("maindo", "maindo");
            for (auto &space : spaces) link_directives(space, space.program, preliminary);
            if (eval_overlay) link_directives(active, *eval_overlay, preliminary);
        };

        // Resolve declaration commands using the usual module and command bindings.
        // Their output can introduce names that only the final link can validate.
        link(true);
        std::vector<Node> expanded;
        expanded.reserve(spaces.size());
        for (const auto &space : spaces)
            expanded.push_back(expand_declarations(space, space.program, &space.source->source));
        auto next_overlay = eval_overlay ? expand_declarations(active, *eval_overlay, eval_document) : Node{};
        linked.clear();
        for (std::size_t i = 0; i < spaces.size(); ++i)
        {
            auto &space = spaces[i];
            space.entries.clear();
            space.exports.clear();
            space.imports.clear();
            space.aliases.clear();
            space.foreign.clear();
            space.dependencies.clear();
            space.program = std::move(expanded[i]);
        }
        expanded_overlay = std::move(next_overlay);
        overlay = eval_overlay;
        link(false);
        const auto check_program = [&](const Space &space, const Node &program, const SourceText *document) {
            Scope scope;
            scope.space = &space;
            check_types(program, document, [&](const Node &callee) -> const Node * {
                const auto name = symbol(callee);
                const auto *entry = name.empty() ? member(scope, callee) : resolve(scope, name);
                return entry ? entry->form : nullptr;
            }, [&](const Node &expression, const Type &type) {
                inferred_types.insert_or_assign(&expression, type);
            });
        };
        for (std::size_t i = 0; i < library.modules.size(); ++i)
            check_program(spaces[i], spaces[i].program, &spaces[i].source->source);
        if (overlay) check_program(active, *overlay, overlay_source);
        const auto collect_local_generics = [&](const Space &space, const Node &program) {
            if (head(program) != "do") return;
            for (const auto &form : program.children)
                if (head(form) == ":=" && form.children.size() == 3 &&
                    head(form.children[2]) == "declare-generic")
                    generic_bindings.emplace(&space, symbol(form.children[1]));
        };
        for (const auto &space : spaces) collect_local_generics(space, space.program);
        if (overlay) collect_local_generics(active, *overlay);
        prepare_integer_functions();
        use_space(active);

        auto &entry = module.declare("maindo_entry", ptr(), {ptr()});
        if (active.initialize && !overlay)
        {
            Code code{entry, &entry.add_block(), {}};
            ensure(code, Scope{}, *base);
            code.block->ret(runtime(code, "md_start", {literal_bytes(active.key), active.initialize->address()}));
        }
        else
        {
            program_body(entry, active, overlay ? *overlay : active.program, bindings,
                         overlay ? overlay_source : &active.source->source, environment);
        }
        for (std::size_t i = 0; i < pending.size(); ++i)
        {
            const auto &space = *pending[i];
            compile_procedures(space);
            if (space.initialize)
                program_body(*space.initialize, space, space.program, {}, &space.source->source);
        }
        optimize_dispatch();
        finish_integer_functions();
        if (proven_annotation)
        {
            auto &body = proven_annotation->add_block();
            auto value = proven_annotation->parameter(0);
            if (numeric_aliases_possible)
            {
                auto &check = module.declare("md_check_annotation", ptr(), {ptr(), ptr(), i64()});
                value = *body.call(check, {value, proven_annotation->parameter(1),
                                           proven_annotation->parameter(2)});
            }
            body.ret(value);
        }
        return module.str();
    }

private:
    static IRType ptr() { return IRType::pointer(); }
    static IRType i64() { return IRType::integer(64); }
    static Value size(std::size_t n) { return Value::unsigned_int(i64(), n); }
    static Value null() { return Value::null_pointer(); }

    void program_body(Function &function, const Space &space, const Node &program,
                      const Bindings &bindings, const SourceText *document,
                      const Bindings *environment = nullptr)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        scope.space = &space;
        scope.document = document;
        code.function_name = space.source && !space.source->name.empty()
            ? std::string_view(space.source->name) : "<program>";
        trace_enter(code, code.function_name, document);
        // The eval environment sits at the top of the generated code: every
        // environment binding is imported before the program itself runs.
        if (environment) scope.environment = runtime(code, "md_eval_env");
        std::set<std::string, std::less<>> imported;
        if (environment)
            for (const auto &name : *environment) imported.insert(name.first);
        for (std::size_t i = 0; i < bindings.size(); ++i)
        {
            scope.slots.emplace(bindings[i].first,
                                runtime(code, "md_import", {function.parameter(0), size(i)}));
            if (imported.contains(bindings[i].first))
                scope.environment_names.insert(bindings[i].first);
        }
        if (!space.initialize || &program == eval_overlay) ensure(code, scope, *base);
        if (&program == &space.program)
            for (const auto *dependency : space.dependencies)
                ensure(code, scope, *dependency);
        auto result = runtime(code, "md_empty_slot");
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, program, head(program) == "do");
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        if (!code.escaped.empty()) throw std::logic_error("binding outlived its command expansion");
        code.block->jump(end);
        trace_leave(end);
        end.ret(result);
    }

    static bool directive(std::string_view name)
    {
        return name == "include" || name == "export" || name == "use" || name == "import" || name == "require";
    }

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

    void register_definitions(Space &space, const Node &program, bool overlay)
    {
        if (head(program) != "do") return;
        const auto *default_document = overlay ? eval_document : &space.source->source;
        std::set<std::string, std::less<>> seen;
        for (const auto &form : program.children)
        {
            const auto *document = default_document;
            if (!overlay && space.source && form.children.size() > 1)
            {
                const auto origin = space.source->definition_sources.find(symbol(form.children[1]));
                if (origin != space.source->definition_sources.end()) document = origin->second.get();
            }
            at_form(document, form, "definition", [&] {
                const auto kind = head(form);
                const bool procedure = is_command_declaration(kind) || kind == "fun";
                if (kind == ":=" && form.children.size() == 3 && head(form.children[1]) == ".")
                    return;
                const bool type_binding = kind == ":=" && form.children.size() == 3 &&
                                          head(form.children[2]) == "declare-type";
                const bool class_binding = kind == ":=" && form.children.size() == 3 &&
                                           symbol(form.children[1]).starts_with("$class-") &&
                                           head(form.children[2]) == "declare-class";
                const bool value = kind == ":=" && ((!space.key.empty() && !overlay) || class_binding || type_binding);
                if (!procedure && !value) return;
                const auto &parts = form.children;
                check(parts.size() >= 3 && !symbol(parts[1]).empty(), "invalid module definition");
                std::string name(symbol(parts[1]));
                auto existing = space.entries.find(name);
                if (value && existing != space.entries.end() && existing->second.is_value()) return;
                check(seen.insert(name).second && (overlay || existing == space.entries.end()),
                      "duplicate definition: " + name);
                Entry entry{&space, name, &form, {}, nullptr};
                if (procedure)
                {
                    entry.definition = define(parts, 2, kind == "fun");
                    entry.definition->space = &space;
                    entry.definition->document = document;
                    if (kind == "fun")
                    {
                        auto linkage = space.key.empty() ? name : space.key + "." + name;
                        entry.function = &module.declare("maindo.fun." + linkage, ptr(), {ptr(), ptr()});
                    }
                }
                space.entries.insert_or_assign(name, std::move(entry));
            });
        }
    }

    static bool integer_signature(const Entry *entry)
    {
        if (!entry || !entry->function) return false;
        const auto &definition = *entry->definition;
        const auto &result = definition.body->annotation;
        return (!result || exact_int(result) || *result == Type{"Number", {}}) &&
               std::ranges::all_of(definition.parameters, [](const Parameter &parameter) {
                   return parameter.annotation && !parameter.fallback &&
                       (exact_int(parameter.annotation) || *parameter.annotation == Type{"Number", {}});
               });
    }

    static bool native_call_name(std::string_view name)
    {
        // These forms are lowered before ordinary name resolution.
        static constexpr std::string_view forms[]{
            ".", "do", "exec", "syntax-call", "syntax-with-head", "quote", "read",
            "$eval-with-binding", "eval", ":=", "return", "when", "while", "catch-raised",
            "each-syntax", "lambda", "read-ref", "@", "write-ref", "@=", "ref", "&",
            "move", "emit-declarations", "fun", "$bind", "in-caller", "gensym"
        };
        return !directive(name) && !is_command_declaration(name) &&
               std::ranges::find(forms, name) == std::end(forms);
    }

    void prepare_integer_functions()
    {
        core = find_module("maindo", "Core");
        const bool builtin_base = base && std::ranges::none_of(source->modules, [&](const SourceModule &module) {
            return base->source == &module;
        });
        for (const auto &space : spaces)
        {
            Scope scope;
            scope.space = &space;
            const auto resolve_call = [&](std::string_view name, std::size_t arity) -> const Function * {
                const auto *callee = resolve(scope, name);
                return native_call_name(name) && integer_signature(callee) && callee->space == &space &&
                    callee->definition->parameters.size() == arity ? callee->function : nullptr;
            };
            const auto available = [&](std::string_view name, IntegerBinding binding) {
                const auto *target = resolve(scope, name);
                if (binding == IntegerBinding::Primitive) return !target;
                if (binding == IntegerBinding::Postfix)
                    return builtin_base && target && target == own(*base, name);
                return core && target && target == own(*core, name);
            };
            for (const auto &[name, entry] : space.entries)
            {
                if (!integer_signature(&entry)) continue;
                IntPlan::Names parameters;
                for (const auto &parameter : entry.definition->parameters)
                    parameters.push_back(parameter.name);
                if (auto plan = IntPlan::analyze(*entry.definition->body, parameters, resolve_call, available))
                    integer_functions.emplace(entry.function, IntegerFunction{
                        &*entry.definition, std::move(parameters), std::move(*plan)});
            }
        }

        // Drop callers of boxed-only functions and collect the operator guards
        // required by the whole native call graph, including recursive calls.
        bool changed;
        do
        {
            changed = false;
            for (auto it = integer_functions.begin(); it != integer_functions.end();)
            {
                auto &plan = it->second.plan;
                if (std::ranges::any_of(plan.calls, [&](const auto &call) {
                        return !integer_functions.contains(call.second);
                    }))
                {
                    it = integer_functions.erase(it);
                    changed = true;
                    continue;
                }
                auto operators = plan.operators;
                for (const auto &[node, callee] : plan.calls)
                    operators |= integer_functions.at(callee).plan.operators;
                changed |= operators != plan.operators;
                plan.operators = operators;
                ++it;
            }
        } while (changed);
    }

    void finish_integer_functions()
    {
        for (const auto &[boxed, entry] : integer_functions)
            if (entry.native)
                entry.plan.emit(*entry.native, *entry.definition->body, entry.names,
                                [&](const Function *callee) -> const Function & {
                                    return *integer_functions.at(callee).native;
                                });

        for (const auto &[operators, guard] : integer_guards)
        {
            auto *block = &guard->add_block();
            auto allowed = Value::boolean(true);
            if (numeric_aliases_possible)
                allowed = *block->call(module.declare("md_native_int_types", IRType::integer(1)));
            for (unsigned i = 0; i < integer_methods.size(); ++i)
            {
                if (!(operators & (1u << i))) continue;
                if (!integer_methods[i])
                {
                    allowed = Value::boolean(false);
                    break;
                }
                const auto name = core->key + "." + std::string(integer_generic(static_cast<IntegerOperator>(i)));
                auto &test = module.declare("md_native_int_operator", IRType::integer(1), {ptr(), ptr(), ptr()});
                const auto valid = *block->call(test, {literal_bytes(core->key), literal_bytes(name),
                                                       integer_methods[i]->address()});
                allowed = block->binary(llvm_ir::IntOp::And, allowed, valid);
            }
            block->ret(allowed);
        }
    }

    void native_integer_entry(Code &code, const Scope &scope)
    {
        auto found = integer_functions.find(&code.function);
        if (found == integer_functions.end()) return;
        auto &entry = found->second;
        std::vector<IRType> args(entry.names.size(), i64());
        args.push_back(ptr());
        entry.native = &module.declare("maindo.native-int." + std::to_string(next_integer_function++),
                                       i64(), std::move(args));
        entry.native->make_local();
        auto &guard = integer_guards[entry.plan.operators];
        if (!guard)
        {
            guard = &module.declare("maindo.native-int.guard." + std::to_string(entry.plan.operators),
                                    IRType::integer(1));
            guard->make_local();
        }

        auto &fast = code.function.add_block();
        auto &boxed = code.function.add_block();
        auto allowed = *code.block->call(*guard);
        for (auto name : entry.names)
        {
            const auto is_int = *call(code, "md_native_int_argument", IRType::integer(1),
                                       {scope.slots.find(name)->second});
            allowed = code.block->binary(llvm_ir::IntOp::And, allowed, is_int);
        }
        code.block->branch(allowed, fast, boxed);
        code.block = &fast;
        std::vector<Value> values;
        for (auto name : entry.names)
            values.push_back(*call(code, "md_unbox_integer", i64(), {scope.slots.find(name)->second}));
        auto failed = fast.stack_slot(IRType::integer(1));
        fast.store(Value::boolean(false), failed);
        values.push_back(failed.pointer());
        auto result = *fast.call(*entry.native, values);
        // A native region has no observable effects. Replay on failure to
        // report the original error and its source stack through the boxed path.
        auto &success = code.function.add_block();
        fast.branch(fast.load(failed), boxed, success);
        code.block = &success;
        auto value = runtime(code, "md_integer", {result});
        cleanup(code, 0);
        trace_leave(success);
        success.ret(value);
        code.block = &boxed;
    }

    void compile_procedures(const Space &space)
    {
        for (const auto &[name, entry] : space.entries)
            if (entry.function)
                procedure(*entry.function, *entry.definition, {}, name);
    }

    const Entry *own(const Space &space, std::string_view name) const
    {
        auto it = space.entries.find(name);
        return it == space.entries.end() ? nullptr : &it->second;
    }

    const Entry *resolve(const Scope &scope, std::string_view name) const
    {
        const auto *entry = find_entry(scope, name);
        // Base declares = only for its postfix spelling; the compiler implements it.
        return entry && base && entry == own(*base, "=") ? nullptr : entry;
    }

    const Entry *find_entry(const Scope &scope, std::string_view name) const
    {
        if (name.empty() || scope.slots.contains(name) || scope.syntax.contains(name)) return nullptr;
        if (scope.space)
        {
            if (auto *entry = own(*scope.space, name)) return entry;
            if (auto it = scope.space->imports.find(name); it != scope.space->imports.end()) return it->second;
        }
        if (auto it = base->exports.find(name); it != base->exports.end()) return it->second;
        return nullptr;
    }

    Space *find_module(std::string_view library, std::string_view name)
    {
        return const_cast<Space *>(std::as_const(*this).find_module(library, name));
    }

    const Space *find_module(std::string_view library, std::string_view name) const
    {
        const auto canonical = capital_name(name);
        for (const auto &space : spaces)
            if (space.source->library == library && space.source->name == canonical) return &space;
        return nullptr;
    }

    std::string_view foreign(const Scope &scope, const Node &node) const
    {
        if (!scope.space || scope.slots.contains(symbol(node)) || scope.syntax.contains(symbol(node)) ||
            own(*scope.space, symbol(node)) || scope.space->imports.contains(symbol(node)))
            return {};
        auto it = scope.space->foreign.find(symbol(node));
        return it == scope.space->foreign.end() ? std::string_view{} : it->second;
    }

    const Space *module_ref(const Scope &scope, const Node &node) const
    {
        if (!scope.space) return nullptr;
        if (head(node) == "." && node.children.size() == 3)
        {
            auto library = foreign(scope, node.children[1]);
            if (!library.empty())
            {
                auto *result = find_module(library, term_name(node.children[2]));
                check(result, "unknown module " + std::string(library) + "." +
                                  std::string(term_name(node.children[2])));
                return result;
            }
            return nullptr;
        }
        auto name = term_name(node);
        if (name.empty() || scope.slots.contains(name) || scope.syntax.contains(name) || own(*scope.space, name) || scope.space->imports.contains(name))
            return nullptr;
        if (auto it = scope.space->aliases.find(name); it != scope.space->aliases.end()) return it->second;
        return find_module(scope.space->source ? scope.space->source->library : "", name);
    }

    const Entry *member(const Scope &scope, const Node &node, const Space **owner = nullptr,
                        bool preliminary = false) const
    {
        if (head(node) != "." || node.children.size() != 3) return nullptr;
        auto *space = module_ref(scope, node.children[1]);
        if (!space) return nullptr;
        auto name = symbol(node.children[2]);
        const auto entry = space->exports.find(name);
        if (preliminary && entry == space->exports.end()) return nullptr;
        check(entry != space->exports.end(), "module " + space->key + " does not export " + std::string(name));
        if (owner) *owner = space;
        return entry->second;
    }

    static std::string_view name_of(const Node &node)
    {
        if (node.type == Node::Type::String) return std::string_view(node.lexeme);
        // Module names are capitalized, so they read as type literals.
        if (node.type == Node::Type::TypeLiteral && node.annotation)
            return node.annotation->name;
        return symbol(node);
    }

    void link_exports(Space &space, bool preliminary)
    {
        if (linked.contains(&space)) return;
        check(linking.insert(&space).second, "cyclic include of " + space.key);
        const auto &program = space.program;
        const auto *document = &space.source->source;
        for (const auto &form : program.children)
        {
            if (head(form) != "include") continue;
            at_form(document, form, "module linkage", [&] {
                const auto &parts = form.children;
                check(parts.size() == 2, "include expects a module name");
                auto *target = find_module(space.source->library, name_of(parts[1]));
                check(target, "unknown module " + syntax_text(parts[1]));
                link_exports(*target, preliminary);
                space.dependencies.push_back(target);
                for (const auto &[name, entry] : target->exports)
                {
                    auto [it, inserted] = space.imports.try_emplace(name, entry);
                    check(preliminary || inserted || it->second == entry || own(space, name),
                          "ambiguous include of " + name);
                }
            });
        }

        auto definitions = space.imports;
        for (const auto &[name, entry] : space.entries) definitions.insert_or_assign(name, &entry);
        bool explicit_exports = false;
        for (const auto &form : program.children)
        {
            if (head(form) != "export") continue;
            at_form(document, form, "module linkage", [&] {
                const auto &parts = form.children;
                check(parts.size() == 2 && head(parts[1]) == "list", "export expects a list of names");
                explicit_exports = true;
                for (std::size_t i = 1; i < parts[1].children.size(); ++i)
                {
                    std::string name(term_name(parts[1].children[i]));
                    const auto entry = definitions.find(name);
                    const auto shape = definitions.find("$class-" + name);
                    const auto type = definitions.find("$type-" + name);
                    check(preliminary || entry != definitions.end() || shape != definitions.end() ||
                          type != definitions.end(),
                          "cannot export undefined name " + name);
                    if (entry != definitions.end()) space.exports.insert(*entry);
                    if (shape != definitions.end()) space.exports.insert(*shape);
                    if (type != definitions.end()) space.exports.insert(*type);
                }
            });
        }
        if (!explicit_exports) space.exports = std::move(definitions);
        linking.erase(&space);
        linked.insert(&space);
    }

    void link_directives(Space &space, const Node &program, bool preliminary)
    {
        const auto *document = &program == eval_overlay ? eval_document : &space.source->source;
        for (const auto &form : program.children)
        {
            if (head(form) == "include" && &program == eval_overlay)
                at_form(document, form, "module linkage", [] {
                    throw std::runtime_error("include belongs in a source module");
                });
            if (head(form) != "require") continue;
            at_form(document, form, "module linkage", [&] {
                const auto &p = form.children;
                check(p.size() == 2 || (p.size() == 4 && symbol(p[2]) == "as"), "invalid require");
                auto library = name_of(p[1]);
                auto alias = p.size() == 4 ? symbol(p[3]) : library;
                check(!alias.empty(), "require expects a library name and a symbol alias");
                bool found = false;
                for (const auto &target : spaces)
                    if (target.source->library == library) found = true;
                check(found, "unknown library " + std::string(library));
                auto [it, inserted] = space.foreign.try_emplace(std::string(alias), library);
                check(inserted || it->second == library, "conflicting library alias " + std::string(alias));
            });
        }
        for (const auto &form : program.children)
        {
            const auto kind = head(form);
            if (kind != "use" && kind != "import") continue;
            at_form(document, form, "module linkage", [&] {
                const auto &p = form.children;
                check(p.size() == 2 || p.size() == 4, "invalid " + std::string(kind));
                const Space *target = nullptr;
                if (head(p[1]) == "." && p[1].children.size() == 3)
                {
                    const auto &qualified = p[1].children;
                    auto alias = space.foreign.find(symbol(qualified[1]));
                    if (alias != space.foreign.end())
                        target = find_module(alias->second, term_name(qualified[2]));
                }
                else target = find_module(space.source->library, name_of(p[1]));
                check(target, "unknown module " + syntax_text(p[1]));
                if (std::find(space.dependencies.begin(), space.dependencies.end(), target) == space.dependencies.end())
                    space.dependencies.push_back(target);
                const auto option = p.size() == 4 ? symbol(p[2]) : std::string_view{};
                check(p.size() == 2 || option == "as" || (kind == "use" && option == "import"),
                      "invalid " + std::string(kind) + " option");
                if (kind == "use" || option == "as")
                {
                    auto alias = p[1].type == Node::Type::List ? symbol(p[1].children.back()) : name_of(p[1]);
                    if (option == "as") alias = symbol(p[3]);
                    check(!alias.empty(), "module alias must be a symbol");
                    auto [it, inserted] = space.aliases.try_emplace(std::string(alias), target);
                    check(inserted || it->second == target, "conflicting module alias " + std::string(alias));
                }
                auto import = [&](std::string_view name)
                {
                    if (preliminary && !target->exports.contains(name)) return;
                    check(target->exports.contains(name), "module " + target->key + " does not export " + std::string(name));
                    auto *entry = target->exports.at(std::string(name));
                    auto [it, inserted] = space.imports.try_emplace(std::string(name), entry);
                    check(preliminary || inserted || it->second == entry || own(space, name), "ambiguous import of " + std::string(name));
                };
                if (kind == "import" && option.empty())
                    for (const auto &[name, entry] : target->exports) import(name);
                if (option == "import")
                {
                    check(head(p[3]) == "list", "selective import expects a list");
                    for (std::size_t i = 1; i < p[3].children.size(); ++i)
                    {
                        const auto name = term_name(p[3].children[i]);
                        const auto shape = "$class-" + std::string(name);
                        const auto type = "$type-" + std::string(name);
                        const bool has_shape = target->exports.contains(shape);
                        const bool has_type = target->exports.contains(type);
                        if (has_shape) import(shape);
                        if (has_type) import(type);
                        if ((!has_shape && !has_type) || target->exports.contains(name)) import(name);
                    }
                }
            });
        }
    }

    static Definition define(const std::vector<Node> &parts, std::size_t first,
                             bool allow_defaults = true)
    {
        check(parts.size() > first, "missing procedure body");
        Definition result{&parts.back(), {}};
        for (std::size_t i = first; i + 1 < parts.size(); ++i)
        {
            const auto &parameter = parts[i];
            const bool optional = pair_form(parameter);
            check(!optional || allow_defaults, "command parameters cannot have defaults");
            auto name = symbol(optional ? parameter.children[1] : parameter);
            check(!name.empty(), "parameter must be a symbol");
            for (const auto &previous : result.parameters)
                check(previous.name != name, "duplicate parameter");
            const auto &binding = optional ? parameter.children[1] : parameter;
            auto annotation = binding.annotation;
            // A following type term annotates the parameter, as in `self Vec3`.
            if (!annotation && i + 2 < parts.size() && is_type_node(parts[i + 1]))
            {
                auto type = type_from_node(parts[i + 1]);
                check(type.has_value(), "invalid type application for parameter " + std::string(name));
                annotation = std::make_shared<const Type>(std::move(*type));
                ++i;
            }
            result.parameters.push_back({std::string(name), optional ? &parameter.children[2] : nullptr,
                                         std::move(annotation)});
        }
        return result;
    }

    std::optional<Value> emit_call(Code &code, const Function &function, const std::vector<Value> &args)
    {
        if (!code.unwind) return code.block->call(function, args);
        auto &next = code.function.add_block();
        auto result = code.block->invoke(function, args, next, *code.unwind);
        code.block = &next;
        return result;
    }

    std::optional<Value> call(Code &code, std::string_view name, IRType type, std::vector<Value> args)
    {
        std::vector<IRType> types;
        for (const auto &arg : args) types.push_back(arg.type());
        if (name == "md_primitive" || name == "md_member" || name == "md_member_slot" ||
            name == "md_check_annotation" ||
            name == "md_declare_annotation" || name == "md_pop_typed_argument" || name == "md_invoke" || name == "md_eval_source" ||
            name == "md_read" || name == "md_global" || name == "md_initialize" ||
            name == "md_copy" || name == "md_assign" ||
            name == "md_global_set" || name == "md_read_ref" || name == "md_write_ref" ||
            name == "md_set_field" || name == "md_borrow")
            trace_site(code);
        return emit_call(code, module.declare(name, type, std::move(types)), args);
    }

    const std::vector<Value> &document_args(const SourceText *document)
    {
        auto [item, inserted] = documents.try_emplace(document);
        if (inserted)
        {
            const auto name = document && !document->name.empty() ? document->name : "<input>";
            const auto text = document ? std::string_view(document->text) : std::string_view{};
            item->second = {module.bytes(name), module.bytes(text), size(text.size())};
        }
        return item->second;
    }

    void trace_enter(Code &code, std::string_view name, const SourceText *document)
    {
        auto args = document_args(document);
        args.insert(args.begin(), module.bytes(name));
        emit_call(code, module.declare("md_trace_enter", IRType::void_type(),
                                      {ptr(), ptr(), ptr(), i64()}), args);
    }

    void trace_site(Code &code)
    {
        if (!code.document || code.document->name.empty() || code.offset == no_offset) return;
        auto args = document_args(code.document);
        const auto i32 = IRType::integer(32);
        args.push_back(Value::unsigned_int(i32, code.offset));
        // The tracing functions do not raise Maindo values.
        code.block->call(module.declare("md_trace_site", IRType::void_type(),
                                       {ptr(), ptr(), i64(), i32}), args);
    }

    void trace_leave(Block &end)
    {
        end.call(module.declare("md_trace_leave", IRType::void_type()));
    }

    Value runtime(Code &code, std::string_view name, std::vector<Value> args = {})
    {
        return *call(code, name, ptr(), std::move(args));
    }

    void effect(Code &code, std::string_view name, std::vector<Value> args)
    {
        if (name == "md_drop" && args.front().constant_pointer_bits()) return;
        call(code, name, IRType::void_type(), std::move(args));
    }

    Value boolean(Code &code, Value value)
    {
        if (const auto bits = value.constant_pointer_bits())
            return Value::boolean(bits != value_abi::small(0) && bits != value_abi::small(1));
        return *call(code, "md_truth", IRType::integer(1), {value});
    }

    Value literal_bytes(std::string_view text)
    {
        if (auto found = literal_data.find(text); found != literal_data.end())
            return found->second;
        auto data = module.bytes(text);
        literal_data.emplace(text, data);
        return data;
    }

    static bool can_share_constant(const Object &value)
    {
        // Record equality can observe backing-store identity when a field
        // is non-reflexive, such as a Real NaN. Keep fresh records.
        if (value.get_if<Record>()) return false;
        if (const auto *list = value.get_if<List>())
            return std::ranges::all_of(list->items, can_share_constant);
        if (const auto *pair = value.get_if<Apply>())
            return std::ranges::all_of(pair->arguments, can_share_constant);
        return true;
    }

    Value constant(Code &code, const Object &value)
    {
        if (!value.diagnostics)
        {
            if (value.get_if<Nothing>()) return Value::pointer_bits(value_abi::small(0));
            if (const auto *boolean = value.get_if<Boolean>())
                return Value::pointer_bits(value_abi::small(1 + boolean->truthy));
            if (const auto *integer = value.get_if<Int>())
            {
                const auto bits = value_abi::integer(integer->value);
                auto literal = bits ? Value::pointer_bits(bits)
                                    : runtime(code, "md_integer", {Value::signed_int(i64(), integer->value)});
                return code.prove(literal, Numeric::Int);
            }
            if (const auto *real = value.get_if<Real>())
            {
                const auto bits = value_abi::real(real->value);
                auto literal = bits ? Value::pointer_bits(bits)
                                    : runtime(code, "md_real", {Value::floating(IRType::f64(), real->value)});
                return code.prove(literal, Numeric::Real);
            }
            if (const auto *character = value.get_if<Char>())
                if (character->value <= 0x10ffff)
                    return Value::pointer_bits(value_abi::small(3 + character->value));
            if (const auto *string = value.get_if<String>())
            {
                if (const auto bits = value_abi::text(string->text, false)) return Value::pointer_bits(bits);
                return runtime(code, "md_string", {literal_bytes(string->text), size(string->text.size())});
            }
            if (const auto *symbol = value.get_if<Symbol>())
            {
                if (const auto bits = value_abi::text(symbol->name, true)) return Value::pointer_bits(bits);
                return runtime(code, "md_symbol", {literal_bytes(symbol->name), size(symbol->name.size())});
            }
        }
        std::ostringstream out;
        encode(out, value);
        auto text = out.str();
        return runtime(code, can_share_constant(value) ? "md_constant" : "md_const",
                       {literal_bytes(text), size(text.size())});
    }

    Value annotation(Code &code, std::string_view operation, std::vector<Value> operands, const Type &type)
    {
        std::ostringstream encoded;
        encode(encoded, type);
        const auto text = encoded.str();
        operands.push_back(literal_bytes(text));
        operands.push_back(size(text.size()));
        return runtime(code, operation, std::move(operands));
    }

    Value annotation(Code &code, std::string_view operation, Value value, const Type &type)
    {
        return annotation(code, operation, std::vector<Value>{value}, type);
    }

    Function *integer_primitive(const Primitive &primitive)
    {
        if constexpr (sizeof(std::uintptr_t) != 8) return nullptr;
        using llvm_ir::IntOp;
        using llvm_ir::IntPredicate;
        using namespace value_abi;
        const auto name = primitive.name;
        const bool compare = name == "<" || name == "number-less-or-equal" || name == "=";
        if (!compare && name != "number-add" && name != "number-subtract" && name != "number-multiply")
            return nullptr;
        auto &cached = integer_primitives[primitive.opcode];
        if (cached) return cached;
        auto &function = module.declare("maindo.integer." + std::to_string(primitive.opcode),
                                        ptr(), {ptr(), ptr()});
        cached = &function;
        function.inline_locally();
        auto &entry = function.add_block();
        auto &fast = function.add_block();
        auto &slow = function.add_block();
        const auto a = function.parameter(0);
        const auto b = function.parameter(1);
        const auto lhs = entry.pointer_cast(a, i64());
        const auto rhs = entry.pointer_cast(b, i64());
        const auto tag = [&](Value bits) {
            return entry.compare(IntPredicate::Eq, entry.binary(IntOp::And, bits, size(tag_mask)), size(integer_tag));
        };
        entry.branch(entry.binary(IntOp::And, tag(lhs), tag(rhs)), fast, slow);
        auto &fallback = module.declare("md_primitive", ptr(), {IRType::integer(32), ptr(), ptr(), ptr()});
        slow.ret(*slow.call(fallback, {Value::unsigned_int(IRType::integer(32), primitive.opcode),
                                      a, b, null()}));
        if (compare)
        {
            const auto predicate = name == "=" ? IntPredicate::Eq :
                                   name == "<" ? IntPredicate::Slt : IntPredicate::Sle;
            const auto result = fast.select(fast.compare(predicate, lhs, rhs), size(small(2)), size(small(1)));
            fast.ret(fast.pointer_cast(result, ptr()));
            return cached;
        }
        auto left = fast.binary(IntOp::AShr, lhs, size(tag_bits));
        auto right = fast.binary(IntOp::AShr, rhs, size(tag_bits));
        auto *ready = &fast;
        Value result = size(0);
        if (name == "number-multiply")
        {
            const auto wide = IRType::integer(128);
            const auto extend = [&](const Value &value) {
                return fast.integer_cast(llvm_ir::IntCast::SignExtend, value, wide);
            };
            const auto product = fast.binary(IntOp::Mul, extend(left), extend(right));
            result = fast.integer_cast(llvm_ir::IntCast::Truncate, product, i64());
            ready = &function.add_block();
            fast.branch(fast.compare(IntPredicate::Eq, product, extend(result)), *ready, slow);
        }
        else
            result = fast.binary(name == "number-add" ? IntOp::Add : IntOp::Sub, left, right);

        // A signed 62-bit result can stay in the value ABI. Larger results
        // use the full-width integer representation.
        const auto shifted = ready->binary(IntOp::Shl, result, size(tag_bits));
        auto &immediate = function.add_block();
        auto &boxed = function.add_block();
        ready->branch(ready->compare(IntPredicate::Eq, result, ready->binary(IntOp::AShr, shifted, size(tag_bits))),
                      immediate, boxed);
        immediate.ret(immediate.pointer_cast(immediate.binary(IntOp::Or, shifted, size(integer_tag)), ptr()));
        auto &make_integer = module.declare("md_integer", ptr(), {i64()});
        boxed.ret(*boxed.call(make_integer, {result}));
        return cached;
    }

    Value primitive_call(Code &code, const Primitive &primitive, const std::vector<Value> &operands)
    {
        auto value = [&] {
            if (auto *native = integer_primitive(primitive))
            {
                trace_site(code);
                return *emit_call(code, *native, operands);
            }
            check(operands.size() <= 3, "fixed arity primitive exceeds three arguments");
            std::vector<Value> args{Value::unsigned_int(IRType::integer(32), primitive.opcode)};
            args.insert(args.end(), operands.begin(), operands.end());
            args.resize(4, null());
            return runtime(code, "md_primitive", std::move(args));
        }();
        const auto name = primitive.name;
        if (name == "length" || name == "codepoint") return code.prove(value, Numeric::Int);
        if (name == "number-divide" || name == "number-power" || name == "real-power")
            return code.prove(value, Numeric::Real);
        if (name == "number-add" || name == "number-subtract" || name == "number-multiply" ||
            name == "number-remainder" || name == "number-floor-divide")
            return code.prove(value, Numeric::Number);
        return value;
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
        if ((op == ":=" || op == "$bind") && parts.size() == 3)
        {
            auto name = symbol(parts[1]);
            if (name.empty() || parts[1].annotation || parts[2].annotation || scope.slots.contains(name)) return false;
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
        // Names bound inside a block stay in the block, even in spliced code.
        scope.live = nullptr;
        auto depth = code.locals.size();
        auto result = constant(code, Nothing{});
        for (std::size_t i = 1; i < parts.size() && !code.returned; ++i)
        {
            if (top && (is_command_declaration(head(parts[i])) || head(parts[i]) == "fun" || directive(head(parts[i])))) continue;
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
            result = expression(code, scope, parts[i], top && head(parts[i]) == ":=");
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
        if (node.type == Node::Type::Number)
        {
            if (integer_spelling(node.lexeme))
            {
                const auto value = parse_numeric<std::int64_t>(node.lexeme);
                check(value.has_value(), "integer literal out of range");
                return Static{Int{*value}, {}};
            }
            const auto value = parse_numeric<double>(node.lexeme);
            check(value.has_value(), "invalid number literal");
            return Static{Real{*value}, {}};
        }
        if (node.type == Node::Type::TypeLiteral && node.annotation)
            return Static{*node.annotation, {}};
        if (node.type == Node::Type::Char)
        {
            check(!node.lexeme.empty(), "invalid Char syntax");
            const auto rune = utf8::decode(node.lexeme);
            check(rune.valid && rune.size == node.lexeme.size(), "invalid Char syntax");
            return Static{Char{rune.value}, {}};
        }
        if (node.type == Node::Type::String) return Static{String{node.lexeme}, {}};
        if (symbol(node) == "nothing") return Static{Nothing{}, {}};
        if (symbol(node) == "true" || symbol(node) == "false")
            return Static{Boolean{symbol(node) == "true"}, {}};
        if (op == "quote" && parts.size() == 2)
            return Static{parts[1], scope.command ? std::make_shared<const Scope>(scope) : nullptr};
        if (op == "syntax-call" && parts.size() >= 3)
        {
            auto operation = stage(scope, parts[1], fuel);
            const auto *name = operation ? operation->value.get_if<Node>() : nullptr;
            if (!name || name->type != Node::Type::Symbol) return {};
            Node form{Node::Type::List, {}, {*name}};
            std::shared_ptr<const Scope> caller;
            for (std::size_t i = 2; i < parts.size(); ++i)
            {
                auto operand = stage(scope, parts[i], fuel);
                const auto *syntax = operand ? operand->value.get_if<Node>() : nullptr;
                if (!syntax || !operand->caller || (caller && caller != operand->caller))
                    return {};
                caller = operand->caller;
                if (i == 2) form.offset = syntax->offset;
                form.children.push_back(*syntax);
            }
            form.children.front().offset = form.offset;
            return Static{std::move(form), std::move(caller)};
        }
        if (op == "syntax-with-head" && parts.size() == 4)
        {
            auto replacement = stage(scope, parts[1], fuel);
            auto original = stage(scope, parts[2], fuel);
            auto skip = stage(scope, parts[3], fuel);
            if (!skip || !is_number(skip->value) || !replacement || !original || !original->caller ||
                (!original->value.get_if<Node>() && !original->value.get_if<List>()))
                return {};
            const auto *head = replacement->value.get_if<Node>();
            if (!head || head->type != Node::Type::Symbol) return {};
            auto form = syntax_node(original->value);
            const auto count = as_real(skip->value);
            if (form.children.empty() || !(count >= 0 && count <= form.children.size() && count == std::floor(count)))
                return {};
            form.offset = form.children.front().offset;
            form.children.erase(form.children.begin(),
                                form.children.begin() + static_cast<std::size_t>(count));
            form.children.insert(form.children.begin(), *head);
            form.children.front().offset = form.offset;
            form.lexeme.clear();
            // Replacing the operator keeps the operands in their original scope.
            return Static{std::move(form), original->caller};
        }
        if ((op == "length" || op == "typed-method-syntax" || op == "typed-method-lambda" ||
             op == "class-declarations" || op == "struct-declarations" ||
             op == "type-declarations" || op == "enum-declarations") &&
            parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value)
                // A rebuilt method body keeps the caller's scope.
                return Static{builtin(op, {value->value}),
                              op == "typed-method-lambda" ? value->caller : nullptr};
        }
        if ((op == "[]" || (op == "=" && node.lexeme.empty())) && parts.size() == 3)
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
                    return stage(splice_scope(*value->caller), *syntax, fuel);
            }
            return {};
        }
        if (op == "in-caller" && parts.size() == 2)
        {
            if (!scope.caller_context) return {};
            auto value = stage(scope, parts[1], fuel);
            if (!value || (!value->value.get_if<Node>() && !value->value.get_if<List>())) return {};
            return Static{std::move(value->value), scope.caller_context};
        }
        if (op == "gensym" && parts.size() == 2)
        {
            auto prefix = stage(scope, parts[1], fuel);
            const auto *name = prefix ? prefix->value.get_if<Node>() : nullptr;
            if (!name || name->type != Node::Type::Symbol) return {};
            // The reader splits names at '.', so no source text can spell this one.
            return Static{Node{Node::Type::Symbol, name->lexeme + "." + std::to_string(next_symbol++), {}}, {}};
        }
        if (parts.empty()) return {};
        auto *entry = op.empty() ? member(scope, parts.front()) : resolve(scope, op);
        if (!entry || !entry->definition ||
            (entry->space != scope.space && entry->space->source->library != "maindo"))
            return {};
        const auto &definition = *entry->definition;
        Scope local;
        local.space = definition.space;
        if (entry->is_command())
        {
            if (!bind_syntax_arguments(local, scope, definition, parts)) return {};
        }
        else
        {
            std::vector<std::string_view> names, labels;
            for (const auto &parameter : definition.parameters) names.push_back(parameter.name);
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                const auto &argument = parts[i];
                if (!pair_form(argument))
                {
                    labels.emplace_back();
                    continue;
                }
                const auto name = symbol(argument.children[1]);
                if (name.empty()) return {};
                labels.push_back(name);
            }
            std::vector<std::optional<std::size_t>> bound;
            try { bound = bind_arguments(names, labels); }
            catch (const std::runtime_error &) { return {}; }

            std::vector<Static> values;
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                auto value = stage(scope, labels[i - 1].empty() ? parts[i] : parts[i].children[2], fuel);
                if (!value) return {};
                values.push_back(std::move(*value));
            }
            for (std::size_t i = 0; i < bound.size(); ++i)
            {
                const auto &parameter = definition.parameters[i];
                if (bound[i])
                    local.syntax.emplace(parameter.name, std::move(values[*bound[i]]));
                else
                {
                    if (!parameter.fallback) return {};
                    auto value = stage(local, *parameter.fallback, fuel);
                    if (!value) return {};
                    local.syntax.emplace(parameter.name, std::move(*value));
                }
            }
        }
        if (auto folded = stage_block(local, *definition.body, fuel)) return folded->value;
        return {};
    }

    static bool bind_syntax_arguments(Scope &scope, const Scope &caller,
                                      const Definition &definition, const std::vector<Node> &parts,
                                      Scope *live = nullptr, const Code *code = nullptr, bool top = false)
    {
        auto snapshot = std::make_shared<Scope>(caller);
        if (live)
        {
            snapshot->live = live;
            snapshot->live_function = &code->function;
            snapshot->live_branch = code->branch;
            snapshot->live_top = top;
        }
        std::shared_ptr<const Scope> context = std::move(snapshot);
        scope.command = true;
        scope.caller_context = context;
        if (definition.parameters.size() == 1)
        {
            List args;
            for (std::size_t i = 1; i < parts.size(); ++i) args.items.emplace_back(parts[i]);
            scope.syntax.emplace(definition.parameters.front().name, Static{std::move(args), context});
        }
        else
        {
            if (parts.size() != definition.parameters.size() + 1) return false;
            for (std::size_t i = 0; i < definition.parameters.size(); ++i)
                scope.syntax.emplace(definition.parameters[i].name, Static{parts[i + 1], context});
        }
        return true;
    }

    Node expand_declarations(const Space &space, const Node &program, const SourceText *document)
    {
        if (head(program) != "do") return program;
        Node expanded = program;
        expanded.children.resize(1);
        Scope caller;
        caller.space = &space;
        caller.document = document;
        for (std::size_t i = 1; i < program.children.size(); ++i)
        {
            const auto &form = program.children[i];
            at_form(document, form, "declaration", [&] {
                const auto op = head(form);
                const auto &callee = form.children;
                const Entry *entry = !op.empty() ? resolve(caller, op)
                    : form.type == Node::Type::List && !callee.empty()
                        ? member(caller, callee.front(), nullptr, true) : nullptr;
                if (!entry || !entry->is_command() || head(*entry->definition->body) != "do")
                {
                    expanded.children.push_back(form);
                    return;
                }
                const auto &body = entry->definition->body->children;
                if (body.size() < 2 || head(body[1]) != "emit-declarations")
                {
                    expanded.children.push_back(form);
                    return;
                }

                Scope local;
                local.space = entry->space;
                check(bind_syntax_arguments(local, caller, *entry->definition, form.children),
                      "wrong argument count for " + std::string(op));
                auto known = declaration_output(local, body[1]);
                if (known.value.get_if<Nothing>())
                {
                    expanded.children.push_back(form);
                    return;
                }
                const auto append = [&](Node generated) {
                    generated.offset = form.offset;
                    expanded.children.push_back(std::move(generated));
                };
                if (const auto *block = known.value.get_if<Node>(); block && head(*block) == "do")
                {
                    for (std::size_t j = 1; j < block->children.size(); ++j)
                        append(block->children[j]);
                }
                else
                    for (const auto &item : as<List>(known.value).items)
                        append(as<Node>(item));
            });
        }
        return expanded;
    }

    Static declaration_output(const Scope &scope, const Node &form)
    {
        check(scope.command && form.children.size() == 2,
              "emit-declarations expects one expression in a command");
        auto value = stage(scope, form.children[1]);
        check(value.has_value(), "declarations must be available at compile time");
        return std::move(*value);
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
            auto items = value ? syntax_items(*value) : std::nullopt;
            if (!items) return {};
            const std::string name(symbol(parts[2]));
            for (const auto &item : *items)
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
        auto result = runtime(code, "md_empty_slot");
        auto &yes = code.function.add_block();
        auto &end = code.function.add_block();
        const auto depth = code.locals.size();
        auto test = expression(code, scope, condition);
        const bool condition_returned = code.returned;
        auto truthy = boolean(code, test);
        code.block->branch(truthy, yes, end);
        code.block = &yes;
        const auto after_test = code.locals.size();
        ++code.branch;
        auto value = expression(code, scope, body);
        --code.branch;
        effect(code, "md_assign", {result, value});
        cleanup(code, after_test);
        code.block->jump(end);
        code.block = &end;
        code.locals.resize(after_test, null());
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.returned = condition_returned;
        return result;
    }

    Value catch_raised(Code &code, const Scope &scope, const std::vector<Node> &parts)
    {
        const auto body = stage(scope, parts[1]);
        const auto binding = stage(scope, parts[2]);
        const auto handler = stage(scope, parts[3]);
        const auto *body_node = body ? body->value.get_if<Node>() : nullptr;
        const auto *binding_node = binding ? binding->value.get_if<Node>() : nullptr;
        const auto *handler_node = handler ? handler->value.get_if<Node>() : nullptr;
        check(body_node && body->caller && handler_node && handler->caller,
              "catch-raised requires caller syntax");
        check(binding_node && !symbol(*binding_node).empty(), "catch binding must be a symbol");

        auto result = runtime(code, "md_empty_slot");
        auto trace_mark = *call(code, "md_trace_depth", i64(), {});
        auto &caught = code.function.add_block();
        auto &end = code.function.add_block();
        code.function.set_personality(module.declare("__gxx_personality_v0", IRType::integer(32), {}, true));
        auto *outer = std::exchange(code.unwind, &caught);
        const bool entered_returned = code.returned;
        const auto depth = code.locals.size();
        auto body_scope = *body->caller;
        ++code.branch;
        auto value = expression(code, body_scope, *body_node);
        --code.branch;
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
        auto handler_scope = *handler->caller;
        const std::string name(symbol(*binding_node));
        handler_scope.syntax.erase(name);
        handler_scope.slots.insert_or_assign(name, error);
        ++code.branch;
        auto recovery = expression(code, handler_scope, *handler_node);
        --code.branch;
        effect(code, "md_assign", {result, recovery});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = body_returned && code.returned;
        return result;
    }

    Value expand(Code &code, Scope &caller, const Definition &definition,
                 const std::vector<Node> &parts, bool top, bool frame)
    {
        check(command_frames.size() < 128, "command expansion nesting limit exceeded");
        command_frames.push_back({code.document, code.offset, head(parts.front()).empty()
            ? symbol(parts.front()) : head(parts.front()), frame});
        struct PopFrame
        {
            std::vector<CommandFrame> &frames;
            ~PopFrame() { frames.pop_back(); }
        } pop{command_frames};
        const bool entered_unreachable = code.returned;
        Scope scope;
        scope.space = definition.space;
        scope.document = definition.document;
        check(bind_syntax_arguments(scope, caller, definition, parts, &caller, &code, top),
              "wrong command argument count");
        auto depth = code.locals.size();
        Value value = null();
        bool returns = false;
        if (!mentions(*definition.body, "return"))
        {
            // Nothing can jump to the end of this expansion, so the body's value
            // is the result and no result slot or end block is needed.
            value = expression(code, scope, *definition.body);
            cleanup(code, depth);
            code.locals.resize(depth, null());
        }
        else
        {
            auto result = runtime(code, "md_empty_slot");
            auto &end = code.function.add_block();
            Target target{end, result, depth};
            scope.target = &target;
            value = expression(code, scope, *definition.body);
            effect(code, "md_assign", {result, value});
            cleanup(code, depth);
            code.locals.resize(depth, null());
            code.block->jump(end);
            code.block = &end;
            value = result;
            returns = target.explicit_return;
        }
        code.returned = entered_unreachable;
        // Names this expansion bound in its caller now belong to the caller's block.
        const auto adopted = std::erase_if(code.escaped, [&](const auto &binding) {
            if (binding.first != &caller) return false;
            code.locals.push_back(binding.second);
            return true;
        });
        check(!adopted || !returns, "a command that binds names where it is called cannot return early");
        return value;
    }

    // A splice into a command's caller starts from the caller as it is now, so
    // it sees names an earlier splice in the same expansion bound there.
    static Scope splice_scope(const Scope &snapshot)
    {
        if (!snapshot.live) return snapshot;
        Scope scope = *snapshot.live;
        scope.live = snapshot.live;
        scope.live_function = snapshot.live_function;
        scope.live_branch = snapshot.live_branch;
        scope.live_top = snapshot.live_top;
        return scope;
    }

    // The scope that owns a binding made in `scope`: the caller a command was
    // expanded from, when the binding is at that call's level (same function,
    // outside any runtime branch the command's body added).
    static Scope *binding_owner(const Code &code, const Scope &scope)
    {
        if (!scope.live || scope.live_function != &code.function || scope.live_branch != code.branch)
            return nullptr;
        return scope.live;
    }

    void procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures,
                   std::string_view name,
                   const std::map<std::string, Type, std::less<>> *captured_types = nullptr)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        scope.space = definition.space;
        scope.document = definition.document;
        code.document = definition.document;
        code.offset = definition.body->offset;
        code.function_name = name;
        trace_enter(code, code.function_name, code.document);
        trace_site(code);
        auto args = function.parameter(0);
        List signature;
        for (const auto &parameter : definition.parameters)
        {
            if (parameter.fallback) signature.items.emplace_back(String{parameter.name});
            else signature.items.emplace_back(Symbol{parameter.name});
        }
        std::ostringstream encoded_signature;
        encode(encoded_signature, signature);
        const auto serialized = encoded_signature.str();
        args = runtime(code, "md_bind_procedure", {args, size(definition.parameters.size()),
                                                  literal_bytes(serialized), size(serialized.size())});
        for (std::size_t i = 0; i < captures.size(); ++i)
        {
            auto slot = runtime(code, "md_pop", {function.parameter(1), size(i)});
            scope.slots.emplace(captures[i], slot);
            if (captured_types)
                if (const auto type = captured_types->find(captures[i]); type != captured_types->end())
                {
                    annotation(code, "md_declare_annotation", slot, type->second);
                    scope.annotations.emplace(type->first, type->second);
                }
            code.locals.push_back(slot);
        }
        const bool required = std::ranges::none_of(definition.parameters, &Parameter::fallback);
        for (std::size_t i = 0; i < definition.parameters.size(); ++i)
        {
            const auto &parameter = definition.parameters[i];
            const bool checked = required && parameter.annotation;
            auto slot = checked
                ? annotation(code, "md_pop_typed_argument", {args, size(i)}, *parameter.annotation)
                : runtime(code, "md_pop_argument", {args, size(i)});
            if (parameter.fallback)
            {
                auto storage = code.block->stack_slot(ptr());
                code.block->store(slot, storage);
                auto &use_default = function.add_block();
                auto &ready = function.add_block();
                auto missing = code.block->compare(llvm_ir::IntPredicate::Eq, slot, null());
                code.block->branch(missing, use_default, ready);
                code.block = &use_default;
                auto default_scope = scope;
                const auto depth = code.locals.size();
                auto value = runtime(code, "md_slot", {expression(code, default_scope, *parameter.fallback)});
                code.block->store(value, storage);
                cleanup(code, depth);
                code.locals.resize(depth, null());
                code.block->jump(ready);
                code.block = &ready;
                slot = ready.load(storage);
            }
            if (parameter.annotation)
            {
                if (!checked) slot = annotation(code, "md_declare_annotation", slot, *parameter.annotation);
                scope.annotations.insert_or_assign(parameter.name, *parameter.annotation);
            }
            scope.slots.insert_or_assign(parameter.name, slot);
            code.locals.push_back(slot);
        }
        effect(code, "md_drop", {args});
        if (!captures.empty()) effect(code, "md_drop", {function.parameter(1)});
        native_integer_entry(code, scope);
        auto result = runtime(code, "md_empty_slot");
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, *definition.body);
        const auto proof = target.explicit_return ? Numeric::Unknown : code.proof(value);
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        if (!code.escaped.empty()) throw std::logic_error("binding outlived its command expansion");
        code.block->jump(end);
        code.block = &end;
        if (definition.body->annotation)
        {
            code.returned = false;
            result = enforce_type(code, result, *definition.body->annotation, proof);
        }
        trace_leave(*code.block);
        code.block->ret(result);
    }

    static bool mentions(const Node &node, std::string_view name)
    {
        if (symbol(node) == name) return true;
        if (head(node) == "quote") return false;
        for (const auto &child : node.children)
            if (mentions(child, name)) return true;
        return false;
    }

    Type procedure_signature(const Definition &definition)
    {
        Type signature{"Function", {}};
        for (const auto &parameter : definition.parameters)
            signature.subclass.push_back(parameter.annotation ? *parameter.annotation : Type{"?", {}});
        signature.subclass.push_back(definition.body->annotation ? *definition.body->annotation : Type{"?", {}});
        return signature;
    }

    Value closure_source(Code &code, const Node &lambda, const std::vector<std::string> &parameters = {})
    {
        List metadata{{String{syntax_text(lambda, true)}}};
        for (const auto &parameter : parameters) metadata.items.emplace_back(String{parameter});
        return constant(code, metadata);
    }

    std::optional<GenericBinding> generic_binding(const Scope &scope, const Node &callee,
                                                  const Entry *entry)
    {
        if (entry)
        {
            const auto &form = *entry->form;
            if (entry->is_value() && form.children.size() == 3 &&
                head(form.children[2]) == "declare-generic")
                return GenericBinding{entry->space, entry->name};
            return {};
        }
        if (symbol(callee).empty() || !scope.slots.contains(symbol(callee))) return {};
        GenericBinding key{scope.space, symbol(callee)};
        if (generic_bindings.contains(key)) return key;
        return {};
    }

    // Hints rank native candidates. Runtime dispatch remains authoritative,
    // including for structural types, imported code, and redefined methods.
    static bool dispatch_subtype(const Type &actual, const Type &expected)
    {
        return expected == Type{"Any", {}} || actual == expected ||
               (expected == Type{"Number", {}} &&
                (actual == Type{"Int", {}} || actual == Type{"Real", {}}));
    }

    Function *dispatch_site(const Scope &scope, const std::vector<Node> &parts, const Entry *entry)
    {
        auto binding = generic_binding(scope, parts.front(), entry);
        if (!binding) return nullptr;
        std::vector<Type> arguments;
        std::vector<std::string> signature;
        for (std::size_t i = 1; i < parts.size(); ++i)
        {
            const auto &argument = parts[i];
            Type type{"?", {}};
            if (argument.annotation && argument.type != Node::Type::TypeLiteral)
                type = *argument.annotation;
            else if (argument.type == Node::Type::Number)
                type.name = integer_spelling(argument.lexeme) ? "Int" : "Real";
            else if (argument.type == Node::Type::String)
                type.name = "String";
            else if (argument.type == Node::Type::Char)
                type.name = "Char";
            else if (auto annotation = scope.annotations.find(symbol(argument));
                     annotation != scope.annotations.end())
                type = annotation->second;
            else if (auto inferred = inferred_types.find(&argument); inferred != inferred_types.end())
                type = inferred->second;
            signature.push_back(type_text(type));
            arguments.push_back(std::move(type));
        }
        const auto key = std::pair{*binding, std::move(signature)};
        if (auto known_site = dispatch_wrappers.find(key); known_site != dispatch_wrappers.end())
            return known_site->second;
        auto &wrapper = module.declare("maindo.dispatch." + std::to_string(dispatch_sites.size()),
                                       ptr(), {ptr(), ptr()});
        dispatch_sites.push_back({std::move(*binding), std::move(arguments), &wrapper});
        dispatch_wrappers.emplace(key, &wrapper);
        return &wrapper;
    }

    void optimize_dispatch()
    {
        for (const auto &site : dispatch_sites)
        {
            const MethodCandidate *selected = nullptr;
            if (auto methods = method_candidates.find(site.binding); methods != method_candidates.end())
            {
                for (const auto &method : methods->second)
                {
                    if (!std::ranges::equal(site.arguments, method.parameters, dispatch_subtype))
                        continue;
                    if (!selected || std::ranges::equal(method.parameters, selected->parameters,
                                                        dispatch_subtype))
                        selected = &method;
                }
                if (!selected && methods->second.size() == 1 &&
                    methods->second.front().parameters.size() == site.arguments.size())
                    selected = &methods->second.front();
            }
            auto &entry = site.wrapper->add_block();
            const auto callable = site.wrapper->parameter(0);
            const auto args = site.wrapper->parameter(1);
            if (!selected)
            {
                auto &invoke = module.declare("md_invoke", ptr(), {ptr(), ptr()});
                entry.ret(*entry.call(invoke, {callable, args}));
                continue;
            }
            auto &prepare = module.declare("md_dispatch_prepare", ptr(), {ptr(), ptr(), ptr()});
            auto &finish = module.declare("md_dispatch_finish", ptr(), {ptr(), ptr()});
            const auto result = *entry.call(prepare, {callable, args, selected->function->address()});
            auto &direct = site.wrapper->add_block();
            auto &fallback = site.wrapper->add_block();
            entry.branch(entry.compare(llvm_ir::IntPredicate::Eq, result, null()), direct, fallback);
            fallback.ret(result);
            auto &completed = site.wrapper->add_block();
            auto &unwind = site.wrapper->add_block();
            site.wrapper->set_personality(module.declare("__gxx_personality_v0", IRType::integer(32), {}, true));
            const auto value = *direct.invoke(*selected->function, {args, null()}, completed, unwind);
            completed.ret(*completed.call(finish, {callable, value}));
            unwind.cleanup_and_resume(module.declare("md_drop", IRType::void_type(), {ptr()}), {callable});
        }
    }

    void record_numeric_method(Code &code, const GenericBinding &binding, const Scope &scope,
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
        if (integer) integer_methods[static_cast<unsigned>(*op)] = &function;
        if (layout != layout_operators.end())
            effect(code, "md_layout_operator", {size(layout - layout_operators.begin()), function.address()});
    }

    Value closure(Code &code, const Scope &scope, const Node &lambda,
                  const std::optional<GenericBinding> &method = {})
    {
        const auto definition = define(lambda.children, 1);
        std::vector<std::string> names;
        for (const auto &[name, slot] : scope.slots)
        {
            bool used_in_default = false;
            bool shadowed = false;
            for (const auto &parameter : definition.parameters)
            {
                if (parameter.fallback && mentions(*parameter.fallback, name))
                    used_in_default = true;
                if (parameter.name == name)
                {
                    shadowed = true;
                    break;
                }
            }
            if (used_in_default || (!shadowed && mentions(*definition.body, name)))
                names.push_back(name);
        }
        auto &function = module.declare("maindo.lambda." + std::to_string(next_lambda++), ptr(), {ptr(), ptr()});
        if (method && names.empty())
        {
            MethodCandidate candidate{&function, {}};
            for (const auto &parameter : definition.parameters)
                candidate.parameters.push_back(parameter.annotation ? *parameter.annotation : Type{"Any", {}});
            method_candidates[*method].push_back(std::move(candidate));
            record_numeric_method(code, *method, scope, definition, function);
        }
        auto local = definition;
        local.space = scope.space;
        local.document = scope.document;
        procedure(function, local, names, "<lambda>", &scope.annotations);
        auto captures = names.empty() ? null() : runtime(code, "md_args");
        std::vector<std::string> parameters;
        for (const auto &name : names)
        {
            effect(code, "md_push", {captures, runtime(code, "md_copy", {scope.slots.at(name)})});
            auto annotation = scope.annotations.find(name);
            parameters.push_back(annotation == scope.annotations.end() ? name :
                                 name + " " + type_text(annotation->second));
        }
        return runtime(code, "md_closure", {function.address(), captures,
            constant(code, procedure_signature(definition)), closure_source(code, lambda, parameters)});
    }

    const std::pair<Value, Value> &eval_source()
    {
        if (!packed_source)
        {
            auto context = *source;
            for (std::size_t i = 0; i < context.modules.size(); ++i)
                context.modules[i].program = spaces[i].program;
            if (eval_overlay)
            {
                auto &active = context.modules[context.entry];
                auto &program = active.program;
                if (head(program) != "do")
                    program = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}}};
                std::erase_if(program.children, [](const Node &form)
                {
                    return head(form) == "fun" || is_command_declaration(head(form));
                });
                std::map<const SourceText *, std::shared_ptr<const SourceText>> copied_documents;
                for (const auto &[name, entry] : spaces[context.entry].entries)
                {
                    if (!entry.definition) continue;
                    program.children.push_back(*entry.form);
                    const auto *document = entry.definition->document;
                    if (!document || document == &source->modules[context.entry].source)
                    {
                        active.definition_sources.erase(name);
                        continue;
                    }
                    auto &origin = active.definition_sources[name];
                    if (origin.get() == document) continue;
                    auto &copy = copied_documents[document];
                    if (!copy) copy = std::make_shared<const SourceText>(*document);
                    origin = copy;
                }
                for (const auto &form : eval_overlay->children)
                    if (directive(head(form)) && head(form) != "export" && head(form) != "include")
                        program.children.push_back(form);
            }
            for (std::size_t i = source->modules.size(); i < spaces.size(); ++i)
                context.modules.push_back(*spaces[i].source);
            std::ostringstream out;
            encode(out, pack_library(context));
            auto text = out.str();
            packed_source.emplace(module.bytes(text), size(text.size()));
        }
        return *packed_source;
    }

    void use_space(const Space &space)
    {
        if (space.source && used.insert(&space).second)
            pending.push_back(&space);
    }

    void ensure(Code &code, const Scope &scope, const Space &space)
    {
        use_space(space);
        if (space.initialize && scope.space != &space)
            effect(code, "md_initialize", {literal_bytes(space.key), space.initialize->address()});
    }

    Value global_slot(Code &code, const Scope &scope, const Entry &entry)
    {
        ensure(code, scope, *entry.space);
        return runtime(code, "md_global", {literal_bytes(entry.space->key + "." + entry.name)});
    }

    Value entry_value(Code &code, const Scope &scope, const Entry &entry)
    {
        if (entry.is_value())
            return runtime(code, "md_copy", {global_slot(code, scope, entry)});
        if (entry.is_command())
            return constant(code, *entry.form);
        ensure(code, scope, *entry.space);
        auto lambda = *entry.form;
        lambda.children.erase(lambda.children.begin() + 1);
        lambda.children.front().lexeme = "lambda";
        return runtime(code, "md_closure", {entry.function->address(), null(),
            constant(code, procedure_signature(*entry.definition)), closure_source(code, lambda)});
    }

    Value module_value(Code &code, const Scope &scope, const Space &space)
    {
        ensure(code, scope, space);
        auto args = runtime(code, "md_args");
        for (const auto &[name, entry] : space.exports)
        {
            effect(code, "md_push", {args, constant(code, Symbol{name})});
            effect(code, "md_push", {args, entry_value(code, scope, *entry)});
        }
        return runtime(code, "md_namespace", {args});
    }

    Value library_value(Code &code, const Scope &scope, std::string_view name)
    {
        auto args = runtime(code, "md_args");
        for (const auto &space : spaces)
        {
            if (space.source->library != name) continue;
            effect(code, "md_push", {args, constant(code, Symbol{space.source->name})});
            effect(code, "md_push", {args, module_value(code, scope, space)});
        }
        return runtime(code, "md_namespace", {args});
    }

    void push_arguments(Code &code, Scope &scope, Value args, const std::vector<Node> &parts)
    {
        // Pairs whose key is a symbol bind to the named parameter; every
        // other argument, pair or not, fills the next positional slot.
        for (std::size_t i = 1; i < parts.size(); ++i)
            effect(code, "md_push", {args, expression(code, scope, parts[i])});
    }

    Value direct_arguments(Code &code, Scope &scope, const std::vector<Node> &parts,
                           std::size_t arity)
    {
        if (parts.size() != arity + 1)
        {
            auto args = runtime(code, "md_args");
            push_arguments(code, scope, args, parts);
            return args;
        }

        const auto storage = code.block->entry_slots(ptr(), std::max<std::size_t>(arity, 1));
        for (std::size_t i = 0; i < arity; ++i)
        {
            auto value = expression(code, scope, parts[i + 1]);
            code.block->store(value, code.block->offset(storage, size(i)));
        }
        auto address = code.block->pointer_cast(storage.pointer(), i64());
        return code.block->pointer_cast(
            code.block->binary(llvm_ir::IntOp::Or, address, size(value_abi::arguments_tag)), ptr());
    }

    Value enforce_type(Code &code, Value value, const Type &type, Numeric proof)
    {
        if (type.name == "Any" || code.returned) return value;
        if (proof != Numeric::Unknown && type.subclass.empty() &&
            (type.name == "Number" || (type.name == "Int" && proof == Numeric::Int) ||
             (type.name == "Real" && proof == Numeric::Real)))
        {
            if (!proven_annotation)
            {
                proven_annotation = &module.declare("maindo.proven-numeric", ptr(), {ptr(), ptr(), i64()});
                proven_annotation->inline_locally();
            }
            trace_site(code);
            return code.prove(annotation(code, "maindo.proven-numeric", value, type), proof);
        }
        return annotation(code, "md_check_annotation", value, type);
    }

    Value enforce_type(Code &code, Value value, const Type &type)
    {
        return enforce_type(code, value, type, code.proof(value));
    }

    Value expression(Code &code, Scope &scope, const Node &node, bool top = false)
    {
        struct RestoreSite
        {
            Code &code;
            const SourceText *document;
            std::uint32_t offset;
            ~RestoreSite() { code.document = document; code.offset = offset; }
        } restore{code, code.document, code.offset};
        if (node.offset != no_offset && scope.document)
        {
            code.document = scope.document;
            code.offset = node.offset;
        }
        try
        {
            auto value = lower_expression(code, scope, node, top);
            if (node.annotation && node.type != Node::Type::TypeLiteral)
                value = enforce_type(code, value, *node.annotation);
            return value;
        }
        catch (const Diagnostic &) { throw; }
        catch (const std::exception &error)
        {
            if (!code.document || code.document->name.empty()) throw;
            auto details = source_trace(*code.document, code.offset, code.function_name);
            for (auto it = command_frames.rbegin(); it != command_frames.rend(); ++it)
            {
                if (!it->shown || !it->document || it->document->name.empty() || it->offset == no_offset) continue;
                details += "  expanding " + std::string(it->name) + " (" + it->document->name + ':' +
                    source_position(it->document->text, it->offset) + ")\n";
            }
            throw Diagnostic(error.what(), std::move(details), std::current_exception());
        }
    }

    Value lower_expression(Code &code, Scope &scope, const Node &node, bool top)
    {
        if (node.type != Node::Type::List)
        {
            auto name = symbol(node);
            if (auto slot = scope.slots.find(name); slot != scope.slots.end())
                return runtime(code, "md_copy", {slot->second});
            if (is_type_node(node) && node.annotation->subclass.empty())
            {
                if (auto *entry = resolve(scope, "$type-" + node.annotation->name))
                    ensure(code, scope, *entry->space);
                return primitive_call(code, *find_primitive("$type-value"),
                                      {constant(code, *node.annotation)});
            }
            if (auto known = stage(scope, node)) return constant(code, known->value);
            if (auto *entry = resolve(scope, name)) return entry_value(code, scope, *entry);
            if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
            if (auto library = foreign(scope, node); !library.empty()) return library_value(code, scope, library);
            throw std::runtime_error("unknown name: " + node.lexeme);
        }

        const auto &p = node.children;
        auto op = head(node);
        if (op.empty() && !p.empty() && p.front().type == Node::Type::TypeLiteral &&
            p.front().annotation && p.front().annotation->subclass.empty())
            op = p.front().annotation->name;
        const auto count = p.empty() ? 0 : p.size() - 1;
        auto arity = [&](std::size_t n) { check(count == n, "wrong argument count for " + std::string(op)); };
        if (p.empty()) return constant(code, List{});
        if (op == "do") return sequence(code, scope, p, top);
        if (op == "exec")
        {
            arity(1);
            check(head(p[1]) == "do" && p[1].children.size() == 2,
                  "exec expects a block containing one command");
            const auto &command = p[1].children[1];
            auto words = runtime(code, "md_args");
            auto push_word = [&](const Node &word)
            {
                auto value = word.type == Node::Type::List
                    ? expression(code, scope, word) : constant(code, String{word.lexeme});
                effect(code, "md_push", {words, value});
            };
            if (command.type == Node::Type::List && head(command) != "interpolate")
            {
                check(!command.children.empty(), "exec expects a command");
                for (const auto &word : command.children) push_word(word);
            }
            else
                push_word(command);
            return primitive_call(code, *find_primitive("exec"), {words});
        }
        if (directive(op)) throw std::runtime_error("module directives belong at file scope");
        if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
        const Space *owner = nullptr;
        if (auto *entry = member(scope, node, &owner))
        {
            if (owner != entry->space) ensure(code, scope, *owner);
            return entry_value(code, scope, *entry);
        }
        if (op == "syntax-call")
        {
            auto known = stage(scope, node);
            check(known.has_value(), "syntax-call expects a quoted name and staged operands from one scope");
            return constant(code, known->value);
        }
        if (op == "in-caller" || op == "gensym")
        {
            arity(1);
            auto known = stage(scope, node);
            check(known.has_value(), op == "gensym" ? "gensym expects a quoted name"
                                                    : "in-caller expects syntax inside a command");
            return constant(code, known->value);
        }
        if (op == "syntax-with-head")
        {
            arity(3);
            auto known = stage(scope, node);
            check(known.has_value(), "syntax-with-head expects a quoted name, staged syntax, and a valid head length");
            return constant(code, known->value);
        }
        if (op == "quote")
        {
            arity(1);
            auto quoted = constant(code, p[1]);
            if (!scope.document || scope.document->name.empty()) return quoted;
            auto args = document_args(scope.document);
            args.insert(args.begin(), quoted);
            return runtime(code, "md_quote", std::move(args));
        }
        if (op == "read")
        {
            arity(1);
            check(eval_enabled, "dynamic read is disabled");
            return runtime(code, "md_read", {expression(code, scope, p[1])});
        }
        if (op == "$eval-with-binding")
        {
            arity(3);
            const auto body = stage(scope, p[1]);
            const auto binding = stage(scope, p[2]);
            const auto *block = body ? body->value.get_if<Node>() : nullptr;
            const auto *name = binding ? binding->value.get_if<Node>() : nullptr;
            check(scope.command && block && body->caller && head(*block) == "do",
                  "for expects a block");
            check(name && binding->caller == body->caller && !symbol(*name).empty() && !name->annotation,
                  "for expects a binding name");
            auto caller = *body->caller;
            const auto label = std::string(symbol(*name));
            auto value = runtime(code, "md_slot", {expression(code, scope, p[3])});
            code.locals.push_back(value);
            caller.slots.insert_or_assign(label, value);
            caller.annotations.erase(label);
            caller.syntax.erase(label);
            caller.environment_names.erase(label);
            return expression(code, caller, *block);
        }
        if (op == "eval")
        {
            check(count == 1 || count == 2, "wrong argument count for eval");
            if (count == 1)
                if (auto known = stage(scope, p[1]))
                {
                    if (known->caller && (known->value.get_if<Node>() || known->value.get_if<List>()))
                    {
                        auto caller = splice_scope(*known->caller);
                        auto syntax = syntax_node(known->value);
                        // A statement spliced where a command was called keeps that
                        // statement's file-scope position. A block opens its own scope.
                        const bool at_call = binding_owner(code, caller) == caller.live && caller.live;
                        const bool spliced_top = at_call && caller.live_top && head(syntax) != "do";
                        // The typed method command stages its lambda in the
                        // declaration's scope, where the generic resolves.
                        if (head(p[1]) == "typed-method-lambda" && p[1].children.size() == 2)
                            if (auto forms = stage(scope, p[1].children[1]); forms && forms->caller)
                                if (auto *list = forms->value.get_if<List>(); list && !list->items.empty())
                                    if (auto *callee = list->items.front().get_if<Node>())
                                    {
                                        const auto name = symbol(*callee);
                                        const auto *entry = name.empty() ? member(caller, *callee) : resolve(caller, name);
                                        if (auto method = generic_binding(caller, *callee, entry))
                                            return closure(code, caller, syntax, method);
                                    }
                        return expression(code, caller, syntax, spliced_top);
                    }
                }
            check(eval_enabled, "dynamic eval is disabled");
            auto value = expression(code, scope, p[1]);
            auto environment = count == 2 ? expression(code, scope, p[2]) : null();
            auto context = runtime(code, "md_context");
            for (const auto &[name, slot] : scope.slots)
                effect(code, "md_bind", {context, module.bytes(name), slot});
            auto active = source->entry;
            if (scope.space && scope.space->source)
                active = static_cast<std::size_t>(scope.space - spaces.data());
            const auto &[data, length] = eval_source();
            return runtime(code, "md_eval_source", {value, context, data, length, size(active), environment});
        }
        if (op == "$bind")
        {
            arity(2);
            if (head(p[1]) == ".")
            {
                List path;
                auto *root = &p[1];
                while (head(*root) == ".")
                {
                    check(root->children.size() == 3 && !symbol(root->children[2]).empty(),
                          "field assignment requires a field name");
                    path.items.emplace_back(Symbol{root->children[2].lexeme});
                    root = &root->children[1];
                }
                const auto name = symbol(*root);
                check(!name.empty(), "field assignment requires a record binding");
                std::ranges::reverse(path.items);
                std::optional<Value> slot;
                const auto local = scope.slots.find(name);
                if (local != scope.slots.end())
                    slot = local->second;
                else if (const auto *entry = resolve(scope, name); entry && entry->is_value() &&
                         entry->space == scope.space)
                    slot = global_slot(code, scope, *entry);
                check(slot.has_value(), "unknown record binding: " + std::string(name));

                auto value = expression(code, scope, p[2]);
                if (p[1].annotation) value = enforce_type(code, value, *p[1].annotation);
                effect(code, "md_set_field", {*slot, constant(code, std::move(path)), value});
                if (scope.environment &&
                    (local == scope.slots.end() || scope.environment_names.contains(name)))
                    effect(code, "md_env_define", {*scope.environment, module.bytes(name), *slot});
                return constant(code, Nothing{});
            }
            auto name = symbol(p[1]);
            check(!name.empty(), "assignment requires a name");
            if (stage_statement(scope, node))
            {
                for (auto *owner = binding_owner(code, scope); owner; owner = binding_owner(code, *owner))
                    owner->syntax.insert_or_assign(std::string(name), scope.syntax.find(name)->second);
                return constant(code, Nothing{});
            }
            auto value = expression(code, scope, p[2]);
            if (p[1].annotation)
            {
                value = runtime(code, "md_slot", {value});
                scope.annotations.try_emplace(std::string(name), *p[1].annotation);
                for (auto *owner = binding_owner(code, scope); owner; owner = binding_owner(code, *owner))
                    owner->annotations.try_emplace(std::string(name), *p[1].annotation);
                value = annotation(code, "md_declare_annotation", value, *p[1].annotation);
            }
            auto slot = scope.slots.find(name);
            if (slot != scope.slots.end())
            {
                effect(code, "md_assign", {slot->second, value});
                if (scope.environment && scope.environment_names.contains(name))
                    effect(code, "md_env_define", {*scope.environment, module.bytes(name), slot->second});
            }
            else if (auto *entry = resolve(scope, name); entry && entry->is_value() && entry->space == scope.space)
            {
                if (top)
                    effect(code, "md_global_set", {literal_bytes(entry->space->key + "." + entry->name), value});
                else
                    effect(code, "md_assign", {global_slot(code, scope, *entry), value});
                if (scope.environment)
                    effect(code, "md_env_define", {*scope.environment, module.bytes(name), global_slot(code, scope, *entry)});
            }
            else
            {
                value = runtime(code, "md_slot", {value});
                scope.slots.emplace(name, value);
                // Spliced at a command's call level, the name belongs to the scope
                // the command was called from, and that block frees the slot.
                const Scope *owner = nullptr;
                for (auto *next = binding_owner(code, scope); next; next = binding_owner(code, *next))
                {
                    next->slots.insert_or_assign(std::string(name), value);
                    next->syntax.erase(name);
                    owner = next;
                }
                if (owner) code.escaped.emplace_back(owner, value);
                else code.locals.push_back(value);
                if (scope.environment)
                    effect(code, "md_env_define", {*scope.environment, module.bytes(name), value});
            }
            return constant(code, Nothing{});
        }
        if (op == "return")
        {
            arity(1);
            check(scope.target, "return has no enclosing function or command");
            scope.target->explicit_return = true;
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
            auto truthy = boolean(code, condition);
            code.block->branch(truthy, body, end);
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
        if (op == "catch-raised")
        {
            arity(3);
            return catch_raised(code, scope, p);
        }
        if (op == "each-syntax")
        {
            arity(3);
            const auto name = symbol(p[2]);
            const auto items = stage(scope, p[1]);
            auto forms = items ? syntax_items(*items) : std::nullopt;
            check(scope.command && !name.empty() && forms,
                  "each-syntax requires a command syntax list or block and a binding name");
            for (const auto &item : *forms)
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
        if (op == "lambda") return closure(code, scope, node);
        const bool read_ref = op == "read-ref" || op == "@";
        const bool write_ref = op == "write-ref" || op == "@=";
        const bool borrow = op == "ref" || op == "&";
        if (op == "move" || borrow || read_ref || write_ref)
        {
            arity(write_ref ? 2 : 1);
            auto slot = scope.slots.find(symbol(p[1]));
            std::optional<Value> borrowed;
            if (slot != scope.slots.end()) borrowed = slot->second;
            else if (auto *entry = resolve(scope, symbol(p[1])); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
            else if (auto *entry = member(scope, p[1]); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
            if (op == "move" || borrow)
            {
                check(borrowed.has_value(), std::string(op) + " requires a binding");
                return runtime(code, op == "move" ? "md_move" : "md_borrow", {*borrowed});
            }
            const bool temporary = !borrowed;
            auto ref = temporary ? runtime(code, "md_slot", {expression(code, scope, p[1])}) : *borrowed;
            auto value = constant(code, Nothing{});
            if (read_ref)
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
        if (op == "emit-declarations")
        {
            check(declaration_output(scope, node).value.get_if<Nothing>(),
                  "declarations belong at program scope");
            return constant(code, Nothing{});
        }
        if (op == "fun" || is_command_declaration(op))
            throw std::runtime_error("definitions belong at program scope");
        auto *target = op.empty() ? member(scope, p.front(), &owner) : resolve(scope, op);
        if (target && target->is_command())
        {
            if (owner && owner != target->space) ensure(code, scope, *owner);
            // Base is initialized before any program code runs.
            if (target->space != base) ensure(code, scope, *target->space);
            // Binding is a command too; its expansion is not worth a trace line.
            const bool binding = target == own(*base, ":=");
            return expand(code, scope, *target->definition, p, top, !binding);
        }

        if (!scope.syntax.empty())
            if (auto known = stage(scope, node)) return constant(code, known->value);

        if (target && target->function)
        {
            auto args = direct_arguments(code, scope, p, target->definition->parameters.size());
            if (owner && owner != target->space) ensure(code, scope, *owner);
            ensure(code, scope, *target->space);
            trace_site(code);
            return *emit_call(code, *target->function, {args, null()});
        }

        if (const auto *primitive = find_primitive(op))
        {
            if (primitive->arity < 0)
            {
                auto args = runtime(code, "md_args");
                push_arguments(code, scope, args, p);
                return args;
            }
            arity(static_cast<std::size_t>(primitive->arity));
            if (op == "declare-type")
            {
                // Direct type literals can only declare their own name. A
                // computed name could change even built-in numeric membership.
                const auto name = term_name(p[1]);
                numeric_aliases_possible |= p[1].type != Node::Type::TypeLiteral ||
                    name == "Int" || name == "Real" || name == "Number";
            }
            if (op == ".")
            {
                if (!p[1].annotation)
                    if (auto slot = scope.slots.find(symbol(p[1])); slot != scope.slots.end())
                        return runtime(code, "md_member_slot", {slot->second, literal_bytes(p[2].lexeme),
                            size(p[2].lexeme.size()), Value::unsigned_int(IRType::integer(32),
                                scope.document == code.document ? p[1].offset : no_offset)});
                auto receiver = expression(code, scope, p[1]);
                return runtime(code, "md_member", {receiver, literal_bytes(p[2].lexeme),
                                                   size(p[2].lexeme.size())});
            }
            // Infix '=' constructs a pair; call-position '=' stays equality.
            const bool pair = op == "=" && !node.lexeme.empty();
            std::vector<Value> operands;
            for (std::size_t i = 1; i < p.size(); ++i)
            {
                auto arg = pair && i == 1 && !symbol(p[i]).empty()
                    ? constant(code, Symbol{p[i].lexeme}) : expression(code, scope, p[i]);
                operands.push_back(arg);
            }
            return primitive_call(code, pair ? *find_primitive("pair") : *primitive, operands);
        }
        auto args = runtime(code, "md_args");
        auto callable = null();
        if (head(p.front()) == "." && p.front().children.size() == 3)
        {
            const auto &member = p.front().children;
            auto receiver = expression(code, scope, member[1]);
            auto copy = runtime(code, "md_copy", {receiver});
            auto field = constant(code, Symbol{member[2].lexeme});
            callable = primitive_call(code, *find_primitive("[]"), {copy, field});
            effect(code, "md_receiver", {args, receiver});
        }
        else
            callable = expression(code, scope, p.front());
        push_arguments(code, scope, args, p);
        if (auto *site = dispatch_site(scope, p, target))
        {
            trace_site(code);
            return *emit_call(code, *site, {callable, args});
        }
        return runtime(code, "md_invoke", {callable, args});
    }

    std::map<std::string, Value, std::less<>> literal_data;
    std::map<const Node *, Type> inferred_types;
    std::map<std::uint32_t, Function *> integer_primitives;
    std::set<GenericBinding> generic_bindings;
    std::map<GenericBinding, std::vector<MethodCandidate>> method_candidates;
    std::vector<DispatchSite> dispatch_sites;
    std::map<std::pair<GenericBinding, std::vector<std::string>>, Function *> dispatch_wrappers;

    llvm_ir::Module module;
    bool eval_enabled;
    bool numeric_aliases_possible = false;
    Function *proven_annotation = nullptr;
    const SourceLibrary *source = nullptr;
    const Node *eval_overlay = nullptr;
    const SourceText *eval_document = nullptr;
    std::map<const SourceText *, std::vector<Value>> documents;
    std::optional<std::pair<Value, Value>> packed_source;
    const Space *base = nullptr;
    const Space *core = nullptr;
    std::map<const Function *, IntegerFunction> integer_functions;
    std::map<unsigned, Function *> integer_guards;
    std::array<Function *, static_cast<unsigned>(IntegerOperator::Count)> integer_methods{};
    std::size_t next_integer_function = 0;
    std::set<const Space *> linking, linked;
    std::vector<Space> spaces;
    std::set<const Space *> used;
    std::vector<const Space *> pending;
    struct CommandFrame
    {
        const SourceText *document;
        std::uint32_t offset;
        std::string_view name;
        bool shown = true;
    };
    std::vector<CommandFrame> command_frames;
    std::size_t next_lambda = 0;
    std::size_t next_symbol = 0;
};
}

std::string compile_ir(const Node &program, bool enable_eval)
{
    return compile_ir(program, enable_eval, {});
}

std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings)
{
    SourceLibrary library{{SourceModule{"", "", program}}, 0};
    auto &module = library.modules.front();
    module.source = generated_source(module.program);
    return compile_ir(library, enable_eval, bindings);
}

std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay, const SourceText *overlay_source,
                       const Bindings *environment)
{
    return Lowering(enable_eval).compile(library, bindings, overlay, overlay_source, environment);
}

std::string compile_source(std::string_view source, std::string_view filename, bool enable_eval)
{
    return compile_ir(SourceLibrary{{SourceModule{"", "", Read(source, filename),
                                                    {std::string(filename), std::string(source)}}}, 0},
                      enable_eval, {});
}

std::string compile_file(const std::filesystem::path &file, bool enable_eval)
{
    return compile_ir(load_library(file, library_home()), enable_eval, {});
}
}
