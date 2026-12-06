#include "internal.hpp"

#include "../profile.hpp"
#include "../runtime.hpp"
#include "../runtime/state.hpp"

#include <sstream>

namespace maindo
{
namespace jit_detail
{
namespace
{
std::string eval_ir(const Object &value, const Bindings &bindings, const SourceLibrary *modules,
                    const Bindings *environment, SourceDeclarations *declarations)
{
    Node expression;
    auto document = value.syntax_source();
    if (auto *code = value.get_if<String>())
    {
        document = std::make_shared<const SourceText>(SourceText{"<eval>", code->text});
        expression = read_eval_syntax(*document, modules);
    }
    else if (value.get_if<Node>() || value.get_if<Symbol>() || value.get_if<List>())
    {
        try { expression = syntax_node(value); }
        catch (const std::runtime_error &error) { raise_eval_error("syntax-error", error); }
    }
    else
        throw std::logic_error("expected eval source");
    if (expression.type != Node::Type::List || expression.children.empty() ||
        expression.children[0].type != Node::Type::Symbol || expression.children[0].lexeme != "do")
        expression = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(expression)}};
    if (!document) document = std::make_shared<const SourceText>(generated_source(expression));
    if (modules)
        return compile_ir(*modules, true, bindings, &expression, document.get(), environment, declarations);
    SourceLibrary standalone{{SourceModule{"", "", std::move(expression), *document}}, 0};
    return compile_ir(standalone, true, bindings, nullptr, nullptr, environment);
}
}

std::string binding_name(const Object &key)
{
    if (auto *symbol = key.get_if<Symbol>()) return symbol->name;
    if (has_type(key, {"String", {}})) return string_bytes(key);
    throw std::runtime_error("environment keys must be symbols or strings");
}

Object eval_value(Object value, Bindings bindings, const char *library, std::size_t length,
                  std::size_t active, const Bindings *environment, Environment *scope)
{
    profile::Stage eval_stage("eval");
    if (!value.get_if<String>() && has_type(value, {"String", {}})) value = String{string_bytes(value)};
    const auto *source = value.get_if<String>();
    const bool syntax = value.get_if<Node>();
    if (!source && !syntax && !value.get_if<Symbol>() && !value.get_if<List>())
        return value;

    const auto saved = scope ? scope->declaration_snapshot() : nullptr;
    // The image cache is keyed by the address of the caller's packed library.
    if (library) runtime_detail::pin_running_image();
    const auto compile = [&] {
        profile::Stage stage("eval: compile");
        std::optional<SourceLibrary> modules;
        if (library)
        {
            std::istringstream input(std::string(library, length));
            modules = unpack_library(decode(input), active);
            auto &module = modules->modules.at(active);
            if (saved)
                for (const auto &[name, declaration] : *saved)
                {
                    const auto &[form, document, native_id] = declaration;
                    std::erase_if(module.program.children, [&](const Node &existing) {
                        if (existing.children.size() < 2 ||
                            existing.children[1].type != Node::Type::Symbol ||
                            existing.children[1].lexeme != name)
                            return false;
                        const auto &kind = existing.children.front().lexeme;
                        return kind == "fun" || is_command_declaration(kind) ||
                               kind == ":=" || kind == "$bind" || kind == "generic";
                    });
                    module.program.children.push_back(form);
                    module.definition_sources.insert_or_assign(name, document);
                    if (native_id) module.native_declarations.insert_or_assign(name, native_id);
                    else module.native_declarations.erase(name);
                }
        }
        SourceDeclarations additions;
        auto ir = eval_ir(value, bindings, modules ? &*modules : nullptr, environment,
                          scope ? &additions : nullptr);
        auto image = compile_eval_image(ir);
        image.declarations = std::move(additions);
        return image;
    };
    const auto run = [&](EvalCache::Image image) {
        profile::Stage stage("eval: run");
        auto additions = std::move(image.declarations);
        auto result = run_eval(std::move(image), bindings);
        if (scope) scope->publish_declarations(std::move(additions));
        return result;
    };
    try
    {
        if (library && (source || syntax) && !keep_eval_ir())
        {
            auto &cache = execution_eval_cache();
            if (!cache) cache = std::make_shared<EvalCache>();
            EvalCache::Key key;
            {
                profile::Stage key_stage("eval: cache key");
                key = EvalCache::Key{library, length, active, {}, syntax, {}, std::nullopt};
                key.declarations = saved;
                if (source) key.source = source->text;
                else
                {
                    // Node equality ignores offsets. Keep offsets and the source
                    // document in the key so cache hits preserve stack traces.
                    std::ostringstream output;
                    encode(output, value);
                    key.source = std::move(output).str();
                }
                // The program is checked against the types of the values it receives.
                for (const auto &[name, slot] : bindings)
                    key.bindings.push_back(name + " " + type_text(binding_type(slot)));
                if (environment)
                {
                    key.environment.emplace();
                    for (const auto &[name, slot] : *environment)
                        key.environment->push_back(name + " " + type_text(binding_type(slot)) +
                            (std::ranges::find(bindings, std::pair{name, slot}) == bindings.end() ? " local" : " imported"));
                }
            }
            return run(cache->get(std::move(key), compile));
        }
        return run(compile());
    }
    catch (const Raised &) { throw; }
    catch (const Fault &) { throw; }
    catch (const std::exception &error) { raise_eval_error("runtime-error", error); }
}
}

Object eval(const Node &expression) { return jit_detail::run_source_ir(compile_ir(expression)); }

Object eval_library(const SourceLibrary &library)
{
    return jit_detail::run_source_ir(compile_ir(library, true, {}));
}

Object eval(std::string_view source) { return jit_detail::run_source_ir(compile_source(source, "<input>")); }

Object eval(const Object &value) { return jit_detail::eval_value(value, {}); }
}
