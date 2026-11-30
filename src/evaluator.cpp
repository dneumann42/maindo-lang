#include "eval_internal.hpp"

#include "envs.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <list>
#include <map>
#include <sstream>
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
    };

    Image get(const char *library, std::size_t length, std::size_t active, std::string_view source, bool syntax,
              const Bindings &bindings, const Bindings *environment, auto compile)
    {
        const auto same_names = [](const auto &names, const Bindings &slots) {
            return std::ranges::equal(names, slots, std::equal_to<>{},
                                      std::identity{}, &Bindings::value_type::first);
        };
        for (auto it = entries.begin(); it != entries.end(); ++it)
        {
            if (it->library != library || it->length != length || it->active != active ||
                it->source != source || it->syntax != syntax ||
                !same_names(it->bindings, bindings) ||
                it->environment.has_value() != (environment != nullptr) ||
                (environment && !same_names(*it->environment, *environment)))
                continue;
            entries.splice(entries.begin(), entries, it);
            return entries.front().image;
        }

        auto image = compile();
        Entry entry{library, length, active, std::string(source), syntax, {}, std::nullopt, image};
        for (const auto &[name, slot] : bindings) entry.bindings.push_back(name);
        if (environment)
        {
            entry.environment.emplace();
            for (const auto &[name, slot] : *environment) entry.environment->push_back(name);
        }
        entries.push_front(std::move(entry));
        if (entries.size() > capacity) entries.pop_back();
        return image;
    }

private:
    static constexpr std::size_t capacity = 16;

    // Generated library addresses stay valid for this execution. Cache only
    // code and binding layouts, never values, slots, or environments.
    struct Entry
    {
        const char *library;
        std::size_t length;
        std::size_t active;
        std::string source;
        bool syntax;
        std::vector<std::string> bindings;
        std::optional<std::vector<std::string>> environment;
        Image image;
    };
    std::list<Entry> entries;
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
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << text;
    out.close();
}

int execute(std::vector<std::string> command,
            std::initializer_list<std::pair<std::string_view, std::string>> overrides)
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
    return spawn_and_wait(args.data(), env.data());
}

std::string clang_driver()
{
    if (auto *configured = std::getenv("MAINDO_CLANG"))
        return configured;
    return "clang++";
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
            (objects / "libraries.o").string(),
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
        fs::copy_file(ir, ir_output, fs::copy_options::overwrite_existing);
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

EvalCache::Image compile_eval_image(const std::string &text)
{
    const auto *cache = std::getenv("MAINDO_RUN_CACHE");
    BuildDirectory scratch(cache && *cache ? std::filesystem::path(cache) : project_cache({}));
    auto ir = scratch.path / "eval.ll";
    auto library = scratch.path / "eval.so";
    write_ir(ir, text);
    scratch.keep_ir = keep_eval_ir();
    if (execute({clang_driver(), "-Wno-override-module", "-shared", "-fPIC",
                 "-Wl,-Bsymbolic", ir.string(), "-o", library.string()},
                {{"TMPDIR", scratch.compiler_temp().string()}}) != 0)
        throw std::runtime_error("Clang failed to compile eval");

    void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    auto close = [](void *library) { dlclose(library); };
    std::shared_ptr<void> loaded(handle, close);
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(loaded.get(), "maindo_entry"));
    if (!entry) throw std::runtime_error("eval library has no entry point");
    return {std::move(loaded), entry};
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
    if (auto *text = key.get_if<String>()) return text->text;
    throw std::runtime_error("environment keys must be symbols or strings");
}
}

std::string eval_ir(const Object &value, const Bindings &bindings, const SourceLibrary *modules,
                    const Bindings *environment)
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
        return compile_ir(*modules, true, bindings, &expression, document.get(), environment);
    SourceLibrary standalone{{SourceModule{"", "", std::move(expression), *document}}, 0};
    return compile_ir(standalone, true, bindings, nullptr, nullptr, environment);
}

