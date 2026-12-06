#include "jit/native.hpp"
#include "build_cache.hpp"
#include "ffi.hpp"
#include "jit/jit.hpp"
#include "profile.hpp"
#include "runtime.hpp"

#include <clang/Basic/Diagnostic.h>
#include <clang/Basic/DiagnosticOptions.h>
#include <clang/Driver/Compilation.h>
#include <clang/Driver/Driver.h>
#include <clang/Frontend/TextDiagnosticPrinter.h>
#include <lld/Common/Driver.h>
#include <llvm/Support/VirtualFileSystem.h>
#include <llvm/TargetParser/Host.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <spawn.h>
#include <mutex>
#include <stdexcept>
#include <vector>

LLD_HAS_DRIVER(elf)

extern char **environ;

namespace maindo
{
namespace
{
void link_native_executable(const std::vector<std::string> &arguments)
{
    static std::mutex linker_mutex;
    std::lock_guard lock(linker_mutex);
    clang::DiagnosticOptions options;
    clang::TextDiagnosticPrinter printer(llvm::errs(), options);
    clang::DiagnosticsEngine diagnostics(llvm::makeIntrusiveRefCnt<clang::DiagnosticIDs>(),
                                         options, &printer, false);
    clang::driver::Driver driver(MAINDO_CLANG_DRIVER, llvm::sys::getDefaultTargetTriple(), diagnostics);
    // The driver plans the host CRT and C++ library arguments. Its linker
    // path only identifies the planned job, which is executed by LLD below.
    std::vector<const char *> invocation{
        MAINDO_CLANG_DRIVER, "--driver-mode=g++", "-fuse-ld=lld", "--ld-path=/proc/self/exe"
    };
    for (const auto &argument : arguments) invocation.push_back(argument.c_str());
    const std::unique_ptr<clang::driver::Compilation> compilation(driver.BuildCompilation(invocation));
    if (!compilation || diagnostics.hasErrorOccurred() || compilation->getJobs().size() != 1)
        throw std::runtime_error("unable to construct the native linker command");

    const auto &job = *compilation->getJobs().begin();
    std::vector<const char *> linker{"ld.lld"};
    for (auto argument : job.getArguments()) linker.push_back(argument);
    const auto result = lld::lldMain(linker, llvm::outs(), llvm::errs(), {{lld::Gnu, &lld::elf::link}});
    if (!result.canRunAgain) std::quick_exit(result.retCode);
    if (result.retCode != 0) throw std::runtime_error("LLD failed to link the program");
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
    std::unique_lock<std::mutex> handler_lock{interrupt_handler_mutex()};
    struct sigaction previous{};
};

void build(std::string_view ir, const std::filesystem::path &output, bool enable_eval, bool optimize)
{
    namespace fs = std::filesystem;
    std::error_code error;
    const auto executable = fs::read_symlink("/proc/self/exe", error);
    auto objects = fs::path(MAINDO_BUILD_DIR);
    auto llvm = fs::path(MAINDO_LLVM_DIR);
    fs::path archives;
    if (!error)
    {
        const auto prefix = executable.parent_path().parent_path();
        const auto installed = prefix / "lib" / "maindo";
        const auto legacy = prefix / "libexec" / "maindo";
        if (fs::is_regular_file(installed / "runtime.a", error))
        {
            archives = installed;
            llvm = installed / "llvm";
        }
        else if (fs::is_regular_file(legacy / "program_entry.o", error))
        {
            objects = legacy;
            llvm = legacy / "llvm";
        }
    }
    const auto object = output.parent_path() / "program.o";
    {
        profile::Stage stage("build: object code");
        emit_native_object(ir, object, optimize);
    }
    std::vector<std::string> command{object.string()};
    if (archives.empty())
    {
        for (const auto *name : {MAINDO_RUNTIME_OBJECTS}) command.push_back((objects / name).string());
        if (enable_eval)
            for (const auto *name : {MAINDO_EVAL_OBJECTS}) command.push_back((objects / name).string());
    }
    else
    {
        // Include the same objects as the source build, even when reached only through the JIT.
        command.push_back("-Wl,--whole-archive");
        command.push_back((archives / "runtime.a").string());
        if (enable_eval) command.push_back((archives / "eval.a").string());
        command.push_back("-Wl,--no-whole-archive");
    }
    if (enable_eval)
    {
        // LLVM links statically, so the program runs without an LLVM installation.
        command.push_back("-Wl,--start-group");
        for (const auto *name : {MAINDO_LLVM_LIBRARIES})
        {
            command.push_back((llvm / name).string());
            command.push_back(std::string("-Wl,--exclude-libs=") + name);
        }
        command.push_back("-Wl,--end-group");
        for (const auto *name : {MAINDO_LLVM_SYSTEM_LIBRARIES}) command.push_back(name);
        command.push_back("-rdynamic");
    }
    while (ir.starts_with(ffi::native_library_prefix))
    {
        ir.remove_prefix(ffi::native_library_prefix.size());
        const auto newline = ir.find('\n');
        const auto library = ir.substr(0, newline);
        if (newline == std::string_view::npos || !ffi::valid_library_name(library))
            throw std::runtime_error("invalid native library declaration in LLVM IR");
        // FFI resolves these symbols at run time, so there are no relocations
        // that would keep a dependency with the linker's as-needed setting.
        command.push_back("-Wl,--push-state,--no-as-needed");
        command.push_back("-l" + std::string(library));
        command.push_back("-Wl,--pop-state");
        ir.remove_prefix(newline + 1);
    }
    command.insert(command.end(), {"-o", output.string()});
    {
        profile::Stage stage("build: link executable");
        link_native_executable(command);
    }
}

}

int finish_build(std::string_view text, const std::filesystem::path &source,
                 const std::filesystem::path &ir_output, const std::filesystem::path &binary_output,
                 bool enable_eval, bool launch, bool keep_ir,
                 std::span<const std::string> arguments, const std::string &repl_port)
{
    profile::Stage stage("finish build");
    namespace fs = std::filesystem;
    const auto cache = build_cache::project_cache(source);
    build_cache::BuildDirectory scratch(cache);
    if (keep_ir) build_cache::write_ir(scratch.path / "program.ll", text);
    scratch.keep_ir = keep_ir;

    const bool link = launch || !binary_output.empty();
    if (!ir_output.empty() && ir_output != "-")
        build_cache::write_ir(ir_output, text);
    else if (!link)
        write_console(text);

    if (!link) return 0;
    const auto binary = scratch.path / "program";
    build(text, binary, enable_eval, !launch);
    if (!binary_output.empty())
        fs::copy_file(binary, binary_output, fs::copy_options::overwrite_existing);
    if (!launch) return 0;

    const auto executable = binary_output.empty() ? binary : fs::absolute(binary_output);
    std::vector<std::string> command{executable.string()};
    command.insert(command.end(), arguments.begin(), arguments.end());
    ProgramInterrupt interrupt;
    // The program serves its HTTP REPL on this port before its code runs.
    return execute(std::move(command), {{"MAINDO_RUN_CACHE", cache.string()},
                                        {"MAINDO_RUN_KEEP_IR", keep_ir ? "1" : "0"},
                                        {"MAINDO_REPL_PORT", repl_port}});
}
}
