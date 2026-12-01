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
#include <atomic>
#include <deque>
#include <map>
#include <set>
#include <iomanip>
#include <sstream>

namespace maindo
{
std::string ir_source_note(const SourceText *document, const Node &node)
{
    if (!document || node.offset == no_offset || node.offset >= document->text.size() ||
        node.offset < document->inspection_prefix || document->name.starts_with("<builtin>/")) return {};
    const auto source = std::string_view(document->text).substr(document->inspection_prefix);
    const auto offset = node.offset - document->inspection_prefix;
    auto note = document->name + ":" + source_position(source, offset) + "  " + syntax_text(node, true);
    for (auto &ch : note)
        if (ch == '\n' || ch == '\r' || ch == '\0') ch = ' ';
    return note;
}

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

// The entry library's name starts with @ so require cannot spell it.
// Diagnostics show the name the user wrote.
std::string shown(std::string_view key)
{
    return std::string(key.starts_with('@') ? key.substr(1) : key);
}

// A capitalized name reads as a type literal, so capitalized module and
// class names come from its annotation.
std::string_view term_name(const Node &node)
{
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return symbol(node);
}

// A module or library name, which may also be spelled as text.
std::string_view name_of(const Node &node)
{
    return node.type == Node::Type::String ? std::string_view(node.lexeme) : term_name(node);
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

struct Scope
{
    std::map<std::string, Value, std::less<>> slots;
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
};

struct Parameter
{
    std::string name;
    const Node *fallback = nullptr;
    std::shared_ptr<const Type> annotation;
    // A command's last parameter may end in ... to collect the remaining forms.
    bool rest = false;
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
    explicit Lowering(bool enable_eval, bool compile_time = false)
        : eval_enabled(enable_eval), compile_time(compile_time) {}

    std::string compile(const SourceLibrary &library, const Bindings &bindings, const Node *overlay,
                        const SourceText *overlay_source, const Bindings *environment = nullptr,
                        SourceDeclarations *declarations = nullptr, const NativeEmission *emission = nullptr,
                        List *module_exports = nullptr)
    {
        source = &library;
        native_emission = emission;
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
            if (emission)
            {
                const auto index = static_cast<std::size_t>(&space - spaces.data());
                if (auto historical = emission->historical.find(index);
                    historical != emission->historical.end())
                    space.native = &historical->second;
                else if (auto spec = emission->modules.find({space.source->library, space.source->name});
                         spec != emission->modules.end())
                    space.native = &spec->second;
            }
            space.program = space.source->program;
            if (!space.source->name.empty())
            {
                space.key = space.source->library + ":" + space.source->name;
                space.storage_key = space.key;
                space.linkage_key = space.key;
                if (emission)
                {
                    space.linkage_key += "#" + emission->entry_symbol;
                    if (space.native)
                    {
                        space.storage_key += "#" + std::to_string(space.native->generation);
                        space.linkage_key = space.storage_key;
                        space.already_linked = space.native->already_linked;
                    }
                    else if (auto builtin = emission->linked_builtins.find({space.source->library, space.source->name});
                             builtin != emission->linked_builtins.end())
                    {
                        space.linkage_key = builtin->second;
                        space.already_linked = true;
                    }
                }
                space.initialize = &module.declare("maindo.init." + space.linkage_key, ptr());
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
            // Like maindo, the built-in std library is always reachable by its own
            // name, so command templates can name its modules whatever alias the
            // caller chose. A module's own alias called std takes precedence.
            for (auto &space : spaces) space.foreign.emplace("std", "std");
        };

        // Commands run while expanding, so a program state stays active.
        ProgramScope program_scope;
        // Fresh names count from zero in every compilation, so the same program
        // compiles to the same IR; a nested compilation restores the outer count.
        struct FreshNames
        {
            std::uint64_t outer = exchange_fresh_names(0);
            ~FreshNames() { exchange_fresh_names(outer); }
        } fresh_names;
        link(true);
        if (compile_time)
        {
            // A command library expands only its commands; everything else is
            // expanded when a command reaches it.
            if (eval_overlay) expanded_overlay = expand(active, std::move(expanded_overlay), eval_document);
        }
        else
        {
            // Expansion finishes before the final link, so declarations that
            // commands produce link like any others.
            std::vector<Node> expanded;
            expanded.reserve(spaces.size());
            for (const auto &space : spaces)
            {
                auto program = space.native && space.already_linked ? space.program
                    : expand_program(space, space.program, &space.source->source);
                if (space.native && !space.already_linked && emission->expanded_modules)
                    emission->expanded_modules->emplace(
                        NativeEmission::ModuleKey{space.source->library, space.source->name}, program);
                expanded.push_back(std::move(program));
            }
            auto next_overlay = eval_overlay ? expand_program(active, *eval_overlay, eval_document) : Node{};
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
            if (emission && emission->nominal_identities) version_nominal_types(overlay ? &expanded_overlay : nullptr);
            link(false);
            if (const auto *prepare = std::getenv("MAINDO_PREPARE_COMMANDS"); prepare && *prepare == '1')
                for (const auto &space : spaces)
                    if (builtin_library(space.source->library))
                        for (const auto &[name, entry] : space.entries)
                            if (entry.is_command() && !hidden(entry)) command_closure(entry);
        }
        overlay = eval_overlay;
        if (module_exports)
        {
            inspect_exports(active, *module_exports);
            return {};
        }
        if (!compile_time) check_program(active, overlay, bindings, overlay_source, environment);
        if (overlay && declarations)
        {
            const auto document = std::make_shared<const SourceText>(*overlay_source);
            static std::atomic<std::uint64_t> next_native_id{1};
            for (const auto &form : overlay->children)
                if (head(form) == "fun" || is_command_declaration(head(form)))
                {
                    const auto name = symbol(form.children[1]);
                    const auto id = next_native_id.fetch_add(1);
                    if (is_command_declaration(head(form)))
                        save_eval_command(id, command_closure(active.entries.at(std::string(name))));
                    auto saved = form;
                    if (head(form) == "fun" && !saved.children.back().annotation &&
                        std::ranges::all_of(active.entries.at(std::string(name)).definition->parameters,
                                            [](const Parameter &parameter) { return bool(parameter.annotation); }))
                        if (auto type = inferred_types.find(&form); type != inferred_types.end() &&
                            type->second.name == "Function")
                            saved.children.back().annotation = std::make_shared<const Type>(type->second.subclass.back());
                    declarations->emplace(name, SourceDeclaration{std::move(saved), document, id});
                }
            staged_declarations = declarations;
            auto type_scope = std::make_shared<EvalTypeScope>();
            type_scope->globals = environment_types;
            if (emission) type_scope->native_context = emission->context;
            for (const auto &[name, entry] : active.entries)
                if (entry.definition && !entry.is_command())
                {
                    if (const auto staged = declarations->find(name); staged != declarations->end())
                        type_scope->functions.emplace(name, staged->second);
                    else
                        type_scope->functions.emplace(name, SourceDeclaration{*entry.form, {}, entry.native_id});
                }
            for (const auto &[name, declaration] : *declarations)
                if (head(declaration.form) == "fun")
                    save_eval_type_scope(declaration.native_id, type_scope);
        }
        const auto collect_local_generics = [&](const Space &space, const Node &program) {
            if (head(program) != "do") return;
            for (const auto &form : program.children)
                if ((head(form) == "$bind" || head(form) == ":=") && form.children.size() == 3 &&
                    head(form.children[2]) == "declare-generic")
                    generic_bindings.emplace(&space, symbol(form.children[1]));
        };
        for (const auto &space : spaces) collect_local_generics(space, space.program);
        if (overlay) collect_local_generics(active, *overlay);
        if (!compile_time)
        {
            prepare_integer_functions();
            use_space(active);
        }

        auto &entry = module.declare(emission ? emission->entry_symbol : "maindo_entry", ptr(), {ptr()});
        native_entry = &entry;
        if (active.initialize && !overlay)
        {
            Code code{entry, &entry.add_block(), {}};
            ensure(code, Scope{}, *base);
            code.block->ret(runtime(code, "md_start", {literal_bytes(active.storage_key), active.initialize->address()}));
        }
        else
        {
            program_body(entry, active, overlay ? *overlay : active.program, bindings,
                         overlay ? overlay_source : &active.source->source, environment, !overlay);
        }
        for (std::size_t function = 0, space = 0;
             function < pending_functions.size() || space < pending.size();)
        {
            if (function < pending_functions.size())
            {
                compile_function(*pending_functions[function++]);
                continue;
            }
            const auto &used = *pending[space++];
            if (used.already_linked) continue;
            if (emission && emission->emitted_builtins && !used.native && used.initialize)
                emission->emitted_builtins->emplace(
                    NativeEmission::ModuleKey{used.source->library, used.source->name}, used.linkage_key);
            if (!compile_time) compile_procedures(used);
            if (!used.initialize) continue;
            const auto &program = compile_time
                ? expanded_definitions.emplace_back(expand_program(used, used.program, &used.source->source))
                : used.program;
            program_body(*used.initialize, used, program, {}, &used.source->source, nullptr, true);
        }
        optimize_dispatch();
        finish_integer_functions();
        return module.str();
    }

private:
    void version_nominal_types(Node *overlay)
    {
        using Declarations = std::map<std::string, const Node *, std::less<>>;
        std::map<const Space *, Declarations> declarations;
        for (const auto &space : spaces)
        {
            if (!space.native) continue;
            auto &local = declarations[&space];
            for (const auto &form : space.program.children)
            {
                if (head(form) != "$bind" || form.children.size() != 3) continue;
                const auto name = symbol(form.children[1]);
                if (name.starts_with("$type-")) local.emplace(name.substr(6), &form);
                if (name.starts_with("$class-")) local.emplace(name.substr(7), &form);
            }
        }

        const auto declaration = [&](const Space &scope, std::string_view name) -> const Space * {
            if (auto found = declarations.find(&scope);
                found != declarations.end() && found->second.contains(name)) return &scope;
            const Space *owner = nullptr;
            for (const auto &[candidate, forms] : declarations)
            {
                if (!forms.contains(name) ||
                    find_module(candidate->source->library, candidate->source->name, &scope) != candidate)
                    continue;
                if (owner) return nullptr;
                owner = candidate;
            }
            return owner;
        };

        std::map<std::pair<const Space *, std::string>, std::string> names;
        for (const auto &[space, local] : declarations)
            for (const auto &[name, definition] : local)
            {
                std::string shape;
                std::set<const Node *> visited;
                const auto describe = [&](const auto &self, const Space &owner, const Node &form) -> void {
                    if (!visited.insert(&form).second) return;
                    const auto syntax = syntax_text(form, true);
                    shape += owner.key + ":" + std::to_string(syntax.size()) + ":" + syntax;
                    const auto visit = [&](const auto &node_visit, const Node &node) -> void {
                        const auto type_visit = [&](const auto &type_self, const Type &type) -> void {
                            if (const auto *dependency = declaration(owner, type.name))
                                self(self, *dependency, *declarations.at(dependency).at(type.name));
                            for (const auto &argument : type.subclass) type_self(type_self, argument);
                        };
                        if (node.annotation) type_visit(type_visit, *node.annotation);
                        for (const auto &child : node.children) node_visit(node_visit, child);
                    };
                    visit(visit, form);
                };
                describe(describe, *space, *definition);
                auto &identities = *native_emission->nominal_identities;
                const auto identity = identities.try_emplace(std::move(shape), identities.size() + 1).first->second;
                names.emplace(std::pair{space, name}, name + "#maindo-" + std::to_string(identity));
            }

        const auto rewrite = [&](const auto &self, const Space &scope, Node &node) -> void {
            if (directive(head(node)) || head(node) == "quote" || is_command_declaration(head(node))) return;
            if (node.annotation)
            {
                auto type = *node.annotation;
                const auto type_rewrite = [&](const auto &recurse, Type &term) -> void {
                    if (const auto *owner = declaration(scope, term.name))
                        term.name = names.at({owner, term.name});
                    for (auto &argument : term.subclass) recurse(recurse, argument);
                };
                type_rewrite(type_rewrite, type);
                node.annotation = std::make_shared<const Type>(std::move(type));
            }
            for (auto &child : node.children) self(self, scope, child);
        };
        for (auto &space : spaces)
            if (space.native) rewrite(rewrite, space, space.program);
        if (overlay) rewrite(rewrite, spaces.at(source->entry), *overlay);
    }

    // Checks the program and every module it reaches, including the
    // built-in ones, before any code is emitted.
    void inspect_exports(const Space &active, List &exports)
    {
        const auto &target = *active.aliases.at("browser-module");
        std::map<std::string, std::string, std::less<>> descriptions;
        std::vector<std::string> values;
        std::vector<const Node *> forms;
        for (const auto &[name, entry] : target.exports)
        {
            if (name.starts_with("$type-") || name.starts_with("$class-"))
                descriptions.try_emplace(name.substr(name.find('-') + 1), "Type");
            else if (entry->is_command())
                descriptions.insert_or_assign(name, head(*entry->form) == "postfix-command" ? "Postfix command" : "Command");
            else if (!name.starts_with('$'))
            {
                values.push_back(name);
                forms.push_back(entry->form);
            }
        }
        std::vector<std::string> types;
        check_program(active, nullptr, {}, nullptr, nullptr, forms, &types);
        for (std::size_t i = 0; i < values.size(); ++i)
            descriptions.insert_or_assign(values[i], std::move(types[i]));
        for (auto &[name, type] : descriptions)
            exports.items.emplace_back(List{{String{name}, String{std::move(type)}}});
    }

    void check_program(const Space &active, const Node *overlay, const Bindings &bindings,
                       const SourceText *overlay_source, const Bindings *environment,
                       std::span<const Node *const> definitions = {}, std::vector<std::string> *types = nullptr)
    {
        std::vector<const Space *> reached{&active};
        std::set<const Space *> seen{&active};
        const auto add = [&](const Space *space) {
            if (space && space->source && seen.insert(space).second) reached.push_back(space);
        };
        add(base);
        if (native_emission)
            for (const auto &candidate : spaces)
                if (candidate.native) add(&candidate);
        const auto visit = [&](const auto &visit, const Scope &scope, const Node &node) -> void {
            if (head(node) == "quote" || is_command_declaration(head(node))) return;
            // Lowering reports the members a module does not export.
            try
            {
                if (const auto *entry = member(scope, node)) add(entry->space);
            }
            catch (const std::exception &) {}
            for (const auto &child : node.children) visit(visit, scope, child);
        };
        for (std::size_t i = 0; i < reached.size(); ++i)
        {
            Scope scope;
            scope.space = reached[i];
            for (const auto *dependency : reached[i]->dependencies) add(dependency);
            visit(visit, scope, reached[i]->program);
            if (i == 0 && overlay) visit(visit, scope, *overlay);
        }
        const auto resolver = [this](const Space &space) {
            return [this, &space](const Node &callee) -> const Node * {
                Scope scope;
                scope.space = &space;
                if (!core_primitive(scope, callee).empty()) return nullptr;
                const auto name = symbol(callee);
                const auto *entry = name.empty() ? member(scope, callee) : resolve(scope, name);
                return entry ? entry->form : nullptr;
            };
        };
        // Type specialization of a saved body uses the same declarations as
        // its native code, including dependencies that have since been replaced.
        std::map<const Node *, const EvalTypeScope *> saved_scopes;
        std::set<const EvalTypeScope *> visited_scopes;
        const auto visit_scope = [&](const auto &visit_scope, const Node &form, std::uint64_t id) -> void {
            auto scope = saved_eval_type_scope(id);
            if (!scope) return;
            saved_scopes.emplace(&form, scope.get());
            if (!visited_scopes.insert(scope.get()).second) return;
            for (const auto &[name, function] : scope->functions)
                if (function.native_id)
                    visit_scope(visit_scope, function.form, function.native_id);
        };
        for (const auto &[name, entry] : active.entries)
            if (entry.native_id && !entry.is_command())
                visit_scope(visit_scope, *entry.form, entry.native_id);

        // The entry comes first, with the names an eval program receives.
        std::vector<TypeModule> modules;
        TypeModule entry{overlay ? overlay : &active.program, overlay ? overlay_source : &active.source->source,
                         resolver(active)};
        // Names an explicit environment supplies belong to no other code.
        if (environment)
            for (const auto &[name, slot] : *environment)
                environment_types.emplace(name, binding_type(slot, native_emission != nullptr));
        for (const auto &[name, slot] : bindings)
            entry.bindings.push_back({name, binding_type(slot, native_emission != nullptr),
                !environment || std::ranges::find(*environment, std::pair{name, slot}) == environment->end()});
        entry.eval = overlay != nullptr;
        entry.environment = environment != nullptr;
        modules.push_back(std::move(entry));
        for (const auto *space : reached)
            if (overlay || space != &active)
                modules.push_back({&space->program, &space->source->source, resolver(*space)});
        for (auto &module : modules)
        {
            const auto *space = module.program == overlay ? &active : nullptr;
            for (const auto *candidate : reached)
                if (&candidate->program == module.program) space = candidate;
            module.space = space;
            if (native_emission)
                module.resolve_saved = [this, &resolver](std::uint64_t context, const Node &callee) -> const Node * {
                    const auto found = native_emission->saved_contexts.find(context);
                    if (found == native_emission->saved_contexts.end()) return nullptr;
                    return resolver(spaces.at(found->second))(callee);
                };
            module.saved_procedure_scope = [&saved_scopes](const Node &form) -> const EvalTypeScope * {
                const auto found = saved_scopes.find(&form);
                return found == saved_scopes.end() ? nullptr : found->second;
            };
            if (space == &active)
            {
                for (const auto &[name, type] : environment_types)
                    module.environment_bindings.push_back({name, type, true});
                module.environment_procedure = [this, &active](const Node &form) {
                    const auto *entry = own(active, symbol(form.children[1]));
                    return entry && entry->form == &form && entry->definition && !entry->is_command() &&
                        (entry->native_id || entry->definition->document == eval_document);
                };
            }
            module.module_exports = [this, space](const Node &node) -> std::optional<TypeModule::Exports> {
                Scope scope;
                scope.space = space;
                const auto name = symbol(node);
                // A library's value lists its modules.
                if (!name.empty() && space && space->foreign.contains(name))
                {
                    TypeModule::Exports modules;
                    for (const auto &candidate : spaces)
                        if (candidate.source->library == space->foreign.at(std::string(name)))
                            modules.emplace_back(candidate.source->name, &candidate.program);
                    return modules;
                }
                const Space *target = nullptr;
                try { target = module_ref(scope, node); }
                catch (const std::exception &) {}
                if (!target) return std::nullopt;
                TypeModule::Exports exports;
                for (const auto &[export_name, entry] : target->exports)
                    if (!entry->is_command() && !export_name.starts_with('$')) exports.emplace_back(export_name, entry->form);
                return exports;
            };
        }
        if (types)
        {
            *types = describe_definition_types(modules, definitions);
            return;
        }
        check_types(modules, [&](const Node &expression, const Type &type) {
            inferred_types.insert_or_assign(&expression, type);
        });
        if (environment && overlay)
            for (const auto &form : overlay->children)
                if (head(form) == "$bind" && form.children.size() == 3)
                    if (const auto type = inferred_types.find(&form.children[2]); type != inferred_types.end())
                        environment_types.insert_or_assign(std::string(symbol(form.children[1])),
                            form.children[1].annotation ? *form.children[1].annotation : type->second);
    }

    static IRType ptr() { return IRType::pointer(); }
    static IRType i64() { return IRType::integer(64); }
    static Value size(std::size_t n) { return Value::unsigned_int(i64(), n); }
    static Value null() { return Value::null_pointer(); }

    void program_body(Function &function, const Space &space, const Node &program,
                      const Bindings &bindings, const SourceText *document,
                      const Bindings *environment = nullptr, bool module_body = false)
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
        for (std::size_t i = 0; i < bindings.size(); ++i)
        {
            const auto &[name, slot] = bindings[i];
            auto value = runtime(code, "md_import", {function.parameter(0), size(i)});
            scope.slots.emplace(name, value);
            if (environment && std::ranges::find(*environment, bindings[i]) != environment->end())
            {
                scope.environment_names.insert(name);
                effect(code, "md_track_eval_binding", {module.bytes(name), value});
            }
        }
        // A command library never runs Base's top level: a command initializes
        // only the modules whose values it reads.
        if ((!space.initialize || &program == eval_overlay) && !compile_time) ensure(code, scope, *base);
        if (&code.function == native_entry && native_emission)
            for (const auto &candidate : spaces)
                if (!candidate.already_linked && candidate.initialize &&
                    native_emission->modules.contains({candidate.source->library, candidate.source->name}))
                    ensure(code, scope, candidate);
        if (module_body)
            for (const auto *dependency : space.dependencies)
                ensure(code, scope, *dependency);
        if (&program == eval_overlay && staged_declarations)
            for (const auto &[name, declaration] : *staged_declarations)
                if (head(declaration.form) == "fun")
                    effect(code, "md_save_eval_function",
                           {size(declaration.native_id), entry_value(code, scope, space.entries.at(name))});
        auto result = runtime(code, "md_empty_slot");
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        const Node *result_form = &program;
        const auto value = head(program) == "do"
            ? sequence(code, scope, program.children, true, &result_form)
            : expression(code, scope, program);
        {
            Function::SourceScope source(function, native_emission && result_form
                ? ir_source_note(document, *result_form) : "");
            effect(code, "md_assign", {result, value});
        }
        cleanup(code, 0);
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
                // Before expansion, command bodies see the module's values in
                // the two shapes that declare them: name := value, and
                // generic name Types -> Result.
                const bool generic_declaration = head(form) == "generic" && form.children.size() >= 4 &&
                    symbol(form.children[form.children.size() - 2]) == "->";
                const auto kind = head(form) == "$bind" || generic_declaration ? std::string_view(":=") : head(form);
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
                check_bindable(name);
                check(!procedure || !compiler_form(name), "cannot define " + name + ": it names a built-in form");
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
                    if (!overlay)
                        if (const auto saved = space.source->native_declarations.find(name);
                            saved != space.source->native_declarations.end() &&
                            (!compile_time || is_command_declaration(kind)))
                            entry.native_id = saved->second;
                    if (kind == "fun")
                    {
                        if (!entry.native_id)
                        {
                            auto linkage = space.key.empty()
                                ? (native_emission ? native_emission->entry_symbol + "." + name : name)
                                : space.linkage_key + "." + name;
                            entry.function = &module.declare("maindo.fun." + linkage, ptr(), {ptr(), ptr()});
                        }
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

    // These forms are lowered before ordinary name resolution, so a
    // definition by one of their names could never be called.
    static bool compiler_form(std::string_view name)
    {
        static constexpr std::string_view forms[]{
            ".", "do", "quote", "read",
            "eval", "$repl-input", "$repl-module-exports", "return", "$if", "$while", "catch-raised",
            "lambda", "read-ref", "@", "write-ref", "ref", "&",
            "move", "fun", "$bind", "$set", "$rebind", "$set-field", "$local"
        };
        return directive(name) || is_command_declaration(name) ||
               std::ranges::find(forms, name) != std::end(forms);
    }

    static bool native_call_name(std::string_view name) { return !compiler_form(name); }

    void prepare_integer_functions()
    {
        core = find_module("maindo", "Core");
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
                return core && target && target == own(*core, name);
            };
            for (const auto &[name, entry] : space.entries)
            {
                if (space.already_linked || !integer_signature(&entry)) continue;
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
                                }, native_emission ? entry.definition->document : nullptr);

        for (const auto &[operators, guard] : integer_guards)
        {
            auto *block = &guard->add_block();
            auto allowed = Value::boolean(true);
            if (numeric_aliases_possible)
                allowed = *block->call(module.declare("md_native_int_types", IRType::integer(1)));
            for (unsigned i = 0; i < integer_methods.size(); ++i)
            {
                if (!(operators & (1u << i))) continue;
                const auto name = core->key + "." + std::string(integer_generic(static_cast<IntegerOperator>(i)));
                const auto valid = [&] {
                    if (native_emission)
                    {
                        auto &test = module.declare("md_native_int_operator_at", IRType::integer(1),
                                                    {ptr(), ptr(), i64()});
                        return *block->call(test, {literal_bytes(core->key), literal_bytes(name), size(i)});
                    }
                    if (!integer_methods[i]) return Value::boolean(false);
                    auto &test = module.declare("md_native_int_operator", IRType::integer(1), {ptr(), ptr(), ptr()});
                    return *block->call(test, {literal_bytes(core->key), literal_bytes(name),
                                              integer_methods[i]->address()});
                }();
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
            {
                auto definition = *entry.definition;
                if (staged_declarations && definition.document == eval_document)
                    if (auto found = staged_declarations->find(name); found != staged_declarations->end())
                        definition.defining_environment = found->second.native_id;
                procedure(*entry.function, definition, {}, name);
            }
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
        if (entry && base && entry == own(*base, "=")) return nullptr;
        // A command runs before its program, so a program's module values do not
        // exist yet; in a command, those names are ordinary locals.
        if (entry && compile_time && entry->is_value() && !builtin_library(entry->space->source->library))
            return nullptr;
        return entry;
    }

    const Entry *find_entry(const Scope &scope, std::string_view name) const
    {
        if (name.empty() || scope.slots.contains(name)) return nullptr;
        if (scope.space)
        {
            if (auto *entry = own(*scope.space, name)) return entry;
            if (auto it = scope.space->imports.find(name); it != scope.space->imports.end()) return it->second;
        }
        if (auto it = base->exports.find(name); it != base->exports.end()) return it->second;
        return nullptr;
    }

    Space *find_module(std::string_view library, std::string_view name, const Space *caller = nullptr)
    {
        return const_cast<Space *>(std::as_const(*this).find_module(library, name, caller));
    }

    const Space *find_module(std::string_view library, std::string_view name, const Space *caller = nullptr) const
    {
        auto canonical = capital_name(public_nominal_name(name));
        std::optional<std::uint64_t> pinned;
        if (caller && caller->native && caller->native->dependencies)
        {
            const auto &dependencies = *caller->native->dependencies;
            if (auto found = dependencies.find({std::string(library), canonical}); found != dependencies.end())
                pinned = found->second;
        }
        for (const auto &space : spaces)
            if (space.source->library == library && space.source->name == canonical &&
                (!pinned || (space.native && space.native->generation == *pinned)))
                return &space;
        return nullptr;
    }

    // A name bound in scope or in its module, which then cannot name a
    // module or library.
    bool bound(const Scope &scope, std::string_view name) const
    {
        return scope.slots.contains(name) ||
            (scope.space && (own(*scope.space, name) || scope.space->imports.contains(name)));
    }

    std::string_view foreign(const Scope &scope, const Node &node) const
    {
        if (!scope.space || bound(scope, symbol(node))) return {};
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
                auto *result = find_module(library, term_name(node.children[2]), scope.space);
                check(result, "unknown module " + std::string(library) + "." +
                                  std::string(term_name(node.children[2])));
                return result;
            }
            return nullptr;
        }
        auto name = term_name(node);
        if (name.empty() || bound(scope, name)) return nullptr;
        if (auto it = scope.space->aliases.find(name); it != scope.space->aliases.end()) return it->second;
        return find_module(scope.space->source ? scope.space->source->library : "", name, scope.space);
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
        check(entry != space->exports.end(), "module " + shown(space->key) + " does not export " + std::string(name));
        if (owner) *owner = space;
        return entry->second;
    }

    // Core is where primitives live: maindo.Core.name reaches the primitive
    // when Core defines nothing by that name. Commands spell primitives this
    // way so that no definition at the call site can replace them.
    std::string_view core_primitive(const Scope &scope, const Node &callee) const
    {
        if (head(callee) != "." || callee.children.size() != 3) return {};
        const auto name = symbol(callee.children[2]);
        if (name.empty() || !find_primitive(name)) return {};
        const auto *space = module_ref(scope, callee.children[1]);
        if (!space || space != find_module("maindo", "Core") || space->entries.contains(name)) return {};
        return name;
    }

    // The names that declare name: the name itself and its class and type
    // companions, as far as names has them.
    static std::vector<std::string> declared_names(const std::map<std::string, const Entry *, std::less<>> &names,
                                                   std::string_view name)
    {
        std::vector<std::string> found;
        for (auto candidate : {std::string(name), "$class-" + std::string(name), "$type-" + std::string(name)})
            if (names.contains(candidate)) found.push_back(std::move(candidate));
        return found;
    }

    void link_exports(Space &space, bool preliminary)
    {
        if (linked.contains(&space)) return;
        check(linking.insert(&space).second, "cyclic include of " + shown(space.key));
        const auto &program = space.program;
        const auto *document = &space.source->source;
        for (const auto &form : program.children)
        {
            if (head(form) != "include") continue;
            at_form(document, form, "module linkage", [&] {
                const auto &parts = form.children;
                check(parts.size() == 2, "include expects a module name");
                auto *target = find_module(space.source->library, name_of(parts[1]), &space);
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
                check(parts.size() == 2 && is_list_form(parts[1]), "export expects a list of names");
                explicit_exports = true;
                for (std::size_t i = 1; i < parts[1].children.size(); ++i)
                {
                    const auto name = term_name(parts[1].children[i]);
                    const auto found = declared_names(definitions, name);
                    check(preliminary || !found.empty(), "cannot export undefined name " + std::string(name));
                    for (const auto &declared : found) space.exports.insert(*definitions.find(declared));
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
                        target = find_module(alias->second, term_name(qualified[2]), &space);
                }
                else target = find_module(space.source->library, name_of(p[1]), &space);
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
                auto import = [&](std::string_view name, bool listed)
                {
                    const bool saved_directive = native_emission && &program == eval_overlay &&
                        form.offset < native_emission->saved_directive_bytes;
                    if ((preliminary || saved_directive) && !target->exports.contains(name)) return;
                    check(target->exports.contains(name), "module " + shown(target->key) + " does not export " + std::string(name));
                    // A name listed for import cannot also be defined here:
                    // the definition would silently replace the import.
                    check(preliminary || !listed || !own(space, name),
                          std::string(name) + " is imported from " + shown(target->key) + " and also defined in this module");
                    auto *entry = target->exports.at(std::string(name));
                    auto [it, inserted] = space.imports.try_emplace(std::string(name), entry);
                    check(preliminary || inserted || it->second == entry || own(space, name), "ambiguous import of " + std::string(name));
                };
                if (kind == "import" && option.empty())
                    for (const auto &[name, entry] : target->exports) import(name, false);
                if (option == "import")
                {
                    check(is_list_form(p[3]), "selective import expects a list");
                    for (std::size_t i = 1; i < p[3].children.size(); ++i)
                    {
                        const auto name = term_name(p[3].children[i]);
                        auto found = declared_names(target->exports, name);
                        // A name the module does not export reports as missing.
                        if (found.empty()) found.emplace_back(name);
                        for (const auto &declared : found) import(declared, true);
                    }
                }
            });
        }
    }

    // nothing, true and false always read as literals, so binding them
    // would have no effect.
    static void check_bindable(std::string_view name)
    {
        check(name != "nothing" && name != "true" && name != "false",
              "cannot bind " + std::string(name) + ": it names a literal");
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
            const bool rest = name.size() > 3 && name.ends_with("...");
            if (rest)
            {
                check(i + 2 == parts.size() || (i + 3 == parts.size() && is_type_node(parts[i + 1])),
                      "only the last parameter can collect the remaining arguments");
                check(!optional, "a parameter that collects the remaining arguments cannot have a default");
                name.remove_suffix(3);
            }
            check_bindable(name);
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
            // The type of a rest parameter is that of each argument it collects.
            if (rest && annotation) annotation = std::make_shared<const Type>(Type{"List", {*annotation}});
            result.parameters.push_back({std::string(name), optional ? &parameter.children[2] : nullptr,
                                         std::move(annotation), rest});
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
            name == "md_invoke" || name == "md_eval_source" || name == "md_repl_input" ||
            name == "md_read" || name == "md_global" || name == "md_initialize" || name == "md_copy" ||
            name == "md_set" || name == "md_rebind" || name == "md_global_set" || name == "md_read_ref" || name == "md_write_ref" || name == "md_set_field")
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
                return bits ? Value::pointer_bits(bits)
                            : runtime(code, "md_integer", {Value::signed_int(i64(), integer->value)});
            }
            if (const auto *real = value.get_if<Real>())
            {
                const auto bits = value_abi::real(real->value);
                return bits ? Value::pointer_bits(bits)
                            : runtime(code, "md_real", {Value::floating(IRType::f64(), real->value)});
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

    Function *integer_primitive(const Primitive &primitive)
    {
        if constexpr (sizeof(std::uintptr_t) != 8) return nullptr;
        using llvm_ir::IntOp;
        using llvm_ir::IntPredicate;
        using namespace value_abi;
        const auto name = primitive.name;
        const bool compare = name == "<" || name == "number-less-or-equal" || name == "==";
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
            const auto predicate = name == "==" ? IntPredicate::Eq :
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
    }

    void cleanup(Code &code, std::size_t depth)
    {
        for (std::size_t i = code.locals.size(); i > depth; --i)
            effect(code, "md_drop", {code.locals[i - 1]});
    }

    Value sequence(Code &code, Scope scope, const std::vector<Node> &parts, bool top,
                   const Node **result_form = nullptr)
    {
        if (result_form) *result_form = nullptr;
        scope.definitions.clear();
        scope.top_level = top;
        auto depth = code.locals.size();
        auto result = constant(code, Nothing{});
        for (std::size_t i = 1; i < parts.size() && !code.returned; ++i)
        {
            if (top && (is_command_declaration(head(parts[i])) || head(parts[i]) == "fun" || directive(head(parts[i])))) continue;
            effect(code, "md_drop", {result});
            if (result_form) *result_form = &parts[i];
            result = expression(code, scope, parts[i]);
        }
        cleanup(code, depth);
        code.locals.resize(depth, null());
        return result;
    }

    // The value a literal node stands for: a number, text, a character, a
    // type, or one of the names nothing, true and false.
    static std::optional<Object> literal(const Node &node)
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

    // Lowers node in a copy of scope: the names it binds end with it.
    Value scoped(Code &code, Scope scope, const Node &node)
    {
        scope.definitions.clear();
        scope.top_level = false;
        const auto depth = code.locals.size();
        auto value = expression(code, scope, node);
        cleanup(code, depth);
        code.locals.resize(depth, null());
        return value;
    }

    // ($if condition then else), with else optional: the only branch.
    Value branch(Code &code, const Scope &scope, const Node &condition, const Node &then,
                 const Node *otherwise)
    {
        auto result = runtime(code, "md_empty_slot");
        auto &yes = code.function.add_block();
        auto *no = otherwise ? &code.function.add_block() : nullptr;
        auto &end = code.function.add_block();
        const auto depth = code.locals.size();
        auto test_scope = scope;
        auto test = expression(code, test_scope, condition);
        const bool condition_returned = code.returned;
        auto truthy = boolean(code, test);
        code.block->branch(truthy, yes, no ? *no : end);
        const auto arm = [&](Block &block, const Node &body) {
            code.block = &block;
            code.returned = condition_returned;
            // Each arm binds in its own scope: a name made in one arm does not
            // exist on the other path.
            effect(code, "md_assign", {result, scoped(code, test_scope, body)});
            code.block->jump(end);
        };
        arm(yes, then);
        if (no) arm(*no, *otherwise);
        code.block = &end;
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.returned = condition_returned;
        return result;
    }

    Value catch_raised(Code &code, const Scope &scope, const std::vector<Node> &parts)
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
        auto recovery = expression(code, handler_scope, parts[3]);
        effect(code, "md_assign", {result, recovery});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = body_returned && code.returned;
        return result;
    }

