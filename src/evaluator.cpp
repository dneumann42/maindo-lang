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
class Temporary
{
public:
    Temporary()
    {
        auto pattern = (std::filesystem::temp_directory_path() / "maindo-XXXXXX").string();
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
        (objects / "program_entry.o").string(), (objects / "runtime.o").string()
    };
    if (enable_eval)
    {
        command.insert(command.end(), {
            (objects / "evaluator.o").string(), (objects / "lowering.o").string(),
            (objects / "compiler.o").string(), (objects / "reader.o").string(),
            "-rdynamic", "-ldl"
        });
    }
    command.insert(command.end(), {"-o", output.string()});
    if (execute(std::move(command)) != 0)
        throw std::runtime_error("Clang failed to link the program");
}

int run_ir(std::string_view text, bool enable_eval, const std::filesystem::path &existing_ir)
{
    Temporary scratch;
    const auto ir = existing_ir.empty() ? scratch.path / "program.ll" : existing_ir;
    const auto binary = scratch.path / "program";
    if (existing_ir.empty())
    {
        std::ofstream out(ir, std::ios::binary);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << text;
        out.close();
    }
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
Object run_eval(const Node &expression, Bindings bindings)
{
    Temporary scratch;
    auto ir = scratch.path / "eval.ll";
    auto library = scratch.path / "eval.so";
    {
        std::ofstream out(ir, std::ios::binary);
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out << compile_ir(expression, true, bindings);
        out.close();
    }
    if (execute({clang_driver(), "-Wno-override-module", "-shared", "-fPIC",
                 "-Wl,-Bsymbolic", ir.string(), "-o", library.string()}) != 0)
        throw std::runtime_error("Clang failed to compile eval");

    void *handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) throw std::runtime_error(dlerror());
    auto close = [](void *library) { dlclose(library); };
    std::unique_ptr<void, decltype(close)> loaded(handle, close);
    auto entry = reinterpret_cast<void *(*)(void *)>(dlsym(loaded.get(), "maindo_entry"));
    if (!entry) throw std::runtime_error("eval library has no entry point");
    std::stringstream result;
    md_run(entry, &result, &bindings);
    return decode(result);
}

Node contextual_program(Node expression, const List &definitions)
{
    Node program{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}}};
    auto definition_name = [](const Node &form) -> std::string_view
    {
        if (form.type != Node::Type::List || form.children.size() < 3) return {};
        const auto &kind = form.children.front();
        if (kind.type != Node::Type::Symbol || (kind.lexeme != "command" && kind.lexeme != "fun"))
            return {};
        return form.children[1].lexeme;
    };
    auto &parts = expression.children;
    const bool sequence = expression.type == Node::Type::List && !parts.empty() &&
        parts.front().type == Node::Type::Symbol && parts.front().lexeme == "do";
    for (const auto &definition : definitions.items)
    {
        const auto &node = as<Node>(definition);
        bool shadowed = false;
        if (sequence)
            for (std::size_t i = 1; i < parts.size(); ++i)
                if (definition_name(parts[i]) == definition_name(node)) shadowed = true;
        if (!shadowed) program.children.push_back(node);
    }
    if (sequence)
        for (std::size_t i = 1; i < parts.size(); ++i) program.children.push_back(std::move(parts[i]));
    else
        program.children.push_back(std::move(expression));
    return program;
}

Object eval_value(Object value, Bindings bindings, const List &definitions)
{
    if (auto *code = value.get_if<String>())
        return run_eval(contextual_program(Read(code->text), definitions), std::move(bindings));
    if (value.get_if<Node>() || value.get_if<Symbol>() || value.get_if<List>())
        return run_eval(contextual_program(syntax_node(value), definitions), std::move(bindings));
    return value;
}
}

Object eval(const Node &expression) { return run_eval(expression, {}); }

Object eval(std::string_view source) { return eval(Read(source)); }

Object eval(const Object &value) { return eval_value(value, {}, {}); }
}

extern "C" void *md_eval(void *entry, void *context, void *definitions)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    auto declarations = md_take(definitions);
    return md_box(maindo::eval_value(std::move(code), std::move(bindings), maindo::as<List>(declarations)));
}

extern "C" void *md_read(void *entry)
{
    return md_box(Read(maindo::as<String>(md_take(entry)).text));
}
