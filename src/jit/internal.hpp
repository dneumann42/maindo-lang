#pragma once

// Shared by the files that compile and run code while a program runs:
// eval input, REPL input and compile-time command libraries.

#include "../eval_internal.hpp"
#include "../envs.hpp"
#include "native.hpp"

#include <filesystem>
#include <list>
#include <map>
#include <optional>
#include <string>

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
        bool releasable = false;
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
}

namespace maindo::jit_detail
{
// Where eval and command images keep retained IR and object files.
std::filesystem::path eval_cache();
bool project_cache_enabled();
bool keep_eval_ir();
// Raises a catchable Maindo error of kind for a failed compilation or run.
[[noreturn]] void raise_eval_error(std::string_view kind, const std::exception &error);
// Eval source can use the postfix commands its module can: Base's, the
// module's own, and those it imports.
Node read_eval_syntax(const SourceText &source, const SourceLibrary *library = nullptr);
EvalCache::Image compile_eval_image(const std::string &text);
Object run_eval(EvalCache::Image image, Bindings &bindings, bool preserve_native = false);
// Compiles and runs a whole program's IR.
Object run_source_ir(const std::string &ir);
std::string binding_name(const Object &key);
// Compiles and runs eval input with the caller's bindings, in the module
// packed into library when there is one.
Object eval_value(Object value, Bindings bindings, const char *library = nullptr,
                  std::size_t length = 0, std::size_t active = 0,
                  const Bindings *environment = nullptr, Environment *scope = nullptr);
// Compiles and runs one REPL input in the session, including use and reload
// directives and in-module definitions.
Object run_repl_input(EvalCache::ReplSession &session, const String &input, Bindings &bindings,
                      const Bindings *environment, Environment &scope,
                      std::shared_ptr<const std::string> &inspection, std::string_view filename = "<repl>");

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
}