    // ---------------------------------------------------------------------
    // Expansion. A command is compiled like any other code and runs while the
    // program compiles: it receives its arguments as syntax and returns the
    // syntax that replaces the call. Expansion finishes before type checking.

    // The command a form calls: one defined in or imported into the space, or
    // Base's. Local bindings never shadow a command.
    const Entry *command_entry(const Space &space, const Node &form) const
    {
        if (form.type != Node::Type::List || form.children.empty()) return nullptr;
        Scope scope;
        scope.space = &space;
        const auto &callee = form.children.front();
        const Entry *entry = nullptr;
        if (const auto name = symbol(callee); !name.empty()) entry = resolve(scope, name);
        else if (head(callee) == ".") entry = member(scope, callee, nullptr, true);
        return entry && entry->is_command() ? entry : nullptr;
    }

    // A command that takes no arguments, named alone on a line, is a call.
    // Only such commands: a value with a command's name stays a value.
    Node statement(const Space &space, Node node) const
    {
        if (node.type != Node::Type::Symbol) return node;
        Node call{Node::Type::List, {}, {node}, node.offset};
        const auto *entry = command_entry(space, call);
        return entry && entry->definition->parameters.empty() ? call : node;
    }

    Node expand(const Space &space, Node node, const SourceText *document, unsigned depth = 0)
    {
        if (node.type != Node::Type::List || node.children.empty()) return node;
        const auto op = head(node);
        if (op == "quote" || is_command_declaration(op)) return node;
        if (const auto *entry = command_entry(space, node))
            return expand(space, run_command(*entry, node, document, depth), document, depth + 1);
        if (op == "do")
            for (std::size_t i = 1; i < node.children.size(); ++i)
                node.children[i] = statement(space, std::move(node.children[i]));
        for (auto &child : node.children) child = expand(space, std::move(child), document, depth);
        // maindo.Core.name for a primitive becomes the plain name wherever no
        // definition here takes the name; locals never replace a primitive.
        if (core_member(node).empty()) return node;
        Scope scope;
        scope.space = &space;
        if (const auto name = core_primitive(scope, node.children.front()); !name.empty() && !resolve(scope, name))
        {
            const auto offset = node.children.front().offset;
            node.children.front() = Node{Node::Type::Symbol, std::string(name), {}, offset};
        }
        return node;
    }

