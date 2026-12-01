#include "lowering.hpp"
#include "../runtime/state.hpp"

namespace maindo::lowering_detail
{
namespace
{
// Each compilation gets deterministic fresh names, including nested command compilations.
struct FreshNames
{
    std::uint64_t outer = exchange_fresh_names(0);
    ~FreshNames() { exchange_fresh_names(outer); }
};
}

std::string Lowering::compile(const SourceLibrary &library, const Bindings &bindings, const Node *overlay,
                              const SourceText *overlay_source, const Bindings *environment,
                              SourceDeclarations *declarations, const NativeEmission *emission,
                              List *module_exports)
{
    source = &library;
    native_emission = emission;
    numeric_aliases_possible = eval_enabled || !bindings.empty() || environment || overlay;
    Node expanded_overlay = overlay ? *overlay : Node{};
    eval_overlay = overlay ? &expanded_overlay : nullptr;
    eval_document = overlay_source;

    prepare_modules(library);
    auto &active = spaces.at(library.entry);

    // Expansion can execute compile-time commands in this program scope.
    ProgramScope program_scope;
    runtime_detail::ExecutionLock execution(runtime_detail::modules);
    FreshNames fresh_names;
    link_modules(active, LinkPhase::BeforeExpansion);
    if (compile_time)
    {
        // Command libraries expand bodies on demand as lowering reaches them.
        if (eval_overlay) expanded_overlay = expand(active, std::move(expanded_overlay), eval_document);
    }
    else
    {
        expand_modules(active, expanded_overlay);
        if (emission && emission->nominal_identities)
            version_nominal_types(overlay ? &expanded_overlay : nullptr);
        link_modules(active, LinkPhase::AfterExpansion);
        warm_command_cache();
    }

    if (module_exports)
    {
        inspect_exports(active, *module_exports);
        return {};
    }

    if (!compile_time) check_program(active, eval_overlay, bindings, eval_document, environment);
    if (eval_overlay && declarations) stage_eval_declarations(active, *declarations);

    collect_generic_bindings(active, eval_overlay);
    if (!compile_time)
    {
        prepare_integer_functions();
        use_space(active);
    }

    lower_entry(active, bindings, environment);
    lower_reachable_definitions();
    optimize_dispatch();
    finish_integer_functions();
    return module.str();
}
}
