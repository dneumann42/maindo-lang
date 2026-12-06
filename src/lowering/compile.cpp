#include "lowering.hpp"
#include "../profile.hpp"

namespace maindo
{
std::string ir_source_note(const SourceText *document, const Node &node)
{
    if (!document || node.offset == no_offset || node.offset >= document->text.size() ||
        node.offset < document->inspection_prefix || document->name.starts_with("<builtin>/")) return {};
    const auto source = std::string_view(document->text).substr(document->inspection_prefix);
    const auto offset = node.offset - document->inspection_prefix;
    auto note = document->name + ":" + source_position(source, offset) + "  " + syntax_text(node, true);
    for (auto &ch : note)
        if (ch == '\n' || ch == '\r' || ch == '\0') ch = ' ';
    return note;
}

using lowering_detail::Lowering;

std::string compile_ir(const Node &program, bool enable_eval)
{
    return compile_ir(program, enable_eval, {});
}

std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings)
{
    SourceLibrary library{{SourceModule{"", "", program}}, 0};
    auto &module = library.modules.front();
    module.source = generated_source(module.program);
    return compile_ir(library, enable_eval, bindings);
}

std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay, const SourceText *overlay_source,
                       const Bindings *environment, SourceDeclarations *declarations, const NativeEmission *emission)
{
    profile::Stage stage("compile frontend");
    return Lowering(enable_eval).compile(library, bindings, overlay, overlay_source, environment, declarations,
                                         emission);
}

List inspect_repl_module(const std::filesystem::path &root, std::string_view name)
{
    const auto library = load_repl_library(root, {"<module browser>", "use " + repl_module_argument(name) +
                                           " as browser-module\n"}, library_home());
    List exports;
    Lowering(false).compile(library, {}, nullptr, nullptr, nullptr, nullptr, nullptr, &exports);
    return exports;
}

std::string compile_source(std::string_view source, std::string_view filename, bool enable_eval)
{
    // Source without a file is still a program's entry module, so its
    // top-level definitions are module values like a file's.
    Node program;
    {
        profile::Stage stage("read entry module");
        program = Read(source, filename);
    }
    return compile_ir(SourceLibrary{{SourceModule{"@stdin", "Main", std::move(program),
                                                  {std::string(filename), std::string(source)}}}, 0},
                      enable_eval, {});
}

std::string compile_file(const std::filesystem::path &file, bool enable_eval)
{
    SourceLibrary library;
    {
        profile::Stage stage("load library");
        library = load_library(file, library_home());
    }
    return compile_ir(library, enable_eval, {});
}
}
