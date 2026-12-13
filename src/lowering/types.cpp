#include "lowering.hpp"

namespace owl::lowering_detail
{
void Lowering::version_nominal_types(Node *overlay)
{
    using Declarations = std::map<std::string, const Node *, std::less<>>;
    std::map<const Space *, Declarations> declarations;
    // REPL modules version their types, and so does a program that can
    // evaluate code, so that its REPL can reload the same declarations.
    const auto versioned = [&](const Space &space) {
        return space.native || (!native_emission && live_mode() && space.source && !space.key.empty() &&
                                !builtin_library(space.source->library));
    };
    // Version constructor classes so saved functions can keep using the
    // field requirements they were checked against before a reload.
    const auto collect = [](Declarations &local, const Node &program, const Node *more = nullptr) {
        std::set<std::string_view> constructors;
        for (const auto *forms : {&program, more})
            if (forms)
                for (const auto &form : forms->children)
                    if (head(form) == "fun" && form.children.size() > 1) constructors.insert(symbol(form.children[1]));
        for (const auto *forms : {&program, more})
            if (forms)
                for (const auto &form : forms->children)
                {
                    if (head(form) != "$bind" || form.children.size() != 3) continue;
                    const auto name = symbol(form.children[1]);
                    if (name.starts_with("$type-")) local.emplace(name.substr(6), &form);
                    if (name.starts_with("$class-") && constructors.contains(name.substr(7)))
                        local.emplace(name.substr(7), &form);
                }
    };
    for (const auto &space : spaces)
        if (versioned(space))
            // An in-module overlay declares types of the module it replaces.
            collect(declarations[&space], space.program,
                    overlay && in_module_overlay() && &space == &spaces.at(source->entry) ? overlay : nullptr);
    // A symbol type's name is also its value, so it keeps that name. It is
    // declared as Symbol or as another symbol type.
    std::set<std::string, std::less<>> symbolic{"Symbol"};
    for (bool changed = true; changed;)
    {
        changed = false;
        for (auto &[space, local] : declarations)
            for (auto it = local.begin(); it != local.end();)
            {
                const auto &value = it->second->children[2];
                const auto *definition = value.children.size() == 3 ? &value.children.back() : nullptr;
                if (symbol(it->second->children[1]).starts_with("$type-") && definition &&
                    definition->annotation && definition->annotation->subclass.empty() &&
                    symbolic.contains(public_nominal_name(definition->annotation->name)))
                {
                    symbolic.insert(it->first);
                    it = local.erase(it);
                    changed = true;
                }
                else ++it;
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
            // Class identity depends on the declaration and the declarations it
            // references. Reloading unchanged declarations preserves that identity.
            names.emplace(std::pair{space, name}, name + "#owl-" + stable_hash(shape));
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
        if (versioned(space)) rewrite(rewrite, space, space.program);
    if (overlay) rewrite(rewrite, spaces.at(source->entry), *overlay);
}

void Lowering::inspect_exports(const Space &active, List &exports)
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

void Lowering::record_environment_types(const Bindings *environment)
{
    if (environment)
        for (const auto &[name, slot] : *environment)
            environment_types.emplace(name, restoring == Restoring::Module ? Type{"Object", {}}
                                                                           : binding_type(slot, native_emission != nullptr));
}

void Lowering::check_program(const Space &active, const Node *overlay, const Bindings &bindings,
                             const SourceText *overlay_source, const Bindings *environment,
                             std::span<const Node *const> definitions, std::vector<std::string> *types)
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
    record_environment_types(environment);
    for (const auto &[name, slot] : bindings)
        entry.bindings.push_back({name, binding_type(slot, native_emission != nullptr),
            !environment || std::ranges::find(*environment, std::pair{name, slot}) == environment->end()});
    // An in-module overlay declares module values like the module's own source.
    entry.eval = overlay != nullptr && !in_module_overlay();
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
        module.first = in_module_overlay() && module.program == &active.program;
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
            // An in-module overlay's functions are the module's own.
            module.environment_procedure = [this, &active](const Node &form) {
                const auto *entry = own(active, symbol(form.children[1]));
                return !in_module_overlay() && entry && entry->form == &form && entry->definition && !entry->is_command() &&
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
    }, [&](const Node &expression, const Node &method) {
        method_candidates.emplace(&expression, &method);
    });
    if (environment && overlay)
        for (const auto &form : overlay->children)
            if (head(form) == "$bind" && form.children.size() == 3)
                if (const auto type = inferred_types.find(&form.children[2]); type != inferred_types.end())
                    environment_types.insert_or_assign(std::string(symbol(form.children[1])),
                        form.children[1].annotation ? *form.children[1].annotation : type->second);
}
}
