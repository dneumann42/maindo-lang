#include "internal.hpp"

#include "../build_cache.hpp"
#include "../runtime/state.hpp"

#include <cstdlib>
#include <mutex>

namespace maindo
{
namespace
{
using jit_detail::eval_cache;

NativeJit::Image compile_commands(const std::string &key, const std::function<std::string()> &ir)
{
    namespace fs = std::filesystem;
    constexpr std::string_view entry = "maindo_entry";
    const auto name = key + ".o";
    // Objects are read through checked descriptors and loaded from memory, so
    // the code that runs is the code that was checked.
    const auto load_cached = [&](const fs::path &directory, bool allow_root) -> std::optional<NativeJit::Image> {
        auto bytes = build_cache::read_private_file(directory, name, allow_root);
        if (!bytes) return std::nullopt;
        try
        {
            NativeJit jit;
            return jit.load_object(*bytes, entry);
        }
        catch (const std::runtime_error &) { return std::nullopt; }
    };
    if (auto image = load_cached(fs::path(MAINDO_COMMAND_DIR), true)) return std::move(*image);

    const auto compile_in_memory = [&] {
        NativeJit jit;
        return jit.compile(ir(), entry, true);
    };
    const auto *target = std::getenv("MAINDO_COMMAND_CACHE");
    if (!jit_detail::project_cache_enabled() && (!target || !*target)) return compile_in_memory();
    fs::path directory;
    try { directory = target && *target ? fs::path(target) : eval_cache() / "commands"; }
    catch (const std::exception &) { return compile_in_memory(); }
    if (auto image = load_cached(directory, false)) return std::move(*image);

    std::optional<build_cache::BuildDirectory> scratch;
    try { scratch.emplace(directory); }
    catch (const std::system_error &) { return compile_in_memory(); }
    const auto object = scratch->path / "commands.o";
    emit_native_object(ir(), object, false);
    chmod(object.c_str(), 0600);
    auto bytes = build_cache::read_private_file(scratch->path, "commands.o");
    if (!bytes) return compile_in_memory();
    NativeJit jit;
    auto image = jit.load_object(*bytes, entry);
    // Publish only an object that linked successfully. Readers can use the
    // previous snapshot until the atomic rename completes.
    std::error_code ignored;
    fs::rename(object, directory / name, ignored);
    if (ignored) return image;
    const auto prefix = key.substr(0, key.find('.') + 1);
    for (const auto &file : fs::directory_iterator(directory, ignored))
        if (const auto other = file.path().filename().string();
            !prefix.empty() && other.starts_with(prefix) && other != name)
            fs::remove(file.path(), ignored);
    return image;
}
}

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
}