    // At file scope a command may return a block of declarations; its forms
    // join the file instead of opening a scope.
    void expand_top(const Space &space, Node form, const SourceText *document, std::vector<Node> &out,
                    unsigned depth = 0)
    {
        form = statement(space, std::move(form));
        if (const auto *entry = command_entry(space, form); entry && !is_command_declaration(head(form)))
        {
            auto result = run_command(*entry, form, document, depth);
            if (head(result) == "do")
                for (std::size_t i = 1; i < result.children.size(); ++i)
                    expand_top(space, std::move(result.children[i]), document, out, depth + 1);
            else
                expand_top(space, std::move(result), document, out, depth + 1);
            return;
        }
        out.push_back(expand(space, std::move(form), document, depth));
    }

    Node expand_program(const Space &space, const Node &program, const SourceText *document)
    {
        if (head(program) != "do") return expand(space, program, document);
        Node expanded{Node::Type::List, program.lexeme, {program.children.front()}, program.offset};
        for (std::size_t i = 1; i < program.children.size(); ++i)
            expand_top(space, program.children[i], document, expanded.children);
        return expanded;
    }

    // Syntax a command built has no location of its own; it reports at the call.
    static void locate(Node &node, std::uint32_t offset)
    {
        if (node.offset == no_offset) node.offset = offset;
        for (auto &child : node.children) locate(child, offset);
    }

