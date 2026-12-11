#include "lowering.hpp"

namespace maindo::lowering_detail
{
void Lowering::program_body(Function &function, const Space &space, const Node &program,
                            const Bindings &bindings, const SourceText *document,
                            const Bindings *environment, bool module_body)
{
    Code code{function, &function.add_block(), {}};
    Scope scope;
    scope.space = &space;
    scope.document = document;
    code.function_name = space.source && !space.source->name.empty()
        ? std::string_view(space.source->name) : "<program>";
    trace_enter(code, code.function_name, document);
    // Import eval environment bindings before executing the generated
    // program body.
    if (environment) scope.environment = runtime(code, "md_eval_env");
    for (std::size_t i = 0; i < bindings.size(); ++i)
    {
        const auto &[name, slot] = bindings[i];
        auto value = runtime(code, "md_import", {function.parameter(0), size(i)});
        scope.slots.emplace(name, value);
        if (environment && std::ranges::find(*environment, bindings[i]) != environment->end())
        {
            scope.environment_names.insert(name);
            effect(code, "md_track_eval_binding", {module.bytes(name), value});
        }
        else scope.imported_types.emplace(name, binding_type(slot, native_emission != nullptr));
    }
    // A command library never runs Base's top level: a command initializes
    // only the modules whose values it reads.
    if ((!space.initialize || &program == eval_overlay) && !compile_time) ensure(code, scope, *base);
    if (&code.function == native_entry && native_emission)
        for (const auto &candidate : spaces)
            if (!candidate.already_linked && candidate.initialize &&
                native_emission->modules.contains({candidate.source->library, candidate.source->name}))
                ensure(code, scope, candidate);
    // Publish definitions before the dependencies run, which may call back.
    if (module_body) define_live_functions(code, space);
    if (module_body && !compile_time) register_module_code(code, space);
    // An eval or in-module overlay publishes the functions it defines.
    if (&program == eval_overlay)
    {
        std::set<std::string, std::less<>> defined;
        for (const auto &[name, entry] : space.entries)
            if (entry.overlay) defined.insert(name);
        define_live_functions(code, space, &defined);
    }
    if (module_body)
        for (const auto *dependency : space.dependencies)
            ensure(code, scope, *dependency);
    if (&program == eval_overlay && staged_declarations)
        for (const auto &[name, declaration] : *staged_declarations)
            if (head(declaration.form) == "fun")
                effect(code, "md_save_eval_function",
                       {size(declaration.native_id), entry_value(code, scope, space.entries.at(name))});
    auto result = runtime(code, "md_empty_slot");
    auto &end = function.add_block();
    Target target{end, result, 0};
    scope.target = &target;
    const Node *result_form = &program;
    const auto value = head(program) == "do"
        ? sequence(code, scope, program.children, true, &result_form)
        : expression(code, scope, program);
    {
        Function::SourceScope source(function, native_emission && result_form
            ? ir_source_note(document, *result_form) : "");
        effect(code, "md_assign", {result, value});
    }
    cleanup(code, 0);
    code.block->jump(end);
    trace_leave(end);
    end.ret(result);
}

void Lowering::lower_entry(const Space &active, const Bindings &bindings, const Bindings *environment)
{
    const auto *overlay = eval_overlay;
    auto &entry = module.declare(native_emission ? native_emission->entry_symbol : "maindo_entry", ptr(), {ptr()});
    native_entry = &entry;
    if (active.initialize && !overlay)
    {
        Code code{entry, &entry.add_block(), {}};
        // A REPL in a project's program loads modules from the entry's directory.
        if (live_mode() && !native_emission && active.source->library.starts_with('@'))
            effect(code, "md_project_root",
                   {literal_bytes(std::filesystem::path(active.source->source.name).parent_path().string())});
        ensure(code, Scope{}, *base);
        code.block->ret(runtime(code, "md_start", {literal_bytes(active.storage_key), active.initialize->address()}));
    }
    else
    {
        program_body(entry, active, overlay ? *overlay : active.program, bindings,
                     overlay ? eval_document : &active.source->source, environment, !overlay);
    }
}

void Lowering::lower_reachable_definitions()
{
    // Lowering a body can queue more definitions, so drain both worklists together.
    for (std::size_t function = 0, space = 0;
         function < pending_functions.size() || space < pending_modules.size();)
    {
        if (function < pending_functions.size())
        {
            compile_function(*pending_functions[function++]);
            continue;
        }
        const auto &next_module = *pending_modules[space++];
        if (next_module.already_linked) continue;
        if (native_emission && native_emission->emitted_builtins && !next_module.native && next_module.initialize)
            native_emission->emitted_builtins->emplace(
                NativeEmission::ModuleKey{next_module.source->library, next_module.source->name}, next_module.linkage_key);
        if (!compile_time) compile_procedures(next_module);
        if (!next_module.initialize) continue;
        const auto &program = compile_time
            ? expanded_definitions.emplace_back(expand_program(next_module, next_module.program, &next_module.source->source))
            : next_module.program;
        program_body(*next_module.initialize, next_module, program, {}, &next_module.source->source, nullptr, true);
    }
}
}
