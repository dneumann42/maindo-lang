#include "lowering.hpp"
#include "../ffi.hpp"
#include "../profile.hpp"
#include "../runtime/state.hpp"

namespace owl::lowering_detail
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

    {
        profile::Stage stage("prepare modules");
        prepare_modules(library);
    }
    auto &active = spaces.at(library.entry);

    // Expansion can execute compile-time commands in this program scope.
    ProgramScope program_scope;
    runtime_detail::ExecutionLock execution(runtime_detail::modules);
    FreshNames fresh_names;
    {
        profile::Stage stage("link modules (before expansion)");
        link_modules(active, LinkPhase::BeforeExpansion);
    }
    if (compile_time)
    {
        // Command libraries expand bodies on demand as lowering reaches them.
        profile::Stage stage("expand overlay");
        if (eval_overlay)
        {
            const auto document = eval_document ? std::make_shared<const SourceText>(*eval_document) : nullptr;
            expanded_overlay = expand(active, std::move(expanded_overlay), document);
        }
    }
    else
    {
        {
            profile::Stage stage("expand modules");
            expand_modules(active, expanded_overlay);
        }
        {
            profile::Stage stage("version nominal types");
            if ((emission && emission->nominal_identities) || (!emission && live_mode()))
                version_nominal_types(overlay ? &expanded_overlay : nullptr);
        }
        {
            profile::Stage stage("link modules (after expansion)");
            link_modules(active, LinkPhase::AfterExpansion);
        }
        {
            profile::Stage stage("warm command cache");
            warm_command_cache();
        }
    }

    if (module_exports)
    {
        inspect_exports(active, *module_exports);
        return {};
    }

    if (!compile_time && restoring != Restoring::Nothing) record_environment_types(environment);
    else if (!compile_time)
    {
        profile::Stage stage("typecheck");
        check_program(active, eval_overlay, bindings, eval_document, environment);
    }
    if (eval_overlay && declarations) stage_eval_declarations(active, *declarations);

    if (!compile_time)
    {
        profile::Stage stage("optimize AST");
        optimize_ast(eval_overlay);
    }

    {
        profile::Stage stage("lower");
        collect_generic_bindings(active, eval_overlay);
        if (!compile_time)
        {
            prepare_integer_functions();
            use_space(active);
        }

        lower_entry(active, bindings, environment);
        // The active module is already linked, so compile only its replacements.
        if (in_module_overlay())
            for (const auto &name : overlay_definitions)
                if (const auto *entry = own(active, name); entry && entry->function)
                    procedure(*entry->function, *entry->definition, {}, name);
        lower_reachable_definitions();
        for (const auto &finish_call : pending_method_calls) finish_call();
        finish_integer_functions();
    }
    std::string ir;
    if (!compile_time && !native_emission)
    {
        std::set<std::string_view> libraries;
        for (const auto *space : pending_modules)
            for (const auto &form : space->program.children)
            {
                if (head(form) != "native-library") continue;
                at_form(&space->source->source, form, "native linkage", [&] {
                    const auto &parts = form.children;
                    check(parts.size() == 2 && parts[1].type == Node::Type::String &&
                          ffi::valid_library_name(parts[1].lexeme),
                          "native-library expects one literal library name, such as \"SDL3\"");
                    libraries.insert(parts[1].lexeme);
                });
            }
        for (const auto library : libraries)
        {
            ir += ffi::native_library_prefix;
            ir += library;
            ir += '\n';
        }
    }
    std::string result;
    {
        profile::Stage stage("render IR text");
        result = ir + module.str();
    }
    return result;
}
}