    Node run_command(const Entry &entry, const Node &form, const SourceText *document, unsigned depth)
    {
        Node result;
        const auto located = !document || document->name.empty() ? std::string{}
            : "  expanding " + entry.name + " (" + document->name + ':' +
              source_position(document->text, form.offset) + ")\n";
        try
        {
            expand_call(entry, form, depth, result);
        }
        catch (const Diagnostic &error)
        {
            if (located.empty()) throw;
            throw Diagnostic(error.what(), error.details + located, error.original);
        }
        catch (const std::exception &error)
        {
            if (located.empty()) throw;
            throw Diagnostic(error.what(), source_trace(*document, form.offset, "expanding " + entry.name),
                             std::current_exception());
        }
        return result;
    }

    void expand_call(const Entry &entry, const Node &form, unsigned depth, Node &result)
    {
        check(depth < 256, "command expansion nesting limit exceeded");
        const auto &parameters = entry.definition->parameters;
        const bool rest = !parameters.empty() && parameters.back().rest;
        const auto fixed = parameters.size() - (rest ? 1 : 0);
        const auto given = form.children.size() - 1;
        check(rest ? given >= fixed : given == fixed, "wrong argument count for command " + entry.name);
        std::vector<Object> arguments;
        for (std::size_t i = 0; i < fixed; ++i) arguments.emplace_back(form.children[i + 1]);
        if (rest)
        {
            List extra;
            for (std::size_t i = fixed; i < given; ++i) extra.items.emplace_back(form.children[i + 1]);
            arguments.emplace_back(std::move(extra));
        }
        const auto closure = command_closure(entry);
        try { result = syntax_node(invoke(closure, std::move(arguments))); }
        catch (const Raised &error) { throw std::runtime_error(error.what()); }
        locate(result, form.offset);
    }