Object eval_value(Object value, Bindings bindings, const char *library = nullptr,
                  std::size_t length = 0, std::size_t active = 0,
                  const Bindings *environment = nullptr, const SourceLibrary *decoded = nullptr)
{
    const auto *source = value.get_if<String>();
    const bool syntax = value.get_if<Node>();
    if (!source && !syntax && !value.get_if<Symbol>() && !value.get_if<List>())
        return value;

    const auto compile = [&] {
        std::optional<SourceLibrary> modules;
        if (library)
        {
            std::istringstream input(std::string(library, length));
            modules = unpack_library(decode(input), active);
        }
        return compile_eval_image(eval_ir(value, bindings, modules ? &*modules : decoded, environment));
    };
    try
    {
        if (library && (source || syntax) && !keep_eval_ir())
        {
            auto &cache = execution_eval_cache();
            if (!cache) cache = std::make_shared<EvalCache>();
            std::string encoded;
            if (syntax)
            {
                // Node equality ignores offsets. Keep offsets and the source
                // document in the key so cache hits preserve stack traces.
                std::ostringstream output;
                encode(output, value);
                encoded = std::move(output).str();
            }
            const std::string_view key = source ? source->text : encoded;
            return run_eval(cache->get(library, length, active, key, syntax, bindings, environment, compile), bindings);
        }
        return run_eval(compile(), bindings);
    }
    catch (const Raised &) { throw; }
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
    const auto *run_cache = std::getenv("MAINDO_RUN_CACHE");
    const auto project = (run_cache && *run_cache ? fs::path(run_cache) : project_cache({})) / "commands";
#ifdef MAINDO_BUILD_DIR
    // `make` compiles the built-in commands once, next to the compiler's objects.
    if (const auto shipped = fs::path(MAINDO_BUILD_DIR) / "commands" / name; fs::exists(shipped)) return shipped;
#endif
    if (fs::exists(project / name)) return project / name;

    const auto *target = std::getenv("MAINDO_COMMAND_CACHE");
    const auto directory = target && *target ? fs::path(target) : project;
    fs::create_directories(directory);
    BuildDirectory scratch(directory);
    const auto source = scratch.path / "commands.ll";
    const auto library = scratch.path / "commands.so";
    write_ir(source, ir());
    if (execute({clang_driver(), "-Wno-override-module", "-shared", "-fPIC", "-Wl,-Bsymbolic",
                 source.string(), "-o", library.string()},
                {{"TMPDIR", scratch.compiler_temp().string()}}) != 0)
        throw std::runtime_error("Clang failed to compile commands");
    // Renaming within one directory is atomic, so parallel compilers can share the cache.
    fs::rename(library, directory / name);
    return directory / name;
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
    auto &loaded = loaded_commands();
    if (const auto found = loaded.find(key); found != loaded.end()) return found->second;
    const auto path = command_library(key, ir);
    void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    std::shared_ptr<void> code(handle, [](void *) {});
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(handle, "maindo_entry"));
    if (!entry) throw std::runtime_error("command library has no entry point");
    Bindings bindings;
    auto value = md_run_eval(entry, bindings, std::move(code));
    return loaded.emplace(key, std::move(value)).first->second;
}

Object eval_library(const SourceLibrary &library)
{
    return run_source_ir(compile_ir(library, true, {}));
}

Object eval(std::string_view source) { return run_source_ir(compile_source(source, "<input>")); }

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
                if (!names.insert(name).second) return;
                bindings.emplace_back(name, md_box(Object{item}));
                imports.emplace_back(std::move(name), nullptr);
            });
        }
    }
    const bool tracked = static_cast<bool>(scope);
    maindo::EvalEnvironment guard(std::move(scope));
    return md_box(evaluate(std::move(code), std::move(bindings), tracked ? &imports : nullptr));
}
}

extern "C" void *md_eval_source(void *entry, void *context, const char *library, std::uint64_t length,
                                std::uint64_t active, void *environment)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    return eval_with_bindings(std::move(code), std::move(bindings), environment,
        [&](Object value, maindo::Bindings slots, const maindo::Bindings *imports) {
            return maindo::eval_value(std::move(value), std::move(slots), library, length, active, imports);
        });
}

// Previously emitted IR passes a boxed copy of the library.
extern "C" void *md_eval(void *entry, void *context, void *library, std::uint64_t active,
                         void *environment)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    const auto modules = maindo::unpack_library(md_take(library), active);
    return eval_with_bindings(std::move(code), std::move(bindings), environment,
        [&](Object value, maindo::Bindings slots, const maindo::Bindings *imports) {
            return maindo::eval_value(std::move(value), std::move(slots), nullptr, 0, 0, imports, &modules);
        });
}

extern "C" void *md_read(void *entry)
{
    auto text = md_take(entry);
    auto document = std::make_shared<const maindo::SourceText>(
        maindo::SourceText{"<read>", maindo::as<String>(text).text});
    auto syntax = maindo::read_eval_syntax(*document);
    return md_box(Object(std::move(syntax), std::move(document)));
}
