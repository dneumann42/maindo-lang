#include "eval_internal.hpp"

#include "reader.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <spawn.h>
#include <system_error>
#include <sys/wait.h>

extern char **environ;

namespace maindo
{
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
    pid_t child;
    if (int error = posix_spawnp(&child, args.front(), nullptr, nullptr, args.data(), env.data()))
        throw std::system_error(error, std::generic_category(), command.front());
    int status;
    while (waitpid(child, &status, 0) == -1)
        if (errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "waitpid");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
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
           const std::filesystem::path &temporary)
{
    const std::filesystem::path objects = MAINDO_BUILD_DIR;
    std::vector<std::string> command{
        clang_driver(), "-Wno-override-module", "-x", "ir", ir.string(), "-x", "none",
        (objects / "program_entry.o").string(), (objects / "runtime.o").string(),
        (objects / "reader.o").string(), (objects / "diagnostics.o").string(),
        (objects / "primitives.o").string(), (objects / "serialization.o").string()
    };
    if (enable_eval)
    {
        command.insert(command.end(), {
            (objects / "evaluator.o").string(), (objects / "lowering.o").string(),
            (objects / "compiler.o").string(),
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
    build(ir, binary, enable_eval, scratch.compiler_temp());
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
    Object value = Apply{"::", {Node{Node::Type::Symbol, std::string(kind), {}},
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

Node read_eval_syntax(const SourceText &source)
{
    try { return Read(source.text, source.name); }
    catch (const std::runtime_error &error) { raise_eval_error("syntax-error", error); }
}

Object run_eval(const std::string &text, Bindings bindings, bool preserve_native = false)
{
    const auto *cache = std::getenv("MAINDO_RUN_CACHE");
    BuildDirectory scratch(cache && *cache ? std::filesystem::path(cache) : project_cache({}));
    auto ir = scratch.path / "eval.ll";
    auto library = scratch.path / "eval.so";
    write_ir(ir, text);
    const auto *keep_ir = std::getenv("MAINDO_RUN_KEEP_IR");
    scratch.keep_ir = keep_ir && std::string_view(keep_ir) == "1";
    if (execute({clang_driver(), "-Wno-override-module", "-shared", "-fPIC",
                 "-Wl,-Bsymbolic", ir.string(), "-o", library.string()},
                {{"TMPDIR", scratch.compiler_temp().string()}}) != 0)
        throw std::runtime_error("Clang failed to compile eval");

    void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    auto close = [](void *library) { dlclose(library); };
    std::shared_ptr<void> loaded(handle, close);
    md_keep_code(loaded);
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(loaded.get(), "maindo_entry"));
    if (!entry) throw std::runtime_error("eval library has no entry point");
    std::stringstream result;
    try { md_run(entry, &result, &bindings, 0, nullptr); }
    catch (const Diagnostic &error)
    {
        if (preserve_native && error.original) std::rethrow_exception(error.original);
        throw;
    }
    return decode(result);
}

Object eval_value(Object value, Bindings bindings, const SourceLibrary *modules)
{
    Node expression;
    auto document = value.syntax_source();
    if (auto *code = value.get_if<String>())
    {
        document = std::make_shared<const SourceText>(SourceText{"<eval>", code->text});
        expression = read_eval_syntax(*document);
    }
    else if (value.get_if<Node>() || value.get_if<Symbol>() || value.get_if<List>())
    {
        try { expression = syntax_node(value); }
        catch (const std::runtime_error &error) { raise_eval_error("syntax-error", error); }
    }
    else
        return value;
    if (expression.type != Node::Type::List || expression.children.empty() ||
        expression.children[0].type != Node::Type::Symbol || expression.children[0].lexeme != "do")
        expression = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(expression)}};
    if (!document) document = std::make_shared<const SourceText>(generated_source(expression));
    try
    {
        if (modules)
        {
            auto ir = compile_ir(*modules, true, bindings, &expression, document.get());
            return run_eval(ir, std::move(bindings));
        }
        SourceLibrary standalone{{SourceModule{"", "", std::move(expression), {}}}, 0};
        if (document) standalone.modules[0].source = *document;
        auto ir = compile_ir(standalone, true, bindings);
        return run_eval(ir, std::move(bindings));
    }
    catch (const Raised &) { throw; }
    catch (const std::exception &error) { raise_eval_error("runtime-error", error); }
}
}

Object eval(const Node &expression) { return run_eval(compile_ir(expression), {}, true); }

Object eval_library(const SourceLibrary &library)
{
    return run_eval(compile_ir(library, true, {}), {}, true);
}

Object eval(std::string_view source) { return run_eval(compile_source(source, "<input>"), {}, true); }

Object eval(const Object &value) { return eval_value(value, {}, nullptr); }
}

extern "C" void *md_eval(void *entry, void *context, void *library, std::uint64_t active)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    auto modules = maindo::unpack_library(md_take(library), active);
    return md_box(maindo::eval_value(std::move(code), std::move(bindings), &modules));
}

extern "C" void *md_read(void *entry)
{
    auto text = md_take(entry);
    auto document = std::make_shared<const maindo::SourceText>(
        maindo::SourceText{"<read>", maindo::as<String>(text).text});
    auto syntax = maindo::read_eval_syntax(*document);
    return md_box(Object(std::move(syntax), std::move(document)));
}
