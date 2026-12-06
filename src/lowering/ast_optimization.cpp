#include "lowering.hpp"

namespace maindo::lowering_detail
{
// Keep the original nodes for declaration identity, diagnostics and eval
// metadata. These edits describe the executable view consumed by lowering.
void Lowering::optimize_ast(const Node *overlay)
{
    const auto visit = [&](const auto &visit, const Node &node) -> void {
        const auto op = head(node);
        if (op == "quote" || is_command_declaration(op)) return;
        const auto &parts = node.children;
        if (op == "do")
            for (std::size_t i = 1; i + 1 < parts.size(); ++i)
                if (parts[i].type == Node::Type::String && !parts[i].annotation)
                    discarded_statements.insert(&parts[i]);
        if (op == "$if" && (parts.size() == 3 || parts.size() == 4) && !parts[1].annotation)
        {
            const auto name = symbol(parts[1]);
            if (name == "true" || name == "false")
                constant_conditions.emplace(&parts[1], name == "true");
        }
        for (const auto &part : parts) visit(visit, part);
    };
    for (const auto &space : spaces)
        if (!space.already_linked) visit(visit, space.program);
    if (overlay) visit(visit, *overlay);
}
}
