#include "internal.hpp"

#include "../runtime.hpp"
#include "../runtime/state.hpp"
#include "../primitives.hpp"

#include <sstream>
#include <unordered_set>

// The ABI that generated code calls to compile and run code while it runs.

namespace
{
void *eval_with_bindings(Object code, owl::Bindings bindings, void *environment, auto evaluate)
{
    std::shared_ptr<Environment> scope;
    owl::Bindings imports;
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
                auto name = owl::jit_detail::binding_name(key);
                auto *slot = md_box(Object{item});
                if (names.insert(name).second) bindings.emplace_back(name, slot);
                imports.emplace_back(std::move(name), slot);
            });
        }
    }
    const owl::runtime_detail::DeferHttpRepl defer_http;
    const bool tracked = static_cast<bool>(scope);
    owl::jit_detail::EvalEnvironment guard(scope);
    return md_box(evaluate(std::move(code), std::move(bindings), tracked ? &imports : nullptr, scope.get()));
}
}

extern "C" void *md_eval_source(void *entry, void *context, const char *library, std::uint64_t length,
                                std::uint64_t active, void *environment)
{
    auto code = md_take(entry);
    auto bindings = md_bindings(context);
    return eval_with_bindings(std::move(code), std::move(bindings), environment,
        [&](Object value, owl::Bindings slots, const owl::Bindings *imports, Environment *scope) {
            return owl::jit_detail::eval_value(std::move(value), std::move(slots), library, length, active, imports, scope);
        });
}

// Restores saved code: source evaluated in environment with only the
// standard library in scope, so its names resolve as they did when saved.
// Without a mode, source is a standard-library name, and is checked.
extern "C" void *md_restore_eval(const char *text, std::uint64_t length, void *environment, std::uint8_t mode)
{
    // An empty module of its own, so the code is an eval overlay: its
    // functions read the environment and nothing of the calling program.
    static const std::string library = [] {
        const owl::SourceLibrary empty{
            {owl::SourceModule{"@pickle", "Restore", Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}}},
                                  owl::SourceText{"<pickle>", ""}}},
            0};
        std::ostringstream out;
        owl::encode(out, owl::pack_library(empty));
        return out.str();
    }();
    struct Scope
    {
        owl::Restoring previous;
        ~Scope() { owl::restoring = previous; }
    } scope{std::exchange(owl::restoring, static_cast<owl::Restoring>(mode))};
    return eval_with_bindings(String{std::string(text, length)}, {}, environment,
        [](Object value, owl::Bindings slots, const owl::Bindings *imports, Environment *scope) {
            return owl::jit_detail::eval_value(std::move(value), std::move(slots), library.data(), library.size(),
                                                  0, imports, scope);
        });
}

extern "C" void *md_repl_input(void *entry, void *environment)
{
    return eval_with_bindings(md_take(entry), {}, environment,
        [](Object input, owl::Bindings slots, const owl::Bindings *imports, Environment *scope) {
            // Traces of errors in the input stop at the REPL that evaluates it.
            const owl::TraceBoundary boundary;
            try
            {
                if (!scope) throw std::runtime_error("REPL requires an environment");
                scope->begin_repl();
                auto &cache = owl::execution_eval_cache();
                if (!cache) cache = std::make_shared<owl::EvalCache>();
                if (!cache->repl)
                {
                    cache->repl = std::make_unique<owl::EvalCache::ReplSession>();
                    // A program's REPL loads the program's own project modules.
                    cache->repl->root = owl::repl_project_root();
                }
                struct PublishInspection
                {
                    std::shared_ptr<const std::string> ir;
                    ~PublishInspection() { owl::publish_repl_ir(std::move(ir)); }
                } inspection;
                return owl::jit_detail::run_repl_input(*cache->repl, owl::as<String>(input), slots,
                                              imports, *scope, inspection.ir);
            }
            catch (const owl::Raised &) { throw; }
            catch (const owl::Fault &) { throw; }
            catch (const std::exception &error) { owl::jit_detail::raise_eval_error("runtime-error", error); }
        });
}

// Serves an HTTP REPL for a program started with owl --run --repl-port.
// Input is evaluated like the terminal REPL's, in one environment kept for
// the life of the program. The runtime calls this through a weak reference,
// so programs built without the compiler do not link it.
extern "C" unsigned md_serve_launch_repl(unsigned port)
{
    auto scope = std::make_shared<Environment>();
    return owl::runtime_detail::start_http_repl(Int{port}, [scope](std::string source) {
        auto result = md_take(md_repl_input(md_box(String{std::move(source)}), md_box(Object{scope})));
        const auto *text = result.get_if<String>();
        owl::write_output((text ? text->text : owl::display(result)) + "\n");
        return true;
    });
}

extern "C" void *md_repl_module_exports(void *entry)
{
    auto name = md_take(entry);
    try
    {
        return md_box(owl::inspect_repl_module(owl::repl_project_root(), owl::string_bytes(name)));
    }
    catch (const std::exception &error)
    {
        return md_box(String{error.what()});
    }
}

extern "C" void *md_read(void *entry, const char *library, std::uint64_t length, std::uint64_t active)
{
    auto text = md_take(entry);
    auto document = std::make_shared<const owl::SourceText>(
        owl::SourceText{"<read>", owl::string_bytes(text)});
    std::istringstream input(std::string(library, length));
    const auto modules = owl::unpack_library(owl::decode(input), active);
    auto syntax = owl::jit_detail::read_eval_syntax(*document, &modules);
    return md_box(Object(std::move(syntax), std::move(document)));
}
