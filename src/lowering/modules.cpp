#include "lowering.hpp"

namespace maindo::lowering_detail
{
bool Lowering::directive(std::string_view name)
{
    return name == "include" || name == "export" || name == "use" || name == "import" || name == "require";
}

void Lowering::register_definitions(Space &space, const Node &program, bool overlay)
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
            // An in-module overlay defines the module's own values.
            const bool value = kind == ":=" &&
                ((!space.key.empty() && (!overlay || in_module_overlay())) || class_binding || type_binding);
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
            entry.overlay = overlay;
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
                        // A replacement in an already linked module needs a
                        // symbol of its own. Callers reach it through its cell.
                        const bool replacement = overlay && in_module_overlay();
                        auto linkage = space.key.empty()
                            ? (native_emission ? native_emission->entry_symbol + "." + name : name)
                            : replacement ? native_emission->entry_symbol + "." + space.key + "." + name
                            : space.linkage_key + "." + name;
                        entry.function = &module.declare("maindo.fun." + linkage, ptr(), {ptr(), ptr()});
                        if (replacement) entry.function->make_local();
                    }
                }
            }
            space.entries.insert_or_assign(name, std::move(entry));
        });
    }
}

void Lowering::compile_procedures(const Space &space)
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

const Entry *Lowering::own(const Space &space, std::string_view name) const
{
    auto it = space.entries.find(name);
    return it == space.entries.end() ? nullptr : &it->second;
}

const Entry *Lowering::resolve(const Scope &scope, std::string_view name) const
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

const Entry *Lowering::find_entry(const Scope &scope, std::string_view name) const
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

Space *Lowering::find_module(std::string_view library, std::string_view name, const Space *caller)
{
    return const_cast<Space *>(std::as_const(*this).find_module(library, name, caller));
}

const Space *Lowering::find_module(std::string_view library, std::string_view name, const Space *caller) const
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

std::string Lowering::unknown_module(std::string_view library, std::string_view shown) const
{
    std::set<std::string> names;
    for (const auto &space : spaces)
        if (space.source->library == library && !space.source->name.empty()) names.insert(space.source->name);
    if (source)
        if (const auto found = source->available.find(library); found != source->available.end())
            names.insert(found->second.begin(), found->second.end());
    std::string message = "unknown module " + std::string(shown);
    if (names.empty()) return message + "; the library has no modules";
    message += "; available modules:";
    for (const auto &name : names) message += " " + name;
    return message;
}

bool Lowering::bound(const Scope &scope, std::string_view name) const
{
    return scope.slots.contains(name) ||
        (scope.space && (own(*scope.space, name) || scope.space->imports.contains(name)));
}

std::string_view Lowering::foreign(const Scope &scope, const Node &node) const
{
    if (!scope.space || bound(scope, symbol(node))) return {};
    auto it = scope.space->foreign.find(symbol(node));
    return it == scope.space->foreign.end() ? std::string_view{} : it->second;
}

const Space *Lowering::module_ref(const Scope &scope, const Node &node) const
{
    if (!scope.space) return nullptr;
    if (head(node) == "." && node.children.size() == 3)
    {
        auto library = foreign(scope, node.children[1]);
        if (!library.empty())
        {
            auto *result = find_module(library, term_name(node.children[2]), scope.space);
            if (!result)
                check(false, unknown_module(library, std::string(library) + "." +
                                                         std::string(term_name(node.children[2]))));
            return result;
        }
        return nullptr;
    }
    auto name = term_name(node);
    if (name.empty() || bound(scope, name)) return nullptr;
    if (auto it = scope.space->aliases.find(name); it != scope.space->aliases.end()) return it->second;
    return find_module(scope.space->source ? scope.space->source->library : "", name, scope.space);
}

const Entry *Lowering::member(const Scope &scope, const Node &node, const Space **owner,
                              bool preliminary) const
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

std::string_view Lowering::core_primitive(const Scope &scope, const Node &callee) const
{
    if (head(callee) != "." || callee.children.size() != 3) return {};
    const auto name = symbol(callee.children[2]);
    if (name.empty() || !find_primitive(name)) return {};
    const auto *space = module_ref(scope, callee.children[1]);
    if (!space || space != find_module("maindo", "Core") || space->entries.contains(name)) return {};
    return name;
}

std::vector<std::string> Lowering::declared_names(const std::map<std::string, const Entry *, std::less<>> &names,
                                                  std::string_view name)
{
    std::vector<std::string> found;
    for (auto candidate : {std::string(name), "$class-" + std::string(name), "$type-" + std::string(name)})
        if (names.contains(candidate)) found.push_back(std::move(candidate));
    return found;
}

void Lowering::link_exports(Space &space, bool preliminary)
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
            if (!target) check(false, unknown_module(space.source->library, syntax_text(parts[1])));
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

void Lowering::link_directives(Space &space, const Node &program, bool preliminary)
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
            if (!target)
            {
                const auto qualified = head(p[1]) == "." && p[1].children.size() == 3
                    ? space.foreign.find(symbol(p[1].children[1])) : space.foreign.end();
                check(false, unknown_module(qualified != space.foreign.end() ? qualified->second
                                                                             : space.source->library,
                                            syntax_text(p[1])));
            }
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

void Lowering::check_bindable(std::string_view name)
{
    check(name != "nothing" && name != "true" && name != "false",
          "cannot bind " + std::string(name) + ": it names a literal");
}

void Lowering::prepare_modules(const SourceLibrary &library)
{
    const auto &builtins = builtin_modules();
    spaces.reserve(library.modules.size() + builtins.size());
    for (const auto &definition : library.modules)
        spaces.emplace_back().source = &definition;
    for (const auto &definition : builtins)
        if (!find_module(definition.library, definition.name))
            spaces.emplace_back().source = &definition;
    for (auto &space : spaces)
    {
        if (native_emission)
        {
            const auto index = static_cast<std::size_t>(&space - spaces.data());
            if (auto historical = native_emission->historical.find(index);
                historical != native_emission->historical.end())
                space.native = &historical->second;
            else if (auto spec = native_emission->modules.find({space.source->library, space.source->name});
                     spec != native_emission->modules.end())
                space.native = &spec->second;
        }
        space.program = space.source->program;
        if (!space.source->name.empty())
        {
            space.key = space.source->library + ":" + space.source->name;
            space.storage_key = space.key;
            space.linkage_key = space.key;
            if (native_emission)
            {
                space.linkage_key += "#" + native_emission->entry_symbol;
                if (space.native)
                {
                    // Every generation of a module shares the program's
                    // values, so a reload updates the running program.
                    space.linkage_key = space.key + "#" + std::to_string(space.native->generation);
                    space.already_linked = space.native->already_linked;
                }
                else if (auto builtin = native_emission->linked_builtins.find({space.source->library, space.source->name});
                         builtin != native_emission->linked_builtins.end())
                {
                    space.linkage_key = builtin->second;
                    space.already_linked = true;
                }
            }
            space.initialize = &module.declare("maindo.init." + space.linkage_key, ptr());
        }
    }
    base = find_module("maindo", "Base");
}

void Lowering::link_modules(Space &active, LinkPhase phase)
{
    const bool preliminary = phase == LinkPhase::BeforeExpansion;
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
}
}
