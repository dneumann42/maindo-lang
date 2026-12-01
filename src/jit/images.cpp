#include "internal.hpp"

#include "../build_cache.hpp"
#include "../reader.hpp"
#include "../runtime.hpp"

#include <atomic>
#include <cstdlib>

namespace maindo
{
namespace
{
std::atomic<bool> project_cache_default = false;
}

void use_project_cache() { project_cache_default = true; }

namespace jit_detail
{
bool project_cache_enabled() { return project_cache_default; }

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
    return {std::move(native.storage), reinterpret_cast<void *(*)(void *)>(native.entry)};
}

Object run_eval(EvalCache::Image image, Bindings &bindings, bool preserve_native)
{
    try { return md_run_eval(image.entry, bindings, std::move(image.library)); }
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