    // The commands a body runs while compiling: calls outside quoted syntax.
    static void compile_time_calls(const Node &node, std::set<std::string_view> &names)
    {
        if (node.type != Node::Type::List || head(node) == "quote") return;
        if (const auto name = head(node); !name.empty()) names.insert(name);
        for (const auto &child : node.children) compile_time_calls(child, names);
    }

    // Commands of one module compile together, in as few JIT images as their
    // uses of each other allow: a command whose body runs another command of
    // the same module waits for that command's batch.
    std::vector<const Entry *> command_batch(const Entry &command)
    {
        const auto &space = *command.space;
        std::map<const Entry *, unsigned> layers;
        std::set<const Entry *> visiting;
        const auto layer = [&](const auto &layer, const Entry &entry) -> unsigned {
            if (const auto known = layers.find(&entry); known != layers.end()) return known->second;
            check(visiting.insert(&entry).second,
                  "command " + entry.name + " uses itself while compiling");
            std::set<std::string_view> names;
            compile_time_calls(*entry.definition->body, names);
            unsigned result = 0;
            for (const auto name : names)
                if (const auto *other = own(space, name); other && other->is_command() && other != &entry)
                    result = std::max(result, layer(layer, *other) + 1);
            visiting.erase(&entry);
            return layers[&entry] = result;
        };
        const auto wanted = layer(layer, command);
        std::vector<const Entry *> batch;
        for (const auto &[name, entry] : space.entries)
            if (entry.is_command() && !entry.native_id && !hidden(entry) && layer(layer, entry) == wanted) batch.push_back(&entry);
        return batch;
    }

    // The loader renames user libraries called maindo or std, so only the
    // compiled-in modules carry these names.
    static bool builtin_library(std::string_view name) { return name == "maindo" || name == "std"; }

    bool hidden(const Entry &entry) const { return base && &entry == own(*base, "="); }

