#include "internal.hpp"

#include "../build_cache.hpp"
#include "../reader.hpp"
#include "../runtime.hpp"

#include <atomic>
#include <cstdlib>
#include <mutex>

namespace maindo
{
namespace
{
std::atomic<bool> project_cache_default = false;

std::mutex &project_source_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::filesystem::path &project_source()
{
    static std::filesystem::path source;
    return source;
}
}

void use_project_cache() { project_cache_default = true; }

void set_project_source(const std::filesystem::path &source)
{
    std::lock_guard lock(project_source_mutex());
    project_source() = source;
}

namespace jit_detail
{
bool project_cache_enabled() { return project_cache_default; }

// Where retained evaluation IR and compiled commands are saved: the cache of
// the compiler that launched this program with -r, the cache of the project
// being compiled, or else the user's cache, since a standalone program cannot
// expect to write to the directory it runs in.
std::filesystem::path eval_cache()
{
    if (const auto *run = std::getenv("MAINDO_RUN_CACHE"); run && *run) return run;
    if (project_cache_default)
    {
        std::filesystem::path source;
        {
            std::lock_guard lock(project_source_mutex());
            source = project_source();
        }
        return build_cache::project_cache(source);
    }
    if (auto user = build_cache::user_cache()) return *user;
    throw std::runtime_error("no private cache directory is available");
}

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

Node read_eval_syntax(const SourceText &source, const SourceLibrary *library)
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
    EvalCache::Image image{std::move(native.storage), reinterpret_cast<void *(*)(void *)>(native.entry)};
    // Nothing links to an isolated image, so it can go once nothing uses its code.
    image.releasable = true;
    return image;
}

Object run_eval(EvalCache::Image image, Bindings &bindings, bool preserve_native)
{
    try { return md_run_eval(image.entry, bindings, std::move(image.library), image.releasable); }
    catch (const Diagnostic &error)
    {
        if (preserve_native && error.original) std::rethrow_exception(error.original);
        throw;
    }
}

Object run_source_ir(const std::string &ir)
{
    Bindings bindings;
    return run_eval(compile_eval_image(ir), bindings, true);
}
}
}
