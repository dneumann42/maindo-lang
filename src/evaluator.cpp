#include "eval_internal.hpp"

#include "reader.hpp"
#include "runtime.hpp"

#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>
#include <fstream>
#include <spawn.h>
#include <system_error>
#include <sys/wait.h>

extern char **environ;

namespace maindo
{
namespace
{
std::filesystem::path project_root(const std::filesystem::path &source)
{
    namespace fs = std::filesystem;
    const auto cwd = fs::current_path();
    const auto start = source.empty() || source == "-"
        ? cwd : fs::absolute(source).lexically_normal().parent_path();
    for (auto directory = start;; directory = directory.parent_path())
    {
        if (fs::exists(directory / ".git")) return directory;
        if (directory == directory.root_path()) break;
    }
    const auto relative = start.lexically_relative(cwd);
    return !relative.empty() && *relative.begin() != ".." ? cwd : start;
}

class Temporary
{
public:
    explicit Temporary(const std::filesystem::path &source = {})
    {
        const auto cache = project_root(source) / ".maindocache";
        std::filesystem::create_directories(cache);
        auto pattern = (cache / "build-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path = std::move(pattern);
    }

    ~Temporary()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }

    std::filesystem::path path;
};

void write_ir(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out << text;
    out.close();
}

int execute(std::vector<std::string> command)
{
    std::vector<char *> args;
    for (auto &argument : command) args.push_back(argument.data());
    args.push_back(nullptr);
    pid_t child;
    if (int error = posix_spawnp(&child, args.front(), nullptr, nullptr, args.data(), environ))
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
void build(const std::filesystem::path &ir, const std::filesystem::path &output, bool enable_eval)
{
    const std::filesystem::path objects = MAINDO_BUILD_DIR;
    std::vector<std::string> command{
        clang_driver(), "-Wno-override-module", "-x", "ir", ir.string(), "-x", "none",
        (objects / "program_entry.o").string(), (objects / "runtime.o").string(),
        (objects / "reader.o").string()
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
    if (execute(std::move(command)) != 0)
        throw std::runtime_error("Clang failed to link the program");
}

void build_ir(std::string_view text, const std::filesystem::path &output,
              bool enable_eval, const std::filesystem::path &source)
{
    Temporary scratch(source);
    const auto ir = scratch.path / "program.ll";
    write_ir(ir, text);
    build(ir, output, enable_eval);
}

int run_ir(std::string_view text, bool enable_eval, const std::filesystem::path &existing_ir,
           const std::filesystem::path &source)
{
    Temporary scratch(source);
    const auto ir = existing_ir.empty() ? scratch.path / "program.ll" : existing_ir;
    const auto binary = scratch.path / "program";
    if (existing_ir.empty()) write_ir(ir, text);
    build(ir, binary, enable_eval);
    return run(binary);
}

int run(const std::filesystem::path &binary)
{
    return execute({std::filesystem::absolute(binary).string()});
}
#endif

namespace
{
Object run_eval(const std::string &text, Bindings bindings)
{
    Temporary scratch;
    auto ir = scratch.path / "eval.ll";
    auto library = scratch.path / "eval.so";
    write_ir(ir, text);
    if (execute({clang_driver(), "-Wno-override-module", "-shared", "-fPIC",
                 "-Wl,-Bsymbolic", ir.string(), "-o", library.string()}) != 0)
        throw std::runtime_error("Clang failed to compile eval");

    void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    auto close = [](void *library) { dlclose(library); };
    std::shared_ptr<void> loaded(handle, close);
    md_keep_code(loaded);
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(loaded.get(), "maindo_entry"));
    if (!entry) throw std::runtime_error("eval library has no entry point");
    std::stringstream result;
    md_run(entry, &result, &bindings);
    return decode(result);
}

Object eval_value(Object value, Bindings bindings, const SourceLibrary *modules)
{
    Node expression;
    if (auto *code = value.get_if<String>())
        expression = Read(code->text);
    else if (value.get_if<Node>() || value.get_if<Symbol>() || value.get_if<List>())
        expression = syntax_node(value);
    else
        return value;
    if (expression.type != Node::Type::List || expression.children.empty() ||
        expression.children[0].type != Node::Type::Symbol || expression.children[0].lexeme != "do")
        expression = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(expression)}};
    auto ir = modules ? compile_ir(*modules, true, bindings, &expression)
                      : compile_ir(expression, true, bindings);
    return run_eval(ir, std::move(bindings));
}
}

Object eval(const Node &expression) { return run_eval(compile_ir(expression), {}); }

Object eval_library(const SourceLibrary &library)
{
    return run_eval(compile_ir(library, true, {}), {});
}

Object eval(std::string_view source) { return eval(Read(source)); }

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
    return md_box(Read(maindo::as<String>(md_take(entry)).text));
}
