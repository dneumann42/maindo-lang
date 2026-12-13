#include "lowering.hpp"

#include <iomanip>

namespace owl::lowering_detail
{
const Entry *Lowering::command_entry(const Space &space, const Node &form) const
{
    if (form.type != Node::Type::List || form.children.empty()) return nullptr;
    Scope scope;
    scope.space = &space;
    const auto &callee = form.children.front();
    const Entry *entry = nullptr;
    if (const auto name = symbol(callee); !name.empty()) entry = resolve(scope, name);
    else if (head(callee) == ".") entry = member(scope, callee, nullptr, true);
    return entry && entry->is_command() ? entry : nullptr;
}

Node Lowering::statement(const Space &space, Node node) const
{
    if (node.type != Node::Type::Symbol) return node;
    Node call{Node::Type::List, {}, {node}, node.offset};
    const auto *entry = command_entry(space, call);
    return entry && entry->definition->parameters.empty() ? call : node;
}

Node Lowering::expand(const Space &space, Node node, const std::shared_ptr<const SourceText> &document, unsigned depth)
{
    if (node.type != Node::Type::List || node.children.empty()) return node;
    const auto op = head(node);
    if (op == "quote" || is_command_declaration(op)) return node;
    if (const auto *entry = command_entry(space, node))
        return expand(space, run_command(*entry, node, document, depth), document, depth + 1);
    if (op == "do")
        for (std::size_t i = 1; i < node.children.size(); ++i)
            node.children[i] = statement(space, std::move(node.children[i]));
    for (auto &child : node.children) child = expand(space, std::move(child), document, depth);
    // owl.Core.name for a primitive becomes the plain name wherever no
    // definition here takes the name; locals never replace a primitive.
    if (core_member(node).empty()) return node;
    Scope scope;
    scope.space = &space;
    if (const auto name = core_primitive(scope, node.children.front()); !name.empty() && !resolve(scope, name))
    {
        const auto offset = node.children.front().offset;
        node.children.front() = Node{Node::Type::Symbol, std::string(name), {}, offset};
    }
    return node;
}

void Lowering::expand_top(const Space &space, Node form, const std::shared_ptr<const SourceText> &document,
                          std::vector<Node> &out, unsigned depth)
{
    form = statement(space, std::move(form));
    if (const auto *entry = command_entry(space, form); entry && !is_command_declaration(head(form)))
    {
        auto result = run_command(*entry, form, document, depth);
        if (head(result) == "do")
            for (std::size_t i = 1; i < result.children.size(); ++i)
                expand_top(space, std::move(result.children[i]), document, out, depth + 1);
        else
            expand_top(space, std::move(result), document, out, depth + 1);
        return;
    }
    out.push_back(expand(space, std::move(form), document, depth));
}

namespace
{
void check_type_declarations(const Node &node, const SourceText *document, bool top_level = true,
                             bool initializer = false)
{
    const auto op = head(node);
    if (op == "quote" || is_command_declaration(op)) return;
    const bool binding = (op == "$bind" || op == ":=") && node.children.size() == 3;
    const bool type_alias = binding && symbol(node.children[1]).starts_with("$type-") &&
                            head(node.children[2]) == "declare-type";
    if ((op == "declare-class" && !initializer) || (type_alias && !top_level))
    {
        const auto message = "class and type declarations belong at file scope";
        if (document)
            throw Diagnostic(message, source_trace(*document, node.offset, "expanding declarations"));
        throw std::runtime_error(message);
    }
    const bool declaration = top_level && binding &&
        symbol(node.children[1]).starts_with("$class-") && head(node.children[2]) == "declare-class";
    for (std::size_t i = 0; i < node.children.size(); ++i)
        check_type_declarations(node.children[i], document, false, declaration && i == 2);
}
}

Node Lowering::expand_program(const Space &space, const Node &program, const SourceText *document)
{
    const bool block = head(program) == "do";
    Node expanded{Node::Type::List, block ? program.lexeme : std::string{},
                  {block ? program.children.front() : Node{Node::Type::Symbol, "do", {}}}, program.offset};
    const auto source = document ? std::make_shared<const SourceText>(*document) : nullptr;
    if (block)
        for (std::size_t i = 1; i < program.children.size(); ++i)
            expand_top(space, program.children[i], source, expanded.children);
    else
        expand_top(space, program, source, expanded.children);
    for (std::size_t i = 1; i < expanded.children.size(); ++i)
        check_type_declarations(expanded.children[i], document);
    if (!block && expanded.children.size() == 2) return std::move(expanded.children[1]);
    return expanded;
}

void Lowering::locate(Node &node, std::uint32_t offset)
{
    if (node.offset == no_offset) node.offset = offset;
    for (auto &child : node.children) locate(child, offset);
}

Node Lowering::run_command(const Entry &entry, const Node &form, const std::shared_ptr<const SourceText> &document,
                           unsigned depth)
{
    Node result;
    const auto located = !document || document->name.empty() ? std::string{}
        : "  expanding " + entry.name + " (" + document->name + ':' +
          source_position(document->text, form.offset) + ")\n";
    try
    {
        expand_call(entry, form, document, depth, result);
    }
    catch (const Diagnostic &error)
    {
        if (located.empty()) throw;
        throw Diagnostic(error.what(), error.details + located, error.original);
    }
    catch (const std::exception &error)
    {
        if (located.empty()) throw;
        throw Diagnostic(error.what(), source_trace(*document, form.offset, "expanding " + entry.name),
                         std::current_exception());
    }
    return result;
}

void Lowering::expand_call(const Entry &entry, const Node &form, const std::shared_ptr<const SourceText> &document,
                           unsigned depth, Node &result)
{
    check(depth < 256, "command expansion nesting limit exceeded");
    const auto &parameters = entry.definition->parameters;
    const bool rest = !parameters.empty() && parameters.back().rest;
    const auto fixed = parameters.size() - (rest ? 1 : 0);
    const auto given = form.children.size() - 1;
    check(rest ? given >= fixed : given == fixed, "wrong argument count for command " + entry.name);
    std::vector<Object> arguments;
    for (std::size_t i = 0; i < fixed; ++i) arguments.emplace_back(form.children[i + 1], document);
    if (rest)
    {
        List extra;
        for (std::size_t i = fixed; i < given; ++i) extra.items.emplace_back(form.children[i + 1], document);
        arguments.emplace_back(std::move(extra));
    }
    const auto closure = command_closure(entry);
    try { result = syntax_node(invoke(closure, std::move(arguments))); }
    catch (const Raised &error) { throw std::runtime_error(error.what()); }
    locate(result, form.offset);
}

void Lowering::compile_time_calls(const Node &node, std::set<std::string_view> &names)
{
    if (node.type != Node::Type::List || head(node) == "quote") return;
    if (const auto name = head(node); !name.empty()) names.insert(name);
    for (const auto &child : node.children) compile_time_calls(child, names);
}

std::vector<const Entry *> Lowering::command_batch(const Entry &command)
{
    const auto &space = *command.space;
    std::map<const Entry *, unsigned> layers;
    std::set<const Entry *> visiting;
    const auto layer = [&](const auto &layer, const Entry &entry) -> unsigned {
        if (const auto known = layers.find(&entry); known != layers.end()) return known->second;
        check(visiting.insert(&entry).second,
              "command " + entry.name + " uses itself while compiling");
        std::set<std::string_view> names;
        std::set<const Entry *> scanned;
        std::vector<const Node *> bodies{entry.definition->body};
        while (!bodies.empty())
        {
            const auto *body = bodies.back();
            bodies.pop_back();
            std::set<std::string_view> called;
            compile_time_calls(*body, called);
            for (const auto name : called)
            {
                names.insert(name);
                // A command runs helpers from its own module while compiling,
                // so commands those helpers run wait in an earlier batch too.
                if (const auto *dep = own(space, name);
                    dep && dep != &entry && dep->definition && scanned.insert(dep).second)
                    bodies.push_back(dep->definition->body);
            }
        }
        unsigned result = 0;
        for (const auto name : names)
            if (const auto *other = own(space, name); other && other->is_command() && other != &entry)
                result = std::max(result, layer(layer, *other) + 1);
        visiting.erase(&entry);
        return layers[&entry] = result;
    };
    const auto wanted = layer(layer, command);
    std::vector<const Entry *> batch;
    for (const auto &[name, entry] : space.entries)
        if (entry.is_command() && !entry.native_id && !hidden(entry) && layer(layer, entry) == wanted) batch.push_back(&entry);
    return batch;
}

Object Lowering::command_closure(const Entry &entry)
{
    if (entry.native_id) return saved_eval_command(entry.native_id);
    if (const auto found = command_closures.find(&entry); found != command_closures.end())
        return found->second;
    check(!compiling_commands.contains(&entry),
          "command " + entry.name + " is needed while it is still being compiled");
    const auto batch = command_batch(entry);
    for (const auto *command : batch) compiling_commands.insert(command);
    struct Done
    {
        std::set<const Entry *> &compiling;
        const std::vector<const Entry *> &batch;
        ~Done() { for (const auto *command : batch) compiling.erase(command); }
    } done{compiling_commands, batch};

    const auto &space = *entry.space;
    Node list = list_form({});
    for (const auto *command : batch)
    {
        Node lambda{Node::Type::List, {}, {{Node::Type::Symbol, "lambda", {}}}};
        for (const auto &parameter : command->definition->parameters)
            lambda.children.push_back({Node::Type::Symbol, parameter.name, {}});
        lambda.children.push_back(*command->definition->body);
        list.children.push_back(std::move(lambda));
    }
    const Node overlay{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}, std::move(list)}};
    // A command library compiles the defining module and the command
    // dependencies. Eval may add commands absent from the module source.
    // The cache key includes these inputs so an existing library can be
    // reused without compilation.
    const bool builtin = builtin_library(space.source->library);
    std::optional<SourceModule> overlay_context;
    if (eval_overlay && &space == &spaces[source->entry] && !compile_time)
    {
        overlay_context = *space.source;
        auto &context = *overlay_context;
        std::erase_if(context.program.children, [](const Node &form) {
            return head(form) == "fun" || is_command_declaration(head(form));
        });
        const auto document = std::make_shared<const SourceText>(*eval_document);
        for (const auto &[name, definition] : space.entries)
            if (definition.definition)
            {
                context.program.children.push_back(*definition.form);
                if (definition.definition->document == eval_document)
                {
                    context.definition_sources.insert_or_assign(name, document);
                    context.native_declarations.erase(name);
                }
            }
    }
    std::vector<std::size_t> reached;
    if (!builtin)
    {
        auto names = named_modules(overlay, space.source->library);
        names.emplace(names.begin(), space.source->library, space.source->name);
        reached = reachable_modules(*source, std::move(names));
    }
    std::ostringstream description;
    description << compiler_identity() << '\n' << OWL_JIT_OBJECT_ABI << '\n'
                << builtin_identity() << '\n';
    for (const auto index : reached)
        if (const auto &module = source->modules[index]; !builtin_library(module.library))
            description << module.library << ':' << module.name << '\n' << module.source.text << '\n';
    if (overlay_context) encode(description, pack_library(SourceLibrary{{*overlay_context}, 0}));
    encode(description, overlay);
    // Reject recursive compilation of the same batch. Use a batch-specific
    // file name prefix so recompilation can replace the old file.
    std::string commands = space.key;
    for (const auto *command : batch) commands += ' ' + command->name;
    const auto key = stable_hash(commands) + '.' + stable_hash(description.str());
    static thread_local std::set<std::string> building;
    check(building.insert(key).second,
          "command " + entry.name + " is needed while it is still being compiled");
    struct Built
    {
        std::set<std::string> &building;
        const std::string &key;
        ~Built() { building.erase(key); }
    } built{building, key};
    const auto library = load_commands(key, [&] {
        // The module comes first among the modules it reaches.
        SourceLibrary context;
        if (builtin)
        {
            context.modules = builtin_modules();
            const auto found = std::ranges::find_if(context.modules, [&](const SourceModule &module) {
                return module.library == space.source->library && module.name == space.source->name;
            });
            context.entry = static_cast<std::size_t>(found - context.modules.begin());
        }
        for (const auto index : reached) context.modules.push_back(source->modules[index]);
        if (overlay_context) context.modules.at(context.entry) = *overlay_context;
        return Lowering(false, Mode::CommandLibrary).compile(context, {}, &overlay, &context.modules[context.entry].source);
    });
    const auto &closures = as<List>(library).items;
    check(closures.size() == batch.size(), "command library does not match its commands");
    for (std::size_t i = 0; i < batch.size(); ++i) command_closures.emplace(batch[i], closures[i]);
    return command_closures.at(&entry);
}

