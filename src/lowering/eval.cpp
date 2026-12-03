#include "lowering.hpp"

#include <atomic>

namespace maindo::lowering_detail
{
void Lowering::stage_eval_declarations(const Space &active, SourceDeclarations &declarations)
{
    const auto document = std::make_shared<const SourceText>(*eval_document);
    static std::atomic<std::uint64_t> next_native_id{1};
    for (const auto &form : eval_overlay->children)
        if (head(form) == "fun" || is_command_declaration(head(form)))
        {
            const auto name = symbol(form.children[1]);
            const auto id = next_native_id.fetch_add(1);
            if (is_command_declaration(head(form)))
                save_eval_command(id, command_closure(active.entries.at(std::string(name))));
            auto saved = form;
            if (head(form) == "fun" && !saved.children.back().annotation &&
                std::ranges::all_of(active.entries.at(std::string(name)).definition->parameters,
                                    [](const Parameter &parameter) { return bool(parameter.annotation); }))
                if (auto type = inferred_types.find(&form); type != inferred_types.end() &&
                    (type->second.name == "Function" || type->second.name == "Intersection"))
                {
                    // An intersection lists the declared signature last.
                    const auto &signature = type->second.name == "Function" ? type->second : type->second.subclass.back();
                    saved.children.back().annotation = std::make_shared<const Type>(signature.subclass.back());
                }
            declarations.emplace(name, SourceDeclaration{std::move(saved), document, id});
        }
    staged_declarations = &declarations;
    auto type_scope = std::make_shared<EvalTypeScope>();
    type_scope->globals = environment_types;
    if (native_emission) type_scope->native_context = native_emission->context;
    for (const auto &[name, entry] : active.entries)
        if (entry.definition && !entry.is_command())
        {
            if (const auto staged = declarations.find(name); staged != declarations.end())
                type_scope->functions.emplace(name, staged->second);
            else
                type_scope->functions.emplace(name, SourceDeclaration{*entry.form, {}, entry.native_id});
        }
    for (const auto &[name, declaration] : declarations)
        if (head(declaration.form) == "fun")
            save_eval_type_scope(declaration.native_id, type_scope);
}

const std::pair<Value, Value> &Lowering::eval_source()
{
    if (!packed_source)
    {
        auto context = *source;
        for (std::size_t i = 0; i < context.modules.size(); ++i)
            context.modules[i].program = spaces[i].program;
        if (eval_overlay)
        {
            auto &active = context.modules[context.entry];
            auto &program = active.program;
            if (head(program) != "do")
                program = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}}};
            std::erase_if(program.children, [](const Node &form)
            {
                return head(form) == "fun" || is_command_declaration(head(form));
            });
            std::map<const SourceText *, std::shared_ptr<const SourceText>> copied_documents;
            for (const auto &[name, entry] : spaces[context.entry].entries)
            {
                if (!entry.definition) continue;
                program.children.push_back(*entry.form);
                auto id = entry.native_id;
                if (!id && staged_declarations)
                    if (const auto staged = staged_declarations->find(name); staged != staged_declarations->end())
                        id = staged->second.native_id;
                if (id) active.native_declarations.insert_or_assign(name, id);
                else active.native_declarations.erase(name);
                const auto *document = entry.definition->document;
                if (!document || document == &source->modules[context.entry].source)
                {
                    active.definition_sources.erase(name);
                    continue;
                }
                auto &origin = active.definition_sources[name];
                if (origin.get() == document) continue;
                auto &copy = copied_documents[document];
                if (!copy) copy = std::make_shared<const SourceText>(*document);
                origin = copy;
            }
            for (const auto &form : eval_overlay->children)
                if (directive(head(form)) && head(form) != "export" && head(form) != "include")
                    program.children.push_back(form);
        }
        for (std::size_t i = source->modules.size(); i < spaces.size(); ++i)
            context.modules.push_back(*spaces[i].source);
        std::ostringstream out;
        encode(out, pack_library(context));
        auto text = out.str();
        packed_source.emplace(module.bytes(text), size(text.size()));
    }
    return *packed_source;
}
}
