#include "eval_internal.hpp"

#include "envs.hpp"
#include "native_jit.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <list>
#include <map>
#include <sstream>
#include <set>
#include <system_error>
#include <unordered_set>

extern char **environ;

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
std::filesystem::path project_cache(const std::filesystem::path &source)
{
    namespace fs = std::filesystem;
    const auto cwd = fs::current_path();
    const auto start = source.empty() || source == "-"
        ? cwd : fs::absolute(source).lexically_normal().parent_path();
    for (auto directory = start;; directory = directory.parent_path())
    {
        if (fs::exists(directory / ".git")) return directory / ".maindocache";
        if (directory == directory.root_path()) break;
    }
    const auto relative = start.lexically_relative(cwd);
    return (!relative.empty() && *relative.begin() != ".." ? cwd : start) / ".maindocache";
}

bool project_cache_default = false;

// Where eval and command libraries are built: the cache of the compiler that
// launched this program with -r, the project cache inside the compiler, or
// else the user's cache, since a standalone program cannot expect to write to
// the directory it runs in.
std::filesystem::path eval_cache()
{
    namespace fs = std::filesystem;
    if (const auto *run = std::getenv("MAINDO_RUN_CACHE"); run && *run) return run;
    if (project_cache_default) return project_cache({});
    if (const auto *xdg = std::getenv("XDG_CACHE_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "maindo";
    if (const auto *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        return fs::path(home) / ".cache" / "maindo";
    return fs::temp_directory_path() / "maindo";
}

class BuildDirectory
{
public:
    explicit BuildDirectory(const std::filesystem::path &cache)
    {
        std::filesystem::create_directories(cache);
        auto pattern = (cache / "build-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path = std::move(pattern);
    }

    ~BuildDirectory()
    {
        std::error_code error;
        if (!keep_ir)
        {
            std::filesystem::remove_all(path, error);
            return;
        }
        std::filesystem::remove_all(path / "tmp", error);
        std::filesystem::remove(path / "program", error);
        std::filesystem::remove(path / "eval.so", error);
    }

    std::filesystem::path compiler_temp() const
    {
        auto directory = path / "tmp";
        std::filesystem::create_directory(directory);
        return directory;
    }

    std::filesystem::path path;
    bool keep_ir = false;
};

void write_ir(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    if (!out) throw std::system_error(errno, std::generic_category(), "cannot write " + path.string());
}

int execute(std::vector<std::string> command,
            std::initializer_list<std::pair<std::string_view, std::string>> overrides,
            const posix_spawn_file_actions_t *actions = nullptr)
{
    std::vector<char *> args;
    for (auto &argument : command) args.push_back(argument.data());
    args.push_back(nullptr);
    std::vector<char *> env;
    for (auto entry = environ; *entry; ++entry)
    {
        const std::string_view variable(*entry);
        const auto name = variable.substr(0, variable.find('='));
        if (std::none_of(overrides.begin(), overrides.end(),
                         [name](const auto &override) { return override.first == name; }))
            env.push_back(*entry);
    }
    std::vector<std::string> settings;
    settings.reserve(overrides.size());
    for (const auto &[name, value] : overrides)
        settings.push_back(std::string(name) + '=' + value);
    for (auto &setting : settings) env.push_back(setting.data());
    env.push_back(nullptr);
    return spawn_and_wait(args.data(), env.data(), actions);
}

std::string clang_driver()
{
    if (auto *configured = std::getenv("MAINDO_CLANG"))
        return configured;
    return "clang++";
}

// The Clang command that builds an eval or command library.
std::vector<std::string> shared_command(const std::filesystem::path &source, const std::filesystem::path &library)
{
    return {clang_driver(), "-Wno-override-module", "-shared", "-fPIC", "-Wl,-Bsymbolic",
            source.string(), "-o", library.string()};
}
}

#ifdef MAINDO_BUILD_DIR
namespace
{
class ProgramInterrupt
{
public:
    ProgramInterrupt()
    {
        // The foreground program receives SIGINT too. A caught handler resets
        // on exec, so it does not change the program's default disposition.
        struct sigaction action{};
        action.sa_handler = [](int) {};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGINT, &action, &previous) == -1)
            throw std::system_error(errno, std::generic_category(), "handle program SIGINT");
    }

    ~ProgramInterrupt()
    {
        sigaction(SIGINT, &previous, nullptr);
    }

private:
    struct sigaction previous{};
};

void build(const std::filesystem::path &ir, const std::filesystem::path &output, bool enable_eval,
           bool optimize, const std::filesystem::path &temporary)
{
    const std::filesystem::path objects = MAINDO_BUILD_DIR;
    std::vector<std::string> command{
        clang_driver(), optimize ? "-O1" : "-O0", "-Wno-override-module", "-x", "ir", ir.string(), "-x", "none",
        (objects / "program_entry.o").string(), (objects / "runtime.o").string(),
        (objects / "reader.o").string(), (objects / "diagnostics.o").string(),
        (objects / "primitives.o").string(), (objects / "classes.o").string(),
        (objects / "native_layout.o").string(),
        (objects / "serialization.o").string(), (objects / "typecheck.o").string()
    };
    if (enable_eval)
    {
        command.insert(command.end(), {
            (objects / "evaluator.o").string(), (objects / "lowering.o").string(),
            (objects / "compiler.o").string(), (objects / "native_int.o").string(),
            (objects / "libraries.o").string(), (objects / "native_jit.o").string(),
            MAINDO_LLVM_LIBRARY,
            "-rdynamic", "-ldl"
        });
    }
    command.insert(command.end(), {"-o", output.string()});
    if (execute(std::move(command), {{"TMPDIR", temporary.string()}}) != 0)
        throw std::runtime_error("Clang failed to link the program");
}

}

int finish_build(std::string_view text, const std::filesystem::path &source,
                 const std::filesystem::path &ir_output, const std::filesystem::path &binary_output,
                 bool enable_eval, bool launch, bool keep_ir,
                 std::span<const std::string> arguments)
{
    namespace fs = std::filesystem;
    const auto cache = project_cache(source);
    BuildDirectory scratch(cache);
    const auto ir = scratch.path / "program.ll";
    write_ir(ir, text);
    scratch.keep_ir = keep_ir;

    const bool link = launch || !binary_output.empty();
    if (!ir_output.empty() && ir_output != "-")
        write_ir(ir_output, text);
    else if (!link)
        std::cout << text;

    if (!link) return 0;
    const auto binary = scratch.path / "program";
    build(ir, binary, enable_eval, !launch, scratch.compiler_temp());
    if (!binary_output.empty())
        fs::copy_file(binary, binary_output, fs::copy_options::overwrite_existing);
    if (!launch) return 0;

    const auto executable = binary_output.empty() ? binary : fs::absolute(binary_output);
    std::vector<std::string> command{executable.string()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    ProgramInterrupt interrupt;
    return execute(std::move(command), {{"MAINDO_RUN_CACHE", cache.string()},
                                        {"MAINDO_RUN_KEEP_IR", keep_ir ? "1" : "0"}});
}
#endif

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

// Compiles IR into a shared library in the scratch directory.
std::filesystem::path build_shared(const BuildDirectory &scratch, std::string_view ir, const std::string &stem)
{
    const auto source = scratch.path / (stem + ".ll");
    const auto library = scratch.path / (stem + ".so");
    write_ir(source, ir);
    if (execute(shared_command(source, library), {{"TMPDIR", scratch.compiler_temp().string()}}) != 0)
        throw std::runtime_error("Clang failed to compile " + stem);
    return library;
}

// Loads a generated library. Command closures run for the whole process, so
// their libraries are never unloaded.
EvalCache::Image open_entry(const std::filesystem::path &path, bool unload)
{
    void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    std::shared_ptr<void> library(handle, [unload](void *loaded) { if (unload) dlclose(loaded); });
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(handle, "maindo_entry"));
    if (!entry) throw std::runtime_error(path.string() + " has no entry point");
    return {std::move(library), entry};
}

EvalCache::Image compile_eval_image(const std::string &text)
{
    BuildDirectory scratch(eval_cache());
    scratch.keep_ir = keep_eval_ir();
    return open_entry(build_shared(scratch, text, "eval"), true);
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

thread_local bool compiling_repl = false;

struct ReplCompilation
{
    bool previous = std::exchange(compiling_repl, true);
    ~ReplCompilation() { compiling_repl = previous; }
};

Object run_repl_input(EvalCache::ReplSession &session, const String &input, Bindings &bindings,
                      const Bindings *environment, Environment &scope,
                      std::shared_ptr<const std::string> &inspection)
{
    auto candidate_sources = session.sources;
    auto candidate_emission = session.emission;
    auto candidate_directives = session.directives;
    const auto saved = scope.declaration_snapshot();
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
    std::optional<EvalCache::ReplSession::Input> cache_key;
    if (owners.empty() && !reload && !directive)
    {
        cache_key.emplace(document.text, std::vector<std::pair<std::string, Type>>{}, saved, session.revision);
        for (const auto &[name, slot] : bindings)
            cache_key->bindings.emplace_back(name, binding_type(slot, true));
        const auto known = std::ranges::find(session.inputs, *cache_key,
            &std::pair<EvalCache::ReplSession::Input, EvalCache::Image>::first);
        if (known != session.inputs.end())
        {
            session.inputs.splice(session.inputs.begin(), session.inputs, known);
            inspection = known->second.ir;
            return run_eval(known->second, bindings);
        }
    }
    SourceDeclarations additions;
    std::map<NativeEmission::ModuleKey, Node> expanded;
    std::map<NativeEmission::ModuleKey, std::string> emitted_builtins;
    candidate_emission.emitted_builtins = &emitted_builtins;
    candidate_emission.expanded_modules = &expanded;
    inspection = [&] {
        ReplCompilation compilation;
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

    const bool cacheable = cache_key && additions.empty();
    const auto execute_image = [&] {
        auto result = run_eval(image, bindings);
        scope.publish_declarations(std::move(additions));
        return result;
    };
    auto result = owners.empty() ? execute_image() : run_reload_transaction(owners, execute_image);
    session.archive.merge(new_versions);
    session.expanded.merge(new_expansions);
    session.contexts.merge(new_contexts);
    if (!owners.empty())
    {
        ++session.revision;
        session.inputs.clear();
    }
    if (cacheable)
    {
        session.inputs.emplace_front(std::move(*cache_key), std::move(image));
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

// Compiled commands live for the whole process: their closures run inside
// the compiler on every expansion. They are never unloaded.
std::map<std::string, Object, std::less<>> &loaded_commands()
{
    static auto *loaded = new std::map<std::string, Object, std::less<>>;
    return *loaded;
}

std::filesystem::path command_library(const std::string &key, const std::function<std::string()> &ir)
{
    namespace fs = std::filesystem;
    const auto name = key + ".so";
    const auto project = eval_cache() / "commands";
#ifdef MAINDO_BUILD_DIR
    // `make` compiles the built-in commands once, next to the compiler's objects.
    if (const auto shipped = fs::path(MAINDO_BUILD_DIR) / "commands" / name; fs::exists(shipped)) return shipped;
#endif
    if (fs::exists(project / name)) return project / name;

    const auto *target = std::getenv("MAINDO_COMMAND_CACHE");
    const auto directory = target && *target ? fs::path(target) : project;
    BuildDirectory scratch(directory);
    // Renaming within one directory is atomic, so parallel compilers can share the cache.
    fs::rename(build_shared(scratch, ir(), "commands"), directory / name);
    // Other versions of the same commands are outdated. A loaded library stays
    // mapped after its file is removed.
    const auto what = key.substr(0, key.find('.') + 1);
    std::error_code ignored;
    for (const auto &file : fs::directory_iterator(directory, ignored))
        if (const auto other = file.path().filename().string();
            !what.empty() && other.starts_with(what) && other != name)
            fs::remove(file.path(), ignored);
    return directory / name;
}

Object run_source_ir(const std::string &ir)
{
    Bindings bindings;
    return run_eval(compile_eval_image(ir), bindings, true);
}
}

// With `-###`, Clang prints the commands it would run to build a library: its
// version, driver mode, configuration, flags and linker, however MAINDO_CLANG
// reaches them. Arguments naming the probe's own directory (input, output,
// temporaries, working directory) differ on every build and are left out.
const std::string &shared_library_identity()
{
    static const std::string orc_identity = "llvm-orc";
    if (compiling_repl) return orc_identity;
    static const auto identity = [] {
        const BuildDirectory probe(std::filesystem::temp_directory_path());
        const auto source = probe.path / "commands.ll";
        const auto printed = probe.path / "commands.txt";
        write_ir(source, "");
        auto command = shared_command(source, probe.path / "commands.so");
        command.insert(command.begin() + 1, "-###");
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_addchdir_np(&actions, probe.path.c_str());
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, printed.c_str(), O_WRONLY | O_CREAT, 0600);
        const auto status = execute(std::move(command), {{"TMPDIR", probe.path.string()}}, &actions);
        posix_spawn_file_actions_destroy(&actions);
        std::ifstream in(printed, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        auto identity = std::to_string(status) + '\n';
        for (std::size_t at = 0; at < text.size();)
        {
            if (text[at] != '"')
            {
                identity += text[at++];
                continue;
            }
            auto end = at + 1;
            while (end < text.size() && text[end] != '"') end += text[end] == '\\' ? 2 : 1;
            if (const auto argument = text.substr(at, end + 1 - at);
                argument.find(probe.path.string()) == std::string::npos)
                identity += argument;
            at = end + 1;
        }
        return identity;
    }();
    return identity;
}

Object eval(const Node &expression) { return run_source_ir(compile_ir(expression)); }

Object load_commands(const std::string &key, const std::function<std::string()> &ir)
{
    auto &loaded = loaded_commands();
    if (const auto found = loaded.find(key); found != loaded.end()) return found->second;
    const auto image = [&]() -> EvalCache::Image {
        if (!compiling_repl) return open_entry(command_library(key, ir), false);
        NativeJit jit;
        auto native = jit.compile(ir(), "maindo_entry");
        return {std::move(native.storage), reinterpret_cast<void *(*)(void *)>(native.entry)};
    }();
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