std::string Lowering::stable_hash(std::string_view text)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : text) hash = (hash ^ byte) * 1099511628211ull;
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash << '-' << std::dec << text.size();
    return out.str();
}

std::string_view Lowering::compiler_identity()
{
#ifdef OWL_SOURCE_HASH
    return OWL_SOURCE_HASH;
#else
    return "development";
#endif
}

const std::string &Lowering::builtin_identity()
{
    static const auto identity = [] {
        std::string text;
        for (const auto &module : builtin_modules()) text += module.source.name + '\n' + module.source.text;
        return stable_hash(text);
    }();
    return identity;
}

void Lowering::expand_modules(const Space &active, Node &overlay)
{
    // Expansion finishes before the final link, so declarations that
    // commands produce link like any others.
    std::vector<Node> expanded;
    expanded.reserve(spaces.size());
    for (const auto &space : spaces)
    {
        auto program = space.native && space.already_linked ? space.program
            : expand_program(space, space.program, &space.source->source);
        if (space.native && !space.already_linked && native_emission->expanded_modules)
            native_emission->expanded_modules->emplace(
                NativeEmission::ModuleKey{space.source->library, space.source->name}, program);
        expanded.push_back(std::move(program));
    }
    auto next_overlay = eval_overlay ? expand_program(active, *eval_overlay, eval_document) : Node{};
    if (in_module_overlay())
    {
        // The overlay's definitions replace the module's.
        const auto defined = [](const Node &form) -> std::string_view {
            const auto kind = head(form);
            if (form.children.size() < 3) return {};
            if (kind == "fun" || kind == "$bind" || kind == ":=" || is_command_declaration(kind))
                return symbol(form.children[1]);
            return {};
        };
        const auto registers_method = [](const Node &form) {
            if (form.type != Node::Type::List || form.children.empty()) return false;
            const auto &callee = form.children.front();
            const auto name = head(callee) == "." && callee.children.size() == 3
                ? symbol(callee.children[2]) : symbol(callee);
            return name == "register-typed-method" || name == "register-method";
        };
        auto &program = expanded.at(static_cast<std::size_t>(&active - spaces.data()));
        auto update = program;
        for (std::size_t i = 1; i < next_overlay.children.size(); ++i)
        {
            const auto &form = next_overlay.children[i];
            const auto name = defined(form);
            if (!name.empty()) overlay_definitions.emplace(name);
            if (name.empty() && !registers_method(form)) continue;
            // Later inputs check against the module's newest definitions.
            const auto existing = name.empty() ? update.children.end()
                : std::ranges::find_if(update.children, [&](const Node &other) { return defined(other) == name; });
            if (existing == update.children.end()) update.children.push_back(form);
            else *existing = form;
        }
        std::erase_if(program.children, [&](const Node &form) {
            return overlay_definitions.contains(defined(form));
        });
        if (native_emission->module_update) *native_emission->module_update = std::move(update);
    }
    linked.clear();
    for (std::size_t i = 0; i < spaces.size(); ++i)
    {
        auto &space = spaces[i];
        space.entries.clear();
        space.exports.clear();
        space.imports.clear();
        space.aliases.clear();
        space.foreign.clear();
        space.dependencies.clear();
        space.program = std::move(expanded[i]);
    }
    overlay = std::move(next_overlay);
}

void Lowering::warm_command_cache()
{
    if (const auto *prepare = std::getenv("OWL_PREPARE_COMMANDS"); prepare && *prepare == '1')
        for (const auto &space : spaces)
            if (builtin_library(space.source->library))
                for (const auto &[name, entry] : space.entries)
                    if (entry.is_command() && !hidden(entry)) command_closure(entry);
}
}
