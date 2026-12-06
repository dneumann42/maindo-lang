#include "internal.hpp"

#include "../reader.hpp"
#include "../profile.hpp"
#include "../runtime.hpp"
#include "../runtime/state.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>

namespace maindo::jit_detail
{
Object run_repl_input(EvalCache::ReplSession &session, const String &input, Bindings &bindings,
                      const Bindings *environment, Environment &scope,
                      std::shared_ptr<const std::string> &inspection, std::string_view filename)
{
    profile::Stage stage("repl: input");
    const auto saved = scope.declaration_snapshot();
    EvalCache::ReplSession::Input cache_key{input.text, {}, saved, session.revision};
    cache_key.bindings.reserve(bindings.size());
    for (const auto &[name, slot] : bindings)
        cache_key.bindings.emplace_back(name, binding_type(slot, true));
    const auto known = std::ranges::find(session.inputs, cache_key,
        &std::pair<EvalCache::ReplSession::Input, EvalCache::Image>::first);
    if (filename == "<repl>" && known != session.inputs.end())
    {
        session.inputs.splice(session.inputs.begin(), session.inputs, known);
        inspection = known->second.ir;
        profile::Stage cached("repl: cached input");
        return run_eval(known->second, bindings);
    }

    auto candidate_sources = session.sources;
    auto candidate_emission = session.emission;
    auto candidate_directives = session.directives;
    std::vector<std::string> postfix;
    for (const auto &[name, declaration] : *saved)
        if (!declaration.form.children.empty() && declaration.form.children.front().lexeme == "postfix-command")
            postfix.push_back(name);
    const SourceText command{std::string(filename), input.text};
    auto parsed = read_module(command, postfix);
    const auto &parts = parsed.children;
    const bool single = parts.size() == 2 && parts[1].type == Node::Type::List &&
        !parts[1].children.empty();
    const auto head = single ? parts[1].children.front().lexeme : std::string{};
    const auto module_name = [](const Node &node) -> std::string {
        if (node.type == Node::Type::Symbol || node.type == Node::Type::String) return node.lexeme;
        if (node.type == Node::Type::TypeLiteral && node.annotation && node.annotation->subclass.empty())
            return node.annotation->name;
        return {};
    };
    const bool bare_reset = parts.size() == 2 && parts[1].type == Node::Type::Symbol &&
        parts[1].lexeme == "reset-session";
    if ((head == "reset-session" || bare_reset) && filename == "<repl>")
    {
        if (!bare_reset && parts[1].children.size() != 1)
            throw std::runtime_error("usage: reset-session");
        scope.reset_repl();
        session.directives.clear();
        session.inputs.clear();
        ++session.revision;
        return Nothing{};
    }
    if (head == "load-session" && filename == "<repl>")
    {
        const auto &call = parts[1].children;
        if (call.size() != 2 || call[1].type != Node::Type::String || call[1].lexeme.empty() ||
            call[1].lexeme.find('\0') != std::string::npos)
            throw std::runtime_error("usage: load-session \"path\"");
        const auto path = (session.root / call[1].lexeme).lexically_normal();
        if (!std::filesystem::is_regular_file(path))
            throw std::runtime_error("cannot open session source: " + path.string());
        std::ifstream file(path, std::ios::binary);
        if (!file) throw std::runtime_error("cannot open session source: " + path.string());
        std::string text{std::istreambuf_iterator<char>(file), {}};
        if (file.bad()) throw std::runtime_error("cannot read session source: " + path.string());
        return run_repl_input(session, String{std::move(text)}, bindings, environment, scope, inspection,
                              path.string());
    }
    const bool reload = head == "reload";
    profile::Stage operation(reload ? "repl: reload" : "repl: compile and run");
    std::optional<NativeEmission::ModuleKey> target;
    // Modules that use a reloaded module are read again and rerun too.
    std::vector<std::string> dependents;
    std::string source = input.text;
    // A first line in-module Name evaluates the rest as part of that project
    // module: its definitions replace the module's in the running program.
    std::string in_module;
    if (parts.size() >= 2 && parts[1].type == Node::Type::List && !parts[1].children.empty() &&
        parts[1].children.front().lexeme == "in-module")
    {
        if (parts[1].children.size() != 2 || module_name(parts[1].children[1]).empty())
            throw std::runtime_error("usage: in-module Module, followed by its definitions");
        in_module = capital_name(module_name(parts[1].children[1]));
        const auto loaded = [&] {
            return std::ranges::any_of(session.sources, [&](const auto &item) {
                return item.second.name == in_module && item.first.parent_path() == session.root;
            });
        };
        if (!loaded())
        {
            Bindings none;
            std::shared_ptr<const std::string> ignored;
            run_repl_input(session, String{"use " + repl_module_argument(in_module)}, none, nullptr, scope, ignored);
            if (!loaded()) throw std::runtime_error("no project module " + in_module);
            candidate_sources = session.sources;
            candidate_emission = session.emission;
            candidate_directives = session.directives;
        }
        // Blank in-module Name, and a comma after it, so that a single line
        // can hold definitions too and positions in the rest stay the same.
        const auto start = parts[1].offset;
        auto end = std::min<std::size_t>(source.find_first_of(" \t\r\n,", parts[1].children[1].offset), source.size());
        const auto next = source.find_first_not_of(" \t", end);
        if (next != std::string::npos && source[next] == ',') end = next + 1;
        std::fill(source.begin() + start, source.begin() + end, ' ');
    }
    if (reload)
    {
        const auto &call = parts[1].children;
        if (call.size() != 2 || module_name(call[1]).empty())
            throw std::runtime_error("usage: reload Module");
        auto name = capital_name(module_name(call[1]));
        const auto directives = read_eval_syntax({"<repl>", candidate_directives});
        for (const auto &form : directives.children)
            if (form.children.size() == 4 && form.children[0].lexeme == "use" &&
                form.children[2].lexeme == "as" && form.children[3].lexeme == module_name(call[1]) &&
                !module_name(form.children[1]).empty())
                name = capital_name(module_name(form.children[1]));
        const auto find = [&] {
            return std::ranges::find_if(candidate_sources, [&](const auto &item) {
                return item.second.name == name && item.first.parent_path() == session.root;
            });
        };
        auto found = find();
        if (found == candidate_sources.end())
        {
            if (std::ranges::find(builtin_modules(), name, &SourceModule::name) != builtin_modules().end())
                throw std::runtime_error("built-in module " + name + " has no reloadable source");
            // A program's module can be reloaded before the session uses it.
            Bindings none;
            std::shared_ptr<const std::string> ignored;
            run_repl_input(session, String{"use " + repl_module_argument(name)}, none, nullptr, scope, ignored);
            candidate_sources = session.sources;
            candidate_emission = session.emission;
            candidate_directives = session.directives;
            found = find();
            if (found == candidate_sources.end()) throw std::runtime_error("no project module " + name);
        }
        target = {found->second.library, found->second.name};
        candidate_emission.modules.erase(*target);
        candidate_sources.erase(found);
        source = "use " + repl_module_argument(name);
    }

    const auto generation = session.next_generation++;
    candidate_emission.nominal_identities = &session.nominal_identities;
    candidate_emission.context = generation;
    candidate_emission.entry_symbol = "maindo.repl." + std::to_string(generation);
    // The module is named among the directives so that the library loads it.
    const auto prefix = in_module.empty() ? candidate_directives
                                          : candidate_directives + "use " + repl_module_argument(in_module) + "\n";
    candidate_emission.saved_directive_bytes = reload ? 0 : prefix.size();
    const SourceText document{std::string(filename), reload ? source : prefix + source,
                              candidate_emission.saved_directive_bytes};
    auto library = load_repl_library(session.root, document, library_home(), &candidate_sources, postfix);
    if (target)
    {
        bool reread = false;
        for (const auto &module : library.modules)
        {
            const NativeEmission::ModuleKey key{module.library, module.name};
            if (key == *target || !candidate_sources.contains(module.source.name)) continue;
            const auto reachable = reachable_modules(library, named_modules(module.program, module.library));
            if (std::ranges::any_of(reachable, [&](std::size_t index) {
                const auto &dependency = library.modules[index];
                return NativeEmission::ModuleKey{dependency.library, dependency.name} == *target;
            }))
            {
                candidate_sources.erase(module.source.name);
                candidate_emission.modules.erase(key);
                dependents.push_back(key.first + ":" + key.second);
                reread = true;
            }
        }
        if (reread) library = load_repl_library(session.root, document, library_home(), &candidate_sources, postfix);
    }
    auto &entry = library.modules.at(library.entry);
    auto overlay = std::move(entry.program);
    // Include brings a module's exports into the REPL's unqualified scope.
    // The session has no exports of its own, so that is an import for linking.
    for (auto &form : overlay.children)
        if (form.children.size() == 2 && form.children.front().lexeme == "include")
            form.children.front().lexeme = "import";
    entry.program = read_eval_syntax({"<repl>", "nothing"});
    if (in_module.empty())
        for (const auto &[name, declaration] : *saved)
        {
            entry.program.children.push_back(declaration.form);
            entry.definition_sources.insert_or_assign(name, declaration.document);
            entry.native_declarations.insert_or_assign(name, declaration.native_id);
        }
    else
        // Module code sees the module's names, not the REPL session's.
        std::erase_if(overlay.children, [](const Node &form) {
            const auto kind = form.children.empty() ? std::string_view{} : std::string_view(form.children.front().lexeme);
            return kind == "use" || kind == "import" || kind == "require" || kind == "include";
        });
    auto dependencies = std::make_shared<NativeEmission::Generations>();
    std::set<EvalCache::ReplSession::Version> included;
    for (const auto &module : library.modules)
    {
        if (module.name.empty()) continue;
        const NativeEmission::ModuleKey key{module.library, module.name};
        auto [spec, added] = candidate_emission.modules.try_emplace(
            key, NativeEmission::Module{generation, false, dependencies});
        dependencies->emplace(key, spec->second.generation);
        included.emplace(key, spec->second.generation);
        candidate_sources.insert_or_assign(module.source.name, module);
    }
    const auto current_count = library.modules.size();
    for (std::size_t i = 1; i < current_count; ++i)
    {
        auto &module = library.modules[i];
        NativeEmission::ModuleKey key{module.library, module.name};
        const auto &spec = candidate_emission.modules.at(key);
        if (spec.already_linked) module.program = session.expanded.at({key, spec.generation});
    }
    std::set<std::uint64_t> visited_scopes;
    const auto include_contexts = [&](const auto &visit, const SourceDeclarations &declarations) -> void {
        for (const auto &[name, declaration] : declarations)
        {
            if (!declaration.native_id || !visited_scopes.insert(declaration.native_id).second) continue;
            const auto scope = saved_eval_type_scope(declaration.native_id);
            if (!scope) continue;
            if (scope->native_context && !candidate_emission.saved_contexts.contains(scope->native_context))
            {
                const auto &[context, spec] = session.contexts.at(scope->native_context);
                const auto index = library.modules.size();
                candidate_emission.saved_contexts.emplace(scope->native_context, index);
                candidate_emission.historical.emplace(index, spec);
                library.modules.push_back(context);
            }
            visit(visit, scope->functions);
        }
    };
    include_contexts(include_contexts, *saved);
    for (std::size_t i = 1; i < library.modules.size(); ++i)
    {
        const auto &module = library.modules[i];
        const auto &spec = i < current_count
            ? candidate_emission.modules.at({module.library, module.name})
            : candidate_emission.historical.at(i);
        if (!spec.already_linked || !spec.dependencies) continue;
        const auto references = named_modules(module.program, module.library);
        for (const auto &[name, version] : *spec.dependencies)
        {
            if ((!module.name.empty() && !std::ranges::any_of(references, [&](const auto &reference) {
                return reference.first == name.first &&
                    (reference.second.empty() || reference.second == name.second);
            })) || !included.emplace(name, version).second)
                continue;
            const auto &[old_source, old_spec] = session.archive.at({name, version});
            candidate_emission.historical.emplace(library.modules.size(), old_spec);
            library.modules.push_back(old_source);
            library.modules.back().program = session.expanded.at({name, version});
        }
    }

    std::vector<std::string> owners;
    for (const auto &[key, spec] : candidate_emission.modules)
        if (!spec.already_linked) owners.push_back(key.first + ":" + key.second);
    const auto is_directive = [](const Node &form) {
        if (form.type != Node::Type::List || form.children.empty()) return false;
        const auto &name = form.children.front().lexeme;
        return name == "require" || name == "use" || name == "import" || name == "include";
    };
    std::string new_directives;
    if (filename != "<repl>" && in_module.empty())
    {
        for (std::size_t i = 1; i < parts.size(); ++i)
            if (is_directive(parts[i]))
            {
                const auto end = i + 1 < parts.size() ? parts[i + 1].offset : input.text.size();
                new_directives += input.text.substr(parts[i].offset, end - parts[i].offset) + "\n";
            }
    }
    else if (parts.size() > 1 && std::all_of(parts.begin() + 1, parts.end(), is_directive))
        new_directives = input.text + "\n";
    const bool directive = !new_directives.empty();
    SourceDeclarations additions;
    std::map<NativeEmission::ModuleKey, Node> expanded;
    std::map<NativeEmission::ModuleKey, std::string> emitted_builtins;
    candidate_emission.emitted_builtins = &emitted_builtins;
    candidate_emission.expanded_modules = &expanded;
    // In a module, the input sees neither the environment nor REPL definitions.
    Bindings no_bindings;
    auto &input_bindings = in_module.empty() ? bindings : no_bindings;
    std::optional<NativeEmission::ModuleKey> module_key;
    Node module_update;
    if (!in_module.empty())
    {
        for (std::size_t i = 1; i < current_count; ++i)
            if (library.modules[i].name == in_module &&
                std::filesystem::path(library.modules[i].source.name).parent_path() == session.root)
            {
                library.entry = i;
                module_key = NativeEmission::ModuleKey{library.modules[i].library, in_module};
            }
        if (!module_key) throw std::runtime_error("no project module " + in_module);
        candidate_emission.in_module = true;
        candidate_emission.module_update = &module_update;
    }
    inspection = [&] {
        return std::make_shared<const std::string>(compile_ir(
            library, true, input_bindings, &overlay, &document, module_key ? nullptr : environment,
            module_key ? nullptr : &additions, &candidate_emission));
    }();
    candidate_emission.in_module = false;
    candidate_emission.module_update = nullptr;
    const auto native = session.jit.compile(*inspection, candidate_emission.entry_symbol);
    EvalCache::Image image{native.storage, reinterpret_cast<void *(*)(void *)>(native.entry), {}, inspection};
    decltype(session.archive) new_versions;
    decltype(session.expanded) new_expansions;
    for (std::size_t i = 1; i < current_count; ++i)
    {
        const auto &module = library.modules[i];
        NativeEmission::ModuleKey key{module.library, module.name};
        auto &spec = candidate_emission.modules.at(key);
        if (spec.already_linked) continue;
        spec.already_linked = true;
        new_versions.emplace(EvalCache::ReplSession::Version{key, spec.generation},
                                std::pair{module, spec});
        new_expansions.emplace(EvalCache::ReplSession::Version{key, spec.generation},
                                 std::move(expanded.at(key)));
    }
    decltype(session.contexts) new_contexts;
    if (!additions.empty())
    {
        auto context = library.modules.at(library.entry);
        context.program = overlay;
        std::erase_if(context.program.children, [](const Node &form) {
            const auto command = form.children.empty() ? form.lexeme : form.children.front().lexeme;
            return command != "do" && command != "require" && command != "use" && command != "import";
        });
        context.definition_sources.clear();
        context.native_declarations.clear();
        new_contexts.emplace(generation,
            std::pair{std::move(context), NativeEmission::Module{generation, true, dependencies}});
    }
    candidate_emission.saved_contexts.clear();
    candidate_emission.historical.clear();
    candidate_emission.expanded_modules = nullptr;
    candidate_emission.emitted_builtins = nullptr;
    candidate_emission.linked_builtins.merge(emitted_builtins);
    if (directive) candidate_directives += new_directives;

    const bool cacheable = filename == "<repl>" && owners.empty() && !reload && !directive && additions.empty() && !module_key;
    const std::string owner = module_key ? module_key->first + ":" + module_key->second : std::string{};
    const auto execute_image = [&] {
        // Methods defined in a module belong to it, so its reload replaces them.
        struct Registration
        {
            std::string_view previous;
            ~Registration() { runtime_detail::modules->registration_owner = previous; }
        } registration{runtime_detail::modules->registration_owner};
        if (module_key) runtime_detail::modules->registration_owner = owner;
        auto result = run_eval(image, input_bindings);
        scope.publish_declarations(std::move(additions));
        return result;
    };
    std::vector<std::string> reinitialize;
    if (target) reinitialize.push_back(target->first + ":" + target->second);
    auto result = owners.empty() && !module_key ? execute_image()
                                                : run_reload_transaction(execute_image, reinitialize, dependents);
    if (module_key)
    {
        session.expanded.insert_or_assign({*module_key, candidate_emission.modules.at(*module_key).generation},
                                          std::move(module_update));
        ++session.revision;
        session.inputs.clear();
    }
    session.archive.merge(new_versions);
    session.expanded.merge(new_expansions);
    session.contexts.merge(new_contexts);
    if (!owners.empty() || directive)
    {
        ++session.revision;
        session.inputs.clear();
    }
    if (cacheable)
    {
        session.inputs.emplace_front(std::move(cache_key), std::move(image));
        if (session.inputs.size() > 16) session.inputs.pop_back();
    }
    session.sources = std::move(candidate_sources);
    session.emission = std::move(candidate_emission);
    session.directives = std::move(candidate_directives);
    return result;
}
}
