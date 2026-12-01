#include "eval_internal.hpp"

#include "envs.hpp"
#include "native_jit.hpp"
#include "build_cache.hpp"
#include "reader.hpp"
#include "runtime.hpp"
#include "primitives.hpp"
#include "runtime/state.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <list>
#include <map>
#include <sstream>
#include <set>
#include <unordered_set>

namespace maindo
{
class EvalCache
{
public:
    struct Image
    {
        std::shared_ptr<void> library;
        void *(*entry)(void *);
        SourceDeclarations declarations{};
        std::shared_ptr<const std::string> ir{};
    };

    // Generated library addresses stay valid for this execution. Cache only
    // code and binding layouts, never values, slots, or environments.
    struct Key
    {
        const char *library;
        std::size_t length;
        std::size_t active;
        std::string source;
        bool syntax;
        std::vector<std::string> bindings;
        std::optional<std::vector<std::string>> environment;
        std::shared_ptr<const SourceDeclarations> declarations{};
        bool operator==(const Key &) const = default;
    };

    struct ReplSession
    {
        std::filesystem::path root = std::filesystem::current_path();
        NativeJit jit;
        ModuleSnapshots sources;
        NativeEmission emission;
        using Version = std::pair<NativeEmission::ModuleKey, std::uint64_t>;
        std::map<Version, std::pair<SourceModule, NativeEmission::Module>> archive;
        std::map<Version, Node> expanded;
        std::map<std::uint64_t, std::pair<SourceModule, NativeEmission::Module>> contexts;
        std::map<std::string, std::uint64_t, std::less<>> nominal_identities;
        std::string directives;
        std::uint64_t next_generation = 1;
        std::uint64_t revision = 0;
        struct Input
        {
            std::string source;
            std::vector<std::pair<std::string, Type>> bindings;
            std::shared_ptr<const SourceDeclarations> declarations;
            std::uint64_t revision;

            bool operator==(const Input &) const = default;
        };
        std::list<std::pair<Input, Image>> inputs;
    };
    std::unique_ptr<ReplSession> repl;