    Object command_closure(const Entry &entry)
    {
        if (entry.native_id) return saved_eval_command(entry.native_id);
        if (const auto found = command_closures.find(&entry); found != command_closures.end())
            return found->second;
        check(!compiling_commands.contains(&entry),
              "command " + entry.name + " is needed while it is still being compiled");
        const auto batch = command_batch(entry);
        for (const auto *command : batch) compiling_commands.insert(command);
        struct Done
        {
            std::set<const Entry *> &compiling;
            const std::vector<const Entry *> &batch;
            ~Done() { for (const auto *command : batch) compiling.erase(command); }
        } done{compiling_commands, batch};

        const auto &space = *entry.space;
        Node list = list_form({});
        for (const auto *command : batch)
        {
            Node lambda{Node::Type::List, {}, {{Node::Type::Symbol, "lambda", {}}}};
            for (const auto &parameter : command->definition->parameters)
                lambda.children.push_back({Node::Type::Symbol, parameter.name, {}});
            lambda.children.push_back(*command->definition->body);
            list.children.push_back(std::move(lambda));
        }
        const Node overlay{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(list)}};
        // A command library compiles in its module and the modules that module
        // and the commands reach; eval code can define commands no module
        // text contains. The key names everything the compiled code depends
        // on, so a cached library can be reused without compiling it again.
        const bool builtin = builtin_library(space.source->library);
        std::optional<SourceModule> overlay_context;
        if (eval_overlay && &space == &spaces[source->entry] && !compile_time)
        {
            overlay_context = *space.source;
            auto &context = *overlay_context;
            std::erase_if(context.program.children, [](const Node &form) {
                return head(form) == "fun" || is_command_declaration(head(form));
            });
            const auto document = std::make_shared<const SourceText>(*eval_document);
            for (const auto &[name, definition] : space.entries)
                if (definition.definition)
                {
                    context.program.children.push_back(*definition.form);
                    if (definition.definition->document == eval_document)
                    {
                        context.definition_sources.insert_or_assign(name, document);
                        context.native_declarations.erase(name);
                    }
                }
        }
        std::vector<std::size_t> reached;
        if (!builtin)
        {
            auto names = named_modules(overlay, space.source->library);
            names.emplace(names.begin(), space.source->library, space.source->name);
            reached = reachable_modules(*source, std::move(names));
        }
        std::ostringstream description;
        description << compiler_identity() << '\n' << MAINDO_JIT_OBJECT_ABI << '\n'
                    << builtin_identity() << '\n';
        for (const auto index : reached)
            if (const auto &module = source->modules[index]; !builtin_library(module.library))
                description << module.library << ':' << module.name << '\n' << module.source.text << '\n';
        if (overlay_context) encode(description, pack_library(SourceLibrary{{*overlay_context}, 0}));
        encode(description, overlay);
        // Compiling a batch must never need the same batch again; stop instead of recursing.
        // The file name starts with what the batch is, so a new build replaces an outdated one.
        std::string commands = space.key;
        for (const auto *command : batch) commands += ' ' + command->name;
        const auto key = stable_hash(commands) + '.' + stable_hash(description.str());
        static thread_local std::set<std::string> building;
        check(building.insert(key).second,
              "command " + entry.name + " is needed while it is still being compiled");
        struct Built
        {
            std::set<std::string> &building;
            const std::string &key;
            ~Built() { building.erase(key); }
        } built{building, key};
        const auto library = load_commands(key, [&] {
            // The module comes first among the modules it reaches.
            SourceLibrary context;
            if (builtin)
            {
                context.modules = builtin_modules();
                const auto found = std::ranges::find_if(context.modules, [&](const SourceModule &module) {
                    return module.library == space.source->library && module.name == space.source->name;
                });
                context.entry = static_cast<std::size_t>(found - context.modules.begin());
            }
            for (const auto index : reached) context.modules.push_back(source->modules[index]);
            if (overlay_context) context.modules.at(context.entry) = *overlay_context;
            return Lowering(false, true).compile(context, {}, &overlay, &context.modules[context.entry].source);
        });
        const auto &closures = as<List>(library).items;
        check(closures.size() == batch.size(), "command library does not match its commands");
        for (std::size_t i = 0; i < batch.size(); ++i) command_closures.emplace(batch[i], closures[i]);
        return command_closures.at(&entry);
    }

    static std::string stable_hash(std::string_view text)
    {
        std::uint64_t hash = 14695981039346656037ull;
        for (const unsigned char byte : text) hash = (hash ^ byte) * 1099511628211ull;
        std::ostringstream out;
        out << std::hex << std::setw(16) << std::setfill('0') << hash << '-' << std::dec << text.size();
        return out.str();
    }

    static std::string_view compiler_identity()
    {
#ifdef MAINDO_SOURCE_HASH
        return MAINDO_SOURCE_HASH;
#else
        return "development";
#endif
    }

    static const std::string &builtin_identity()
    {
        static const auto identity = [] {
            std::string text;
            for (const auto &module : builtin_modules()) text += module.source.name + '\n' + module.source.text;
            return stable_hash(text);
        }();
        return identity;
    }

    void procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures,
                   std::string_view name,
                   const std::map<std::string, Type, std::less<>> *captured_types = nullptr)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        scope.space = definition.space;
        scope.defining_environment = definition.defining_environment;
        scope.document = definition.document;
        code.document = definition.document;
        code.offset = definition.body->offset;
        code.function_name = name;
        Function::SourceScope source(function, native_emission ? ir_source_note(code.document, *definition.body) : "");
        trace_enter(code, code.function_name, code.document);
        trace_site(code);
        auto args = function.parameter(0);
        List signature;
        const bool rest = !definition.parameters.empty() && definition.parameters.back().rest;
        for (const auto &parameter : definition.parameters)
        {
            if (parameter.rest) signature.items.emplace_back(List{{Symbol{parameter.name}}});
            else if (parameter.fallback) signature.items.emplace_back(String{parameter.name});
            else signature.items.emplace_back(Symbol{parameter.name});
        }
        std::ostringstream encoded_signature;
        encode(encoded_signature, signature);
        const auto serialized = encoded_signature.str();
        args = runtime(code, rest ? "md_bind_rest" : "md_bind_procedure",
                       {args, size(definition.parameters.size()), literal_bytes(serialized), size(serialized.size())});
        for (std::size_t i = 0; i < captures.size(); ++i)
        {
            auto slot = runtime(code, "md_pop", {function.parameter(1), size(i)});
            scope.slots.emplace(captures[i], slot);
            if (captured_types)
                if (const auto type = captured_types->find(captures[i]); type != captured_types->end())
                    scope.annotations.emplace(type->first, type->second);
            code.locals.push_back(slot);
        }
        for (std::size_t i = 0; i < definition.parameters.size(); ++i)
        {
            const auto &parameter = definition.parameters[i];
            auto slot = runtime(code, "md_pop_argument", {args, size(i)});
            if (parameter.fallback)
            {
                auto storage = code.block->stack_slot(ptr());
                code.block->store(slot, storage);
                auto &use_default = function.add_block();
                auto &ready = function.add_block();
                auto missing = code.block->compare(llvm_ir::IntPredicate::Eq, slot, null());
                code.block->branch(missing, use_default, ready);
                code.block = &use_default;
                auto value = runtime(code, "md_slot", {scoped(code, scope, *parameter.fallback)});
                code.block->store(value, storage);
                code.block->jump(ready);
                code.block = &ready;
                slot = ready.load(storage);
            }
            if (parameter.annotation) scope.annotations.insert_or_assign(parameter.name, *parameter.annotation);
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
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        code.block->jump(end);
        code.block = &end;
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

    // A procedure's runtime type: its declared types, with the result the
    // type checker found for an undeclared one.
    Type procedure_signature(const Definition &definition, const Node &form)
    {
        if (const auto inferred = inferred_types.find(&form);
            inferred != inferred_types.end() && inferred->second.name == "Function")
            return inferred->second;
        Type signature{"Function", {}};
        for (const auto &parameter : definition.parameters)
            signature.subclass.push_back(parameter.annotation ? *parameter.annotation : Type{"Object", {}});
        signature.subclass.push_back(definition.body->annotation ? *definition.body->annotation : Type{"Object", {}});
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
        return expected == Type{"Object", {}} || actual == expected ||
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
            Type type{"Object", {}};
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
        if (native_emission) wrapper.make_local();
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
        if (integer)
        {
            const auto index = static_cast<unsigned>(*op);
            integer_methods[index] = &function;
            effect(code, "md_note_native_int_operator", {size(index), function.address()});
        }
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
        if (native_emission) function.make_local();
        if (method && names.empty())
        {
            MethodCandidate candidate{&function, {}};
            for (const auto &parameter : definition.parameters)
                candidate.parameters.push_back(parameter.annotation ? *parameter.annotation : Type{"Object", {}});
            method_candidates[*method].push_back(std::move(candidate));
            record_numeric_method(code, *method, scope, definition, function);
        }
        auto local = definition;
        local.space = scope.space;
        local.document = scope.document;
        local.defining_environment = scope.defining_environment;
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
            constant(code, procedure_signature(definition, lambda)), closure_source(code, lambda, parameters)});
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
                    auto id = entry.native_id;
                    if (!id && staged_declarations)
                        if (const auto staged = staged_declarations->find(name); staged != staged_declarations->end())
                            id = staged->second.native_id;
                    if (id) active.native_declarations.insert_or_assign(name, id);
                    else active.native_declarations.erase(name);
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

    // A call reaches a function. A command library compiles each function it
    // reaches; a program compiles every function of each module it uses.
    void reach(Code &code, const Scope &scope, const Entry &entry)
    {
        if (!compile_time)
        {
            ensure(code, scope, *entry.space);
            return;
        }
        if (queued_functions.insert(&entry).second) pending_functions.push_back(&entry);
    }

    void compile_function(const Entry &entry)
    {
        const auto *document = entry.definition->document;
        const auto &form = expanded_definitions.emplace_back(expand(*entry.space, *entry.form, document));
        auto definition = define(form.children, 2);
        definition.space = entry.space;
        definition.document = document;
        if (staged_declarations && document == eval_document)
            if (auto found = staged_declarations->find(entry.name); found != staged_declarations->end())
                definition.defining_environment = found->second.native_id;
        procedure(*entry.function, definition, {}, entry.name);
    }

    void use_space(const Space &space)
    {
        if (space.source && used.insert(&space).second)
            pending.push_back(&space);
    }

    void ensure(Code &code, const Scope &scope, const Space &space)
    {
        if (space.already_linked && space.native) return;
        if (!space.already_linked) use_space(space);
        if (space.initialize && scope.space != &space)
            effect(code, "md_initialize", {literal_bytes(space.storage_key), space.initialize->address()});
    }

    Value global_slot(Code &code, const Scope &scope, const Entry &entry)
    {
        ensure(code, scope, *entry.space);
        return runtime(code, "md_global", {literal_bytes(entry.space->storage_key + "." + entry.name)});
    }

    // A value of the current module, which only its own code may rebind,
    // move or borrow.
    const Entry *module_binding(const Scope &scope, std::string_view name) const
    {
        const auto *entry = resolve(scope, name);
        return entry && entry->is_value() && entry->space == scope.space ? entry : nullptr;
    }

    // The slot of a local or of a value of the current module.
    std::optional<Value> binding_slot(Code &code, const Scope &scope, std::string_view name)
    {
        if (const auto local = scope.slots.find(name); local != scope.slots.end()) return local->second;
        if (auto slot = environment_slot(code, scope, name)) return slot;
        if (const auto *entry = module_binding(scope, name)) return global_slot(code, scope, *entry);
        return std::nullopt;
    }

    std::optional<Value> environment_slot(Code &code, const Scope &scope, std::string_view name)
    {
        if (!scope.defining_environment || scope.slots.contains(name)) return std::nullopt;
        const auto found = environment_types.find(name);
        if (found == environment_types.end()) return std::nullopt;
        return runtime(code, "md_eval_global", {size(scope.defining_environment),
                       module.bytes(name), constant(code, found->second)});
    }

    void write_environment_slot(Code &code, const Scope &scope, std::string_view name, Value slot)
    {
        if (scope.defining_environment && !scope.slots.contains(name) && environment_types.contains(name))
            effect(code, "md_write_eval_global", {size(scope.defining_environment), module.bytes(name), slot});
    }

    Value entry_value(Code &code, const Scope &scope, const Entry &entry)
    {
        if (entry.is_value())
            return runtime(code, "md_copy", {global_slot(code, scope, entry)});
        if (entry.is_command())
            return constant(code, *entry.form);
        if (entry.native_id)
            return runtime(code, "md_saved_eval_function", {size(entry.native_id)});
        reach(code, scope, entry);
        auto lambda = *entry.form;
        lambda.children.erase(lambda.children.begin() + 1);
        lambda.children.front().lexeme = "lambda";
        return runtime(code, "md_closure", {entry.function->address(), null(),
            constant(code, procedure_signature(*entry.definition, *entry.form)), closure_source(code, lambda)});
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

    // The method command registers a lambda for a generic. Lowering the lambda
    // as that generic's method lets dispatch call it directly.
    Value primitive_argument(Code &code, Scope &scope, const std::vector<Node> &parts, std::size_t index)
    {
        const auto &argument = parts[index];
        if (index == 3 && head(argument) == "lambda" && symbol(parts.front()) == "register-typed-method")
        {
            const auto &callee = parts[1];
            const auto name = symbol(callee);
            const auto *entry = name.empty() ? member(scope, callee) : resolve(scope, name);
            if (const auto method = generic_binding(scope, callee, entry))
                return closure(code, scope, argument, method);
        }
        return expression(code, scope, argument);
    }

    void push_arguments(Code &code, Scope &scope, Value args, const std::vector<Node> &parts,
                        std::string_view push = "md_push")
    {
        // Pairs whose key is a symbol bind to the named parameter; every
        // other argument, pair or not, fills the next positional slot.
        for (std::size_t i = 1; i < parts.size(); ++i)
            effect(code, push, {args, expression(code, scope, parts[i])});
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

    Value expression(Code &code, Scope &scope, const Node &node)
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
            Function::SourceScope source(code.function, native_emission ? ir_source_note(scope.document, node) : "");
            return lower_expression(code, scope, node);
        }
        catch (const Diagnostic &) { throw; }
        catch (const std::exception &error)
        {
            if (!code.document || code.document->name.empty()) throw;
            throw Diagnostic(error.what(), source_trace(*code.document, code.offset, code.function_name),
                             std::current_exception());
        }
    }

    Value lower_expression(Code &code, Scope &scope, const Node &node)
    {
        if (node.type != Node::Type::List)
        {
            auto name = symbol(node);
            if (auto slot = scope.slots.find(name); slot != scope.slots.end())
                return runtime(code, "md_copy", {slot->second});
            if (auto slot = environment_slot(code, scope, name))
                return runtime(code, "md_copy", {*slot});
            if (is_type_node(node) && node.annotation->subclass.empty())
            {
                if (auto *entry = resolve(scope, "$type-" + std::string(public_nominal_name(node.annotation->name))))
                    ensure(code, scope, *entry->space);
                return primitive_call(code, *find_primitive("$type-value"),
                                      {constant(code, *node.annotation)});
            }
            if (auto value = literal(node)) return constant(code, *value);
            if (auto *entry = resolve(scope, name)) return entry_value(code, scope, *entry);
            if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
            if (auto library = foreign(scope, node); !library.empty()) return library_value(code, scope, library);
            throw std::runtime_error("unknown name: " + node.lexeme);
        }

        const auto &p = node.children;
        auto op = head(node);
        if (op.empty() && !p.empty() && p.front().type == Node::Type::TypeLiteral &&
            p.front().annotation && p.front().annotation->subclass.empty())
            op = public_nominal_name(p.front().annotation->name);
        const auto count = p.empty() ? 0 : p.size() - 1;
        auto arity = [&](std::size_t n) { check(count == n, "wrong argument count for " + std::string(op)); };
        if (p.empty()) return constant(code, List{});
        if (op == "do") return sequence(code, scope, p, false);
        if (directive(op)) throw std::runtime_error("module directives belong at file scope");
        if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
        const Space *owner = nullptr;
        if (auto *entry = member(scope, node, &owner))
        {
            if (owner != entry->space) ensure(code, scope, *owner);
            return entry_value(code, scope, *entry);
        }
        if (op == "quote")
        {
            arity(1);
            if (compile_time)
            {
                // Syntax a command builds reports at the place the command is called.
                auto syntax = p[1];
                const auto unlocate = [](const auto &self, Node &node) -> void {
                    node.offset = no_offset;
                    for (auto &child : node.children) self(self, child);
                };
                unlocate(unlocate, syntax);
                return constant(code, syntax);
            }
            auto quoted = constant(code, p[1]);
            if (!scope.document || scope.document->name.empty()) return quoted;
            auto args = document_args(scope.document);
            args.insert(args.begin(), quoted);
            return runtime(code, "md_quote", std::move(args));
        }
        if (op == "read")
        {
            arity(1);
            check(!compile_time, "a command runs while compiling, so it cannot use read; it receives syntax already");
            check(eval_enabled, "dynamic read is disabled");
            auto text = expression(code, scope, p[1]);
            auto active = source->entry;
            if (scope.space && scope.space->source)
                active = static_cast<std::size_t>(scope.space - spaces.data());
            const auto &[data, length] = eval_source();
            return runtime(code, "md_read", {text, data, length, size(active)});
        }
        if (op == "$repl-module-exports")
        {
            arity(1);
            check(!compile_time && eval_enabled, "the REPL compiler is disabled");
            return runtime(code, "md_repl_module_exports", {expression(code, scope, p[1])});
        }
        if (op == "$repl-input")
        {
            arity(2);
            check(!compile_time && eval_enabled, "the REPL compiler is disabled");
            auto input = expression(code, scope, p[1]);
            auto environment = expression(code, scope, p[2]);
            return runtime(code, "md_repl_input", {input, environment});
        }
        if (op == "eval")
        {
            check(count == 1 || count == 2, "wrong argument count for eval");
            check(!compile_time, "a command runs while compiling, so it cannot use eval; return syntax with a ` template instead");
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
        if (op == "$local")
        {
            // A new binding in this block, even when an outer one has the name.
            arity(2);
            const auto name = symbol(p[1]);
            check(!name.empty(), "$local requires a name");
            check_bindable(name);
            auto value = runtime(code, "md_slot", {expression(code, scope, p[2])});
            scope.slots.insert_or_assign(std::string(name), value);
            scope.annotations.erase(name);
            code.locals.push_back(value);
            return constant(code, Nothing{});
        }
        if (op == "$set-field" || ((op == "$set" || op == "$rebind") && count == 2 && head(p[1]) == "."))
        {
            arity(2);
            check(head(p[1]) == ".", "$set-field requires a field path");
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
            const auto slot = binding_slot(code, scope, name);
            check(slot.has_value(), "unknown record binding: " + std::string(name));

            auto value = expression(code, scope, p[2]);
            const auto mode = op == "$rebind" ? 2 : op == "$set" ? 1 : 0;
            effect(code, "md_set_field", {*slot, constant(code, std::move(path)), value, size(mode)});
            write_environment_slot(code, scope, name, *slot);
            if (scope.environment && (!scope.slots.contains(name) || scope.environment_names.contains(name)))
                effect(code, "md_env_define", {*scope.environment, module.bytes(name), *slot});
            return constant(code, Nothing{});
        }
        if (op == "$set" || op == "$rebind")
        {
            arity(2);
            const auto name = symbol(p[1]);
            const auto slot = binding_slot(code, scope, name);
            check(slot.has_value(), "unknown assignment target: " + std::string(name));
            auto value = expression(code, scope, p[2]);
            effect(code, op == "$set" ? "md_set" : "md_rebind", {*slot, value});
            write_environment_slot(code, scope, name, *slot);
            if (scope.environment && (!scope.slots.contains(name) || scope.environment_names.contains(name)))
                effect(code, "md_env_define", {*scope.environment, module.bytes(name), *slot});
            return constant(code, Nothing{});
        }
        if (op == "$bind")
        {
            arity(2);
            auto name = symbol(p[1]);
            check(!name.empty(), "assignment requires a name");
            check_bindable(name);
            check(scope.definitions.emplace(name).second, "duplicate definition: " + std::string(name));
            auto value = expression(code, scope, p[2]);
            scope.annotations.erase(name);
            if (p[1].annotation) scope.annotations.emplace(std::string(name), *p[1].annotation);
            if (const auto *entry = scope.top_level ? module_binding(scope, name) : nullptr)
                effect(code, "md_global_set", {literal_bytes(entry->space->storage_key + "." + entry->name), value});
            else
            {
                value = runtime(code, "md_slot", {value});
                scope.slots.insert_or_assign(std::string(name), value);
                code.locals.push_back(value);
                if (scope.environment && scope.top_level)
                {
                    effect(code, "md_env_define", {*scope.environment, module.bytes(name), value});
                    effect(code, "md_track_eval_binding", {module.bytes(name), value});
                    scope.environment_names.emplace(name);
                }
                else if (!scope.top_level)
                    scope.environment_names.erase(std::string(name));
            }
            return constant(code, Nothing{});
        }
        if (op == "return")
        {
            arity(1);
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
        if (op == "$if")
        {
            // ($if condition then) has no else: its value is then's or nothing.
            check(count == 2 || count == 3, "wrong argument count for $if");
            return branch(code, scope, p[1], p[2], count == 3 ? &p[3] : nullptr);
        }
        if (op == "$while")
        {
            arity(2);
            auto &test = code.function.add_block();
            auto &body = code.function.add_block();
            auto &end = code.function.add_block();
            code.block->jump(test);
            code.block = &test;
            auto condition = scoped(code, scope, p[1]);
            const bool condition_returned = code.returned;
            auto truthy = boolean(code, condition);
            code.block->branch(truthy, body, end);
            code.block = &body;
            effect(code, "md_drop", {scoped(code, scope, p[2])});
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
        if (op == "lambda") return closure(code, scope, node);
        const bool read_ref = op == "read-ref" || op == "@";
        const bool write_ref = op == "write-ref";
        const bool borrow = op == "ref" || op == "&";
        if (op == "move" || borrow || read_ref || write_ref)
        {
            arity(write_ref ? 2 : 1);
            if (op == "move" || borrow)
            {
                // Only this module's code may empty or alias its bindings.
                const auto slot = binding_slot(code, scope, symbol(p[1]));
                check(slot.has_value(), std::string(op) + " requires a binding of this module");
                return runtime(code, op == "move" ? "md_move" : "md_borrow", {*slot});
            }
            // Reading or writing through a reference leaves the binding as it
            // is, so any module value works; the slot keeps its annotation.
            auto slot = scope.slots.find(symbol(p[1]));
            std::optional<Value> borrowed;
            if (slot != scope.slots.end()) borrowed = slot->second;
            else if (auto *entry = resolve(scope, symbol(p[1])); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
            else if (auto *entry = member(scope, p[1]); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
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
        if (op == "fun" || is_command_declaration(op))
            throw std::runtime_error("definitions belong at program scope");
        const Entry *target = nullptr;
        if (const auto primitive = op.empty() ? core_primitive(scope, p.front()) : std::string_view{};
            !primitive.empty())
            op = primitive;
        else
            target = op.empty() ? member(scope, p.front(), &owner) : resolve(scope, op);
        // Expansion replaced every command call before lowering began.
        check(!target || !target->is_command(), "command " + std::string(op) + " was not expanded");

        if (target && target->function)
        {
            auto args = direct_arguments(code, scope, p, target->definition->parameters.size());
            if (owner && owner != target->space && !compile_time) ensure(code, scope, *owner);
            reach(code, scope, *target);
            trace_site(code);
            return *emit_call(code, *target->function, {args, null()});
        }

        if (op == "=")
        {
            // = only builds pairs: (key = value). A symbol key is the name itself.
            check(!node.lexeme.empty(), "= builds a pair (key = value); compare with ==");
            arity(2);
            const auto key = symbol(p[1]).empty() ? expression(code, scope, p[1])
                                                 : constant(code, Symbol{p[1].lexeme});
            return primitive_call(code, *find_primitive("pair"), {key, expression(code, scope, p[2])});
        }
        if (const auto *primitive = find_primitive(op))
        {
            if (primitive->arity < 0)
            {
                // Only list is variadic: its arguments are the list's items.
                auto args = runtime(code, "md_args");
                push_arguments(code, scope, args, p, "md_push_item");
                return args;
            }
            arity(static_cast<std::size_t>(primitive->arity));
            if (op == "class-of")
            {
                check(!compile_time, "class-of requires a checked expression");
                const auto inferred = inferred_types.find(&p[1]);
                const auto type = inferred == inferred_types.end() ? Type{"Never", {}} : inferred->second;
                if (type.subclass.empty())
                    if (const auto *entry = resolve(scope, "$class-" + std::string(public_nominal_name(type.name))))
                        return entry_value(code, scope, *entry);
                return primitive_call(code, *primitive, {constant(code, type)});
            }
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
                            size(p[2].lexeme.size())});
                auto receiver = expression(code, scope, p[1]);
                return runtime(code, "md_member", {receiver, literal_bytes(p[2].lexeme),
                                                   size(p[2].lexeme.size())});
            }
            std::vector<Value> operands;
            for (std::size_t i = 1; i < p.size(); ++i)
                operands.push_back(primitive_argument(code, scope, p, i));
            return primitive_call(code, *primitive, operands);
        }
        auto args = runtime(code, "md_args");
        auto callable = null();
        if (target && op.empty())
        {
            // A module member, such as maindo.Core.+: load it directly rather
            // than building the module's record to look it up.
            if (owner && owner != target->space) ensure(code, scope, *owner);
            callable = entry_value(code, scope, *target);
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
    std::array<Function *, static_cast<unsigned>(IntegerOperator::Count)> integer_methods{};
    std::size_t next_integer_function = 0;
    std::set<const Space *> linking, linked;
    std::vector<Space> spaces;
    std::set<const Space *> used;
    std::vector<const Space *> pending;
    bool compile_time;
    std::map<const Entry *, Object> command_closures;
    std::set<const Entry *> compiling_commands;
    std::deque<Node> expanded_definitions;
    std::vector<const Entry *> pending_functions;
    std::set<const Entry *> queued_functions;
    std::size_t next_lambda = 0;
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
                       const Bindings *environment, SourceDeclarations *declarations, const NativeEmission *emission)
{
    return Lowering(enable_eval).compile(library, bindings, overlay, overlay_source, environment, declarations,
                                         emission);
}

List inspect_repl_module(const std::filesystem::path &root, std::string_view name)
{
    const auto library = load_repl_library(root, {"<module browser>", "use " + repl_module_argument(name) +
                                           " as browser-module\n"}, library_home());
    List exports;
    Lowering(false).compile(library, {}, nullptr, nullptr, nullptr, nullptr, nullptr, &exports);
    return exports;
}

std::string compile_source(std::string_view source, std::string_view filename, bool enable_eval)
{
    // Source without a file is still a program's entry module, so its
    // top-level definitions are module values like a file's.
    return compile_ir(SourceLibrary{{SourceModule{"@stdin", "Main", Read(source, filename),
                                                    {std::string(filename), std::string(source)}}}, 0},
                      enable_eval, {});
}

std::string compile_file(const std::filesystem::path &file, bool enable_eval)
{
    return compile_ir(load_library(file, library_home()), enable_eval, {});
}
}