    Image get(Key key, auto compile)
    {
        for (auto it = entries.begin(); it != entries.end(); ++it)
        {
            if (it->first != key) continue;
            entries.splice(entries.begin(), entries, it);
            return entries.front().second;
        }
        auto image = compile();
        entries.emplace_front(std::move(key), image);
        if (entries.size() > capacity) entries.pop_back();
        return image;
    }

private:
    static constexpr std::size_t capacity = 16;
    std::list<std::pair<Key, Image>> entries;
};

namespace
{
std::atomic<bool> project_cache_default = false;

// Where retained evaluation IR is saved: the cache of the compiler that
// launched this program with -r, the project cache inside the compiler, or
// else the user's cache, since a standalone program cannot expect to write to
// the directory it runs in.
std::filesystem::path eval_cache()
{
    namespace fs = std::filesystem;
    if (const auto *run = std::getenv("MAINDO_RUN_CACHE"); run && *run) return run;
    if (project_cache_default) return build_cache::project_cache({});
    if (const auto *xdg = std::getenv("XDG_CACHE_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "maindo";
    if (const auto *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".cache" / "maindo";
    return fs::temp_directory_path() / "maindo";
}

}

namespace
{
[[noreturn]] void raise_eval_error(std::string_view kind, const std::exception &error)
{
    Object value = Apply{"=", {Node{Node::Type::Symbol, std::string(kind), {}},
                                 String{error.what()}}};
    if (auto *diagnostic = dynamic_cast<const Diagnostic *>(&error))
    {
        auto details = diagnostic->details;
        if (!diagnostic->includes_trace) details += stack_trace();
        value.diagnostics = std::make_shared<const ErrorDetails>(
            ErrorDetails{error.what(), std::move(details)});
    }
    raise_value(std::move(value), error.what());
}

// Eval source can use the postfix commands its module can: Base's, the
// module's own, and those it imports.
Node read_eval_syntax(const SourceText &source, const SourceLibrary *library = nullptr)
{
    try
    {
        if (library) return read_module(source, imported_postfix_commands(*library, library->entry));
        Reader reader{.source = source.text, .filename = source.name};
        return Read(reader);
    }
    catch (const std::runtime_error &error) { raise_eval_error("syntax-error", error); }
}

bool keep_eval_ir()
{
    const auto *keep = std::getenv("MAINDO_RUN_KEEP_IR");
    return keep && std::string_view(keep) == "1";
}

EvalCache::Image compile_eval_image(const std::string &text)
{
    if (keep_eval_ir())
    {
        build_cache::BuildDirectory scratch(eval_cache());
        scratch.keep_ir = true;
        build_cache::write_ir(scratch.path / "eval.ll", text);
    }
    // Each image exports maindo_entry. Give it its own symbol namespace,
    // retained by any values that still reference the compiled code.
    NativeJit jit;
    auto native = jit.compile(text, "maindo_entry", true);
    return {std::move(native.storage), reinterpret_cast<void *(*)(void *)>(native.entry)};
}

Object run_eval(EvalCache::Image image, Bindings &bindings, bool preserve_native = false)
{
    try { return md_run_eval(image.entry, bindings, std::move(image.library)); }
    catch (const Diagnostic &error)
    {
        if (preserve_native && error.original) std::rethrow_exception(error.original);
        throw;
    }
}

namespace
{
// Keeps one eval environment active for the duration of a nested run.
class EvalEnvironment
{
public:
    explicit EvalEnvironment(std::shared_ptr<Environment> scope)
    {
        if (!scope) return;
        push_eval_environment(scope);
        active = std::move(scope);
    }

    ~EvalEnvironment()
    {
        if (active) pop_eval_environment();
    }

    EvalEnvironment(const EvalEnvironment &) = delete;
    EvalEnvironment &operator=(const EvalEnvironment &) = delete;

private:
    std::shared_ptr<Environment> active;
};

std::string binding_name(const Object &key)
{
    if (auto *symbol = key.get_if<Symbol>()) return symbol->name;
    if (has_type(key, {"String", {}})) return string_bytes(key);
    throw std::runtime_error("environment keys must be symbols or strings");
}
}

std::string eval_ir(const Object &value, const Bindings &bindings, const SourceLibrary *modules,
                    const Bindings *environment, SourceDeclarations *declarations)
{
    Node expression;
    auto document = value.syntax_source();
    if (auto *code = value.get_if<String>())
    {
        document = std::make_shared<const SourceText>(SourceText{"<eval>", code->text});
        expression = read_eval_syntax(*document, modules);
    }
    else if (value.get_if<Node>() || value.get_if<Symbol>() || value.get_if<List>())
    {
        try { expression = syntax_node(value); }
        catch (const std::runtime_error &error) { raise_eval_error("syntax-error", error); }
    }
    else
        throw std::logic_error("expected eval source");
    if (expression.type != Node::Type::List || expression.children.empty() ||
        expression.children[0].type != Node::Type::Symbol || expression.children[0].lexeme != "do")
        expression = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(expression)}};
    if (!document) document = std::make_shared<const SourceText>(generated_source(expression));
    if (modules)
        return compile_ir(*modules, true, bindings, &expression, document.get(), environment, declarations);
    SourceLibrary standalone{{SourceModule{"", "", std::move(expression), *document}}, 0};
    return compile_ir(standalone, true, bindings, nullptr, nullptr, environment);
}

Object run_repl_input(EvalCache::ReplSession &session, const String &input, Bindings &bindings,
                      const Bindings *environment, Environment &scope,
                      std::shared_ptr<const std::string> &inspection)
{
    const auto saved = scope.declaration_snapshot();
    EvalCache::ReplSession::Input cache_key{input.text, {}, saved, session.revision};
    cache_key.bindings.reserve(bindings.size());
    for (const auto &[name, slot] : bindings)
        cache_key.bindings.emplace_back(name, binding_type(slot, true));
    const auto known = std::ranges::find(session.inputs, cache_key,
        &std::pair<EvalCache::ReplSession::Input, EvalCache::Image>::first);
    if (known != session.inputs.end())
    {
        session.inputs.splice(session.inputs.begin(), session.inputs, known);
        inspection = known->second.ir;
        return run_eval(known->second, bindings);
    }

    auto candidate_sources = session.sources;
    auto candidate_emission = session.emission;
    auto candidate_directives = session.directives;
    std::vector<std::string> postfix;
    for (const auto &[name, declaration] : *saved)
        if (!declaration.form.children.empty() && declaration.form.children.front().lexeme == "postfix-command")
            postfix.push_back(name);
    const SourceText command{"<repl>", input.text};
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
    const bool reload = head == "reload";
    std::optional<NativeEmission::ModuleKey> target;
    std::string source = input.text;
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
        auto found = std::ranges::find_if(candidate_sources, [&](const auto &item) {
            return item.second.name == name && item.first.parent_path() == session.root;
        });
        if (found == candidate_sources.end())
        {
            if (std::ranges::find(builtin_modules(), name, &SourceModule::name) != builtin_modules().end())
                throw std::runtime_error("built-in module " + name + " has no reloadable source");
            throw std::runtime_error("no loaded project module " + name);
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
    candidate_emission.saved_directive_bytes = reload ? 0 : candidate_directives.size();
    const SourceText document{"<repl>", reload ? source : candidate_directives + source,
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
    for (const auto &[name, declaration] : *saved)
    {
        entry.program.children.push_back(declaration.form);
        entry.definition_sources.insert_or_assign(name, declaration.document);
        entry.native_declarations.insert_or_assign(name, declaration.native_id);
    }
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
    const bool directive = head == "require" || head == "use" || head == "import" || head == "include";
    SourceDeclarations additions;
    std::map<NativeEmission::ModuleKey, Node> expanded;
    std::map<NativeEmission::ModuleKey, std::string> emitted_builtins;
    candidate_emission.emitted_builtins = &emitted_builtins;
    candidate_emission.expanded_modules = &expanded;
    inspection = [&] {
        return std::make_shared<const std::string>(compile_ir(
            library, true, bindings, &overlay, &document, environment, &additions, &candidate_emission));
    }();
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
    if (directive) candidate_directives += input.text + "\n";

    const bool cacheable = owners.empty() && !reload && !directive && additions.empty();
    const auto execute_image = [&] {
        auto result = run_eval(image, bindings);
        scope.publish_declarations(std::move(additions));
        return result;
    };
    auto result = owners.empty() ? execute_image() : run_reload_transaction(owners, execute_image);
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

Object eval_value(Object value, Bindings bindings, const char *library = nullptr,
                  std::size_t length = 0, std::size_t active = 0,
                  const Bindings *environment = nullptr, Environment *scope = nullptr)
{
    if (!value.get_if<String>() && has_type(value, {"String", {}})) value = String{string_bytes(value)};
    const auto *source = value.get_if<String>();
    const bool syntax = value.get_if<Node>();
    if (!source && !syntax && !value.get_if<Symbol>() && !value.get_if<List>())
        return value;

    const auto saved = scope ? scope->declaration_snapshot() : nullptr;
    const auto compile = [&] {
        std::optional<SourceLibrary> modules;
        if (library)
        {
            std::istringstream input(std::string(library, length));
            modules = unpack_library(decode(input), active);
            auto &module = modules->modules.at(active);
            if (saved)
                for (const auto &[name, declaration] : *saved)
                {
                    const auto &[form, document, native_id] = declaration;
                    std::erase_if(module.program.children, [&](const Node &existing) {
                        if (existing.children.size() < 2 ||
                            existing.children[1].type != Node::Type::Symbol ||
                            existing.children[1].lexeme != name)
                            return false;
                        const auto &kind = existing.children.front().lexeme;
                        return kind == "fun" || is_command_declaration(kind) ||
                               kind == ":=" || kind == "$bind" || kind == "generic";
                    });
                    module.program.children.push_back(form);
                    module.definition_sources.insert_or_assign(name, document);
                    if (native_id) module.native_declarations.insert_or_assign(name, native_id);
                    else module.native_declarations.erase(name);
                }
        }
        SourceDeclarations additions;
        auto ir = eval_ir(value, bindings, modules ? &*modules : nullptr, environment,
                          scope ? &additions : nullptr);
        auto image = compile_eval_image(ir);
        image.declarations = std::move(additions);
        return image;
    };
    const auto run = [&](EvalCache::Image image) {
        auto additions = std::move(image.declarations);
        auto result = run_eval(std::move(image), bindings);
        if (scope) scope->publish_declarations(std::move(additions));
        return result;
    };
    try
    {
        if (library && (source || syntax) && !keep_eval_ir())
        {
            auto &cache = execution_eval_cache();
            if (!cache) cache = std::make_shared<EvalCache>();
            EvalCache::Key key{library, length, active, {}, syntax, {}, std::nullopt};
            key.declarations = saved;
            if (source) key.source = source->text;
            else
            {
                // Node equality ignores offsets. Keep offsets and the source
                // document in the key so cache hits preserve stack traces.
                std::ostringstream output;
                encode(output, value);
                key.source = std::move(output).str();
            }
            // The program is checked against the types of the values it receives.
            for (const auto &[name, slot] : bindings)
                key.bindings.push_back(name + " " + type_text(binding_type(slot)));
            if (environment)
            {
                key.environment.emplace();
                for (const auto &[name, slot] : *environment)
                    key.environment->push_back(name + " " + type_text(binding_type(slot)) +
                        (std::ranges::find(bindings, std::pair{name, slot}) == bindings.end() ? " local" : " imported"));
            }
            return run(cache->get(std::move(key), compile));
        }
        return run(compile());
    }
    catch (const Raised &) { throw; }
    catch (const Fault &) { throw; }
    catch (const std::exception &error) { raise_eval_error("runtime-error", error); }
}

NativeJit::Image compile_commands(const std::string &key, const std::function<std::string()> &ir)
{
    namespace fs = std::filesystem;
    constexpr std::string_view entry = "maindo_entry";
    const auto name = key + ".o";
    const auto load_cached = [&](const fs::path &path) -> std::optional<NativeJit::Image> {
        std::error_code error;
        if (!fs::is_regular_file(path, error)) return std::nullopt;
        try
        {
            NativeJit jit;
            return jit.load_object(path, entry);
        }
        catch (const std::runtime_error &) { return std::nullopt; }
    };
    if (auto image = load_cached(fs::path(MAINDO_COMMAND_DIR) / name)) return std::move(*image);

    const auto compile_in_memory = [&] {
        NativeJit jit;
        return jit.compile(ir(), entry, true);
    };
    const auto *target = std::getenv("MAINDO_COMMAND_CACHE");
    if (!project_cache_default && (!target || !*target)) return compile_in_memory();
    const auto directory = target && *target ? fs::path(target) : eval_cache() / "commands";
    const auto path = directory / name;
    if (auto image = load_cached(path)) return std::move(*image);

    std::optional<build_cache::BuildDirectory> scratch;
    try { scratch.emplace(directory); }
    catch (const std::system_error &) { return compile_in_memory(); }
    const auto object = scratch->path / "commands.o";
    emit_native_object(ir(), object, false);
    NativeJit jit;
    auto image = jit.load_object(object, entry);
    // Publish only an object that linked successfully. Readers can use the
    // previous snapshot until the atomic rename completes.
    std::error_code ignored;
    fs::rename(object, path, ignored);
    if (ignored) return image;
    const auto prefix = key.substr(0, key.find('.') + 1);
    for (const auto &file : fs::directory_iterator(directory, ignored))
        if (const auto other = file.path().filename().string();
            !prefix.empty() && other.starts_with(prefix) && other != name)
            fs::remove(file.path(), ignored);
    return image;
}

Object run_source_ir(const std::string &ir)
{
    Bindings bindings;
    return run_eval(compile_eval_image(ir), bindings, true);
}
}

Object eval(const Node &expression) { return run_source_ir(compile_ir(expression)); }

Object load_commands(const std::string &key, const std::function<std::string()> &ir)
{
    ProgramScope scope;
    runtime_detail::ExecutionLock execution(runtime_detail::modules);
    auto &loaded = runtime_detail::modules->commands;
    if (const auto found = loaded.find(key); found != loaded.end()) return found->second;

    // Compilers can share the immutable image. Each program initializes its
    // own command closures and module bindings.
    static std::mutex mutex;
    static std::map<std::string, NativeJit::Image, std::less<>> images;
    NativeJit::Image native{};
    {
        std::lock_guard lock(mutex);
        if (const auto found = images.find(key); found != images.end()) native = found->second;
    }
    if (!native.storage)
    {
        auto compiled = compile_commands(key, ir);
        std::lock_guard lock(mutex);
        native = images.try_emplace(key, std::move(compiled)).first->second;
    }
    EvalCache::Image image{std::move(native.storage), reinterpret_cast<void *(*)(void *)>(native.entry)};
    Bindings bindings;
    auto value = md_run_eval(image.entry, bindings, image.library);
    return loaded.emplace(key, std::move(value)).first->second;
}

Object eval_library(const SourceLibrary &library)
{
    return run_source_ir(compile_ir(library, true, {}));
}

Object eval(std::string_view source) { return run_source_ir(compile_source(source, "<input>")); }

void use_project_cache() { project_cache_default = true; }

Object eval(const Object &value) { return eval_value(value, {}); }
}

namespace
{
void *eval_with_bindings(Object code, maindo::Bindings bindings, void *environment, auto evaluate)
{
    std::shared_ptr<Environment> scope;
    maindo::Bindings imports;
    if (environment)
    {
        auto holder = md_take(environment);
        if (!holder.get_if<Nothing>())
        {
            const auto *found = holder.get_if<std::shared_ptr<Environment>>();
            if (!found || !*found)
                throw std::runtime_error("eval environment must be an environment");
            scope = *found;
            // Environment bindings come after the caller's own, so caller
            // names shadow same-named environment entries.
            std::unordered_set<std::string> names;
            names.reserve(bindings.size());
            for (const auto &[name, slot] : bindings) names.insert(name);
            scope->visit_local([&](const Object &key, const Object &item) {
                auto name = maindo::binding_name(key);
                auto *slot = md_box(Object{item});
                if (names.insert(name).second) bindings.emplace_back(name, slot);
                imports.emplace_back(std::move(name), slot);
            });
        }
    }
    const maindo::runtime_detail::DeferHttpRepl defer_http;
    const bool tracked = static_cast<bool>(scope);
    maindo::EvalEnvironment guard(scope);
    return md_box(evaluate(std::move(code), std::move(bindings), tracked ? &imports : nullptr, scope.get()));
}
}

extern "C" void *md_eval_source(void *entry, void *context, const char *library, std::uint64_t length,
                                std::uint64_t active, void *environment)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    return eval_with_bindings(std::move(code), std::move(bindings), environment,
        [&](Object value, maindo::Bindings slots, const maindo::Bindings *imports, Environment *scope) {
            return maindo::eval_value(std::move(value), std::move(slots), library, length, active, imports, scope);
        });
}

extern "C" void *md_repl_input(void *entry, void *environment)
{
    return eval_with_bindings(md_take(entry), {}, environment,
        [](Object input, maindo::Bindings slots, const maindo::Bindings *imports, Environment *scope) {
            try
            {
                if (!scope) throw std::runtime_error("REPL requires an environment");
                auto &cache = maindo::execution_eval_cache();
                if (!cache) cache = std::make_shared<maindo::EvalCache>();
                if (!cache->repl) cache->repl = std::make_unique<maindo::EvalCache::ReplSession>();
                struct PublishInspection
                {
                    std::shared_ptr<const std::string> ir;
                    ~PublishInspection() { maindo::publish_repl_ir(std::move(ir)); }
                } inspection;
                return maindo::run_repl_input(*cache->repl, maindo::as<String>(input), slots,
                                              imports, *scope, inspection.ir);
            }
            catch (const maindo::Raised &) { throw; }
            catch (const maindo::Fault &) { throw; }
            catch (const std::exception &error) { maindo::raise_eval_error("runtime-error", error); }
        });
}

extern "C" void *md_start_http_repl(void *port_value, void *environment)
{
    using namespace maindo::runtime_detail;
    auto port = md_take(port_value);
    auto holder = md_take(environment);
    const auto *integer = port.get_if<Int>();
    if (!integer) throw std::runtime_error("HTTP REPL port must be an integer");
    const auto requested = integer->value;
    if (requested < 0 || requested > 65535)
        throw std::runtime_error("HTTP REPL port must be between 0 and 65535");
    auto scope = maindo::as<std::shared_ptr<Environment>>(holder);
    if (!scope) throw std::runtime_error("HTTP REPL requires an environment");
    if (modules->http_repl) throw std::runtime_error("the program already has an HTTP REPL");
    auto *program = modules;
    modules->http_repl = std::make_unique<HttpRepl>(requested,
        [program, scope = std::move(scope)](std::string source) -> HttpReplResult {
            Boxes values;
            Installed installed(program, &values);
            std::ostringstream output;
            auto success = true;
            try
            {
                maindo::with_captured_output(output, [&] {
                    auto result = md_take(md_repl_input(md_box(String{std::move(source)}),
                                                       md_box(Object{scope})));
                    output << maindo::display(result) << '\n';
                });
            }
            catch (const maindo::Raised &error)
            {
                success = false;
                output << error.what() << '\n' << error.details;
            }
            catch (const std::exception &error)
            {
                success = false;
                maindo::print_error(output, error);
            }
            return {success, std::move(output).str()};
        });
    return md_box(Int{modules->http_repl->port()});
}

extern "C" void *md_repl_module_exports(void *entry)
{
    auto name = md_take(entry);
    try
    {
        return md_box(maindo::inspect_repl_module(std::filesystem::current_path(), maindo::string_bytes(name)));
    }
    catch (const std::exception &error)
    {
        return md_box(String{error.what()});
    }
}

extern "C" void *md_read(void *entry, const char *library, std::uint64_t length, std::uint64_t active)
{
    auto text = md_take(entry);
    auto document = std::make_shared<const maindo::SourceText>(
        maindo::SourceText{"<read>", maindo::string_bytes(text)});
    std::istringstream input(std::string(library, length));
    const auto modules = maindo::unpack_library(maindo::decode(input), active);
    auto syntax = maindo::read_eval_syntax(*document, &modules);
    return md_box(Object(std::move(syntax), std::move(document)));
}
