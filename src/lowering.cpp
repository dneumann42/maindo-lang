#include "eval_internal.hpp"

#include "compiler.hpp"
#include "runtime.hpp"
#include "reader.hpp"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace maindo
{
namespace
{
using llvm_ir::Block;
using llvm_ir::Function;
using llvm_ir::Value;
using IRType = llvm_ir::Type;

std::string_view symbol(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

std::string_view head(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol(node.children.front())
                                                                 : std::string_view{};
}

void check(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

struct Scope;
struct Space;
struct Target
{
    Block &block;
    Value result;
    std::size_t depth;
};

struct Static
{
    Object value;
    std::shared_ptr<const Scope> caller;
};

std::optional<std::vector<Object>> syntax_items(const Static &syntax)
{
    if (!syntax.caller) return {};
    if (const auto *list = syntax.value.get_if<List>()) return list->items;
    if (const auto *block = syntax.value.get_if<Node>(); block && head(*block) == "do")
        return std::vector<Object>(block->children.begin() + 1, block->children.end());
    return {};
}

struct Scope
{
    std::map<std::string, Value, std::less<>> slots;
    std::map<std::string, Static, std::less<>> syntax;
    Target *target = nullptr;
    bool command = false;
    const Space *space = nullptr;
};

struct Parameter
{
    std::string name;
    const Node *fallback = nullptr;
};

bool named_argument(const Node &node)
{
    return node.type == Node::Type::List && node.lexeme == "=" &&
           node.children.size() == 3 && head(node) == "=";
}

struct Definition
{
    const Node *body;
    std::vector<Parameter> parameters;
    const Space *space = nullptr;
};

struct Entry
{
    const Space *space;
    std::string name;
    const Node *form;
    std::optional<Definition> definition;
    Function *function = nullptr;

    bool is_command() const { return definition && !function; }
    bool is_value() const { return !definition; }
};

struct Space
{
    const SourceModule *source = nullptr;
    std::string key;
    std::map<std::string, Entry, std::less<>> entries;
    std::map<std::string, const Entry *, std::less<>> imports;
    std::map<std::string, const Space *, std::less<>> aliases;
    std::map<std::string, std::string, std::less<>> foreign;
    std::set<std::string, std::less<>> exports;
    std::vector<const Space *> dependencies;
    Function *initialize = nullptr;
};

struct Code
{
    Function &function;
    Block *block;
    std::vector<Value> locals;
    bool returned = false;
    Block *unwind = nullptr;
};

class Lowering
{
public:
    explicit Lowering(bool enable_eval) : eval_enabled(enable_eval) {}

    std::string compile(const SourceLibrary &library, const Bindings &bindings, const Node *overlay)
    {
        source = &library;
        eval_overlay = overlay;
        spaces.resize(library.modules.size());
        static constexpr unsigned char base_source[]{
#include "base.inc"
        };
        static const Node base = Read(std::string_view(
            reinterpret_cast<const char *>(base_source), sizeof(base_source)));
        prelude.key = "@prelude";
        prelude.initialize = &module.declare("maindo.init.prelude", ptr());
        register_definitions(prelude, base, false);
        for (std::size_t i = 0; i < spaces.size(); ++i)
        {
            auto &space = spaces[i];
            space.source = &library.modules[i];
            if (!space.source->name.empty())
            {
                space.key = space.source->library + ":" + space.source->name;
                space.initialize = &module.declare("maindo.init." + space.key, ptr());
            }
            register_definitions(space, space.source->program, false);
        }
        auto &active = spaces.at(library.entry);
        if (overlay) register_definitions(active, *overlay, true);
        for (auto &space : spaces) link(space);
        for (auto &space : spaces) link_directives(space, space.source->program);
        if (overlay) link_directives(active, *overlay);
        compile_procedures(prelude);
        program_body(*prelude.initialize, prelude, base, {});
        use_space(active);

        auto &entry = module.declare("maindo_entry", ptr(), {ptr()});
        if (active.initialize && !overlay)
        {
            Code code{entry, &entry.add_block(), {}};
            code.block->ret(runtime(code, "md_start", {module.bytes(active.key), active.initialize->address()}));
        }
        else
        {
            program_body(entry, active, overlay ? *overlay : active.source->program, bindings);
        }
        for (std::size_t i = 0; i < pending.size(); ++i)
        {
            const auto &space = *pending[i];
            compile_procedures(space);
            if (space.initialize)
                program_body(*space.initialize, space, space.source->program, {});
        }
        return module.str();
    }

private:
    static IRType ptr() { return IRType::pointer(); }
    static IRType i64() { return IRType::integer(64); }
    static Value size(std::size_t n) { return Value::unsigned_int(i64(), n); }
    static Value null() { return Value::null_pointer(); }

    void program_body(Function &function, const Space &space, const Node &program,
                      const Bindings &bindings)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        scope.space = &space;
        for (std::size_t i = 0; i < bindings.size(); ++i)
            scope.slots.emplace(bindings[i].first, runtime(code, "md_import", {function.parameter(0), size(i)}));
        if (space.source && &program == &space.source->program)
            for (const auto *dependency : space.dependencies)
                ensure(code, scope, *dependency);
        auto result = constant(code, Nothing{});
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, program, head(program) == "do");
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        code.block->jump(end);
        end.ret(result);
    }

    static bool directive(std::string_view name)
    {
        return name == "export" || name == "use" || name == "import" || name == "require";
    }

    void register_definitions(Space &space, const Node &program, bool overlay)
    {
        if (head(program) != "do") return;
        std::set<std::string, std::less<>> seen;
        for (const auto &form : program.children)
        {
            const auto kind = head(form);
            const bool procedure = kind == "command" || kind == "fun";
            const bool value = kind == ":=" && !space.key.empty() && !overlay;
            if (!procedure && !value) continue;
            const auto &parts = form.children;
            check(parts.size() >= 3 && !symbol(parts[1]).empty(), "invalid module definition");
            std::string name(symbol(parts[1]));
            auto existing = space.entries.find(name);
            if (value && existing != space.entries.end() && existing->second.is_value()) continue;
            check(seen.insert(name).second && (overlay || existing == space.entries.end()),
                  "duplicate definition: " + name);
            Entry entry{&space, name, &form, {}, nullptr};
            if (procedure)
            {
                entry.definition = define(parts, 2, kind == "fun");
                entry.definition->space = &space;
                if (kind == "fun")
                {
                    auto linkage = &space == &prelude || space.key.empty() ? name : space.key + "." + name;
                    if (&space != &prelude && space.key.empty() && own(prelude, name))
                        linkage = "main." + linkage;
                    entry.function = &module.declare("maindo.fun." + linkage, ptr(), {ptr(), ptr()});
                }
            }
            space.entries.insert_or_assign(name, std::move(entry));
        }
    }

    void compile_procedures(const Space &space)
    {
        for (const auto &[name, entry] : space.entries)
            if (entry.function)
                procedure(*entry.function, *entry.definition, {});
    }

    const Entry *own(const Space &space, std::string_view name) const
    {
        auto it = space.entries.find(name);
        return it == space.entries.end() ? nullptr : &it->second;
    }

    const Entry *resolve(const Scope &scope, std::string_view name) const
    {
        if (name.empty() || scope.slots.contains(name) || scope.syntax.contains(name)) return nullptr;
        if (scope.space)
        {
            if (auto *entry = own(*scope.space, name)) return entry;
            if (auto it = scope.space->imports.find(name); it != scope.space->imports.end()) return it->second;
        }
        return own(prelude, name);
    }

    const Space *find_module(std::string_view library, std::string_view name) const
    {
        const auto canonical = capital_name(name);
        for (const auto &space : spaces)
            if (space.source->library == library && space.source->name == canonical) return &space;
        return nullptr;
    }

    std::string_view foreign(const Scope &scope, const Node &node) const
    {
        if (!scope.space || scope.slots.contains(symbol(node)) || scope.syntax.contains(symbol(node)) ||
            own(*scope.space, symbol(node)) || scope.space->imports.contains(symbol(node)))
            return {};
        auto it = scope.space->foreign.find(symbol(node));
        return it == scope.space->foreign.end() ? std::string_view{} : it->second;
    }

    const Space *module_ref(const Scope &scope, const Node &node) const
    {
        if (!scope.space) return nullptr;
        if (head(node) == "." && node.children.size() == 3)
        {
            auto library = foreign(scope, node.children[1]);
            if (!library.empty())
            {
                auto *result = find_module(library, symbol(node.children[2]));
                check(result, "unknown module " + std::string(library) + "." + node.children[2].lexeme);
                return result;
            }
            return nullptr;
        }
        auto name = symbol(node);
        if (name.empty() || scope.slots.contains(name) || scope.syntax.contains(name) || own(*scope.space, name) || scope.space->imports.contains(name))
            return nullptr;
        if (auto it = scope.space->aliases.find(name); it != scope.space->aliases.end()) return it->second;
        return find_module(scope.space->source ? scope.space->source->library : "", name);
    }

    const Entry *member(const Scope &scope, const Node &node) const
    {
        if (head(node) != "." || node.children.size() != 3) return nullptr;
        auto *space = module_ref(scope, node.children[1]);
        if (!space) return nullptr;
        auto name = symbol(node.children[2]);
        check(space->exports.contains(name), "module " + space->key + " does not export " + std::string(name));
        return own(*space, name);
    }

    static std::string_view name_of(const Node &node)
    {
        return node.type == Node::Type::String ? std::string_view(node.lexeme) : symbol(node);
    }

    void link(Space &space)
    {
        bool explicit_exports = false;
        for (const auto &form : space.source->program.children)
        {
            if (head(form) != "export") continue;
            const auto &parts = form.children;
            check(parts.size() == 2 && head(parts[1]) == "list", "export expects a list of names");
            explicit_exports = true;
            for (std::size_t i = 1; i < parts[1].children.size(); ++i)
            {
                auto name = symbol(parts[1].children[i]);
                check(own(space, name), "cannot export undefined name " + std::string(name));
                space.exports.emplace(name);
            }
        }
        if (!explicit_exports)
            for (const auto &[name, entry] : space.entries) space.exports.insert(name);
    }

    void link_directives(Space &space, const Node &program)
    {
        for (const auto &form : program.children)
        {
            if (head(form) != "require") continue;
            const auto &p = form.children;
            check(p.size() == 2 || (p.size() == 4 && symbol(p[2]) == "as"), "invalid require");
            auto library = name_of(p[1]);
            auto alias = p.size() == 4 ? symbol(p[3]) : library;
            check(!alias.empty(), "require expects a library name and a symbol alias");
            bool found = false;
            for (const auto &target : spaces)
                if (target.source->library == library) found = true;
            check(found, "unknown library " + std::string(library));
            auto [it, inserted] = space.foreign.try_emplace(std::string(alias), library);
            check(inserted || it->second == library, "conflicting library alias " + std::string(alias));
        }
        for (const auto &form : program.children)
        {
            const auto kind = head(form);
            if (kind != "use" && kind != "import") continue;
            const auto &p = form.children;
            check(p.size() == 2 || p.size() == 4, "invalid " + std::string(kind));
            const Space *target = nullptr;
            if (head(p[1]) == "." && p[1].children.size() == 3)
            {
                const auto &qualified = p[1].children;
                auto alias = space.foreign.find(symbol(qualified[1]));
                if (alias != space.foreign.end())
                    target = find_module(alias->second, symbol(qualified[2]));
            }
            else target = find_module(space.source->library, name_of(p[1]));
            check(target, "unknown module " + syntax_text(p[1]));
            if (std::find(space.dependencies.begin(), space.dependencies.end(), target) == space.dependencies.end())
                space.dependencies.push_back(target);
            const auto option = p.size() == 4 ? symbol(p[2]) : std::string_view{};
            check(p.size() == 2 || option == "as" || (kind == "use" && option == "import"),
                  "invalid " + std::string(kind) + " option");
            if (kind == "use" || option == "as")
            {
                auto alias = p[1].type == Node::Type::List ? symbol(p[1].children.back()) : name_of(p[1]);
                if (option == "as") alias = symbol(p[3]);
                check(!alias.empty(), "module alias must be a symbol");
                auto [it, inserted] = space.aliases.try_emplace(std::string(alias), target);
                check(inserted || it->second == target, "conflicting module alias " + std::string(alias));
            }
            auto import = [&](std::string_view name)
            {
                check(target->exports.contains(name), "module " + target->key + " does not export " + std::string(name));
                auto *entry = own(*target, name);
                auto [it, inserted] = space.imports.try_emplace(std::string(name), entry);
                check(inserted || it->second == entry || own(space, name), "ambiguous import of " + std::string(name));
            };
            if (kind == "import" && option.empty())
                for (const auto &name : target->exports) import(name);
            if (option == "import")
            {
                check(head(p[3]) == "list", "selective import expects a list");
                for (std::size_t i = 1; i < p[3].children.size(); ++i) import(symbol(p[3].children[i]));
            }
        }
    }

    static Definition define(const std::vector<Node> &parts, std::size_t first,
                             bool allow_defaults = true)
    {
        check(parts.size() > first, "missing procedure body");
        Definition result{&parts.back(), {}};
        for (std::size_t i = first; i + 1 < parts.size(); ++i)
        {
            const auto &parameter = parts[i];
            const bool optional = named_argument(parameter);
            check(!optional || allow_defaults, "command parameters cannot have defaults");
            auto name = symbol(optional ? parameter.children[1] : parameter);
            check(!name.empty(), "parameter must be a symbol");
            for (const auto &previous : result.parameters)
                check(previous.name != name, "duplicate parameter");
            result.parameters.push_back({std::string(name), optional ? &parameter.children[2] : nullptr});
        }
        return result;
    }

    std::optional<Value> call(Code &code, const Function &function, const std::vector<Value> &args)
    {
        if (!code.unwind) return code.block->call(function, args);
        auto &next = code.function.add_block();
        auto result = code.block->invoke(function, args, next, *code.unwind);
        code.block = &next;
        return result;
    }

    std::optional<Value> call(Code &code, std::string_view name, IRType type, std::vector<Value> args)
    {
        std::vector<IRType> types;
        for (const auto &arg : args) types.push_back(arg.type());
        return call(code, module.declare(name, type, std::move(types)), args);
    }

    Value runtime(Code &code, std::string_view name, std::vector<Value> args = {})
    {
        return *call(code, name, ptr(), std::move(args));
    }

    void effect(Code &code, std::string_view name, std::vector<Value> args)
    {
        call(code, name, IRType::void_type(), std::move(args));
    }

    Value boolean(Code &code, Value value)
    {
        return *call(code, "md_truth", IRType::integer(1), {value});
    }

    Value constant(Code &code, const Object &value)
    {
        std::ostringstream out;
        encode(out, value);
        auto text = out.str();
        return runtime(code, "md_const", {module.bytes(text), size(text.size())});
    }

    void cleanup(Code &code, std::size_t depth)
    {
        for (std::size_t i = code.locals.size(); i > depth; --i)
            effect(code, "md_drop", {code.locals[i - 1]});
    }

    bool stage_statement(Scope &scope, const Node &node)
    {
        if (!scope.command) return false;
        const auto op = head(node);
        const auto &parts = node.children;
        if (op == ":=" && parts.size() == 3)
        {
            auto name = symbol(parts[1]);
            if (name.empty() || scope.slots.contains(name)) return false;
            if (auto known = stage(scope, parts[2]); known && known->caller)
            {
                scope.syntax.insert_or_assign(std::string(name), std::move(*known));
                return true;
            }
        }
        return false;
    }

    Value sequence(Code &code, Scope scope, const std::vector<Node> &parts, bool top)
    {
        auto depth = code.locals.size();
        auto result = constant(code, Nothing{});
        for (std::size_t i = 1; i < parts.size() && !code.returned; ++i)
        {
            if (top && (head(parts[i]) == "command" || head(parts[i]) == "fun" || directive(head(parts[i])))) continue;
            if (stage_statement(scope, parts[i]))
            {
                if (i + 1 == parts.size())
                {
                    effect(code, "md_drop", {result});
                    result = constant(code, Nothing{});
                }
                continue;
            }
            effect(code, "md_drop", {result});
            result = expression(code, scope, parts[i], top && head(parts[i]) == ":=");
        }
        cleanup(code, depth);
        code.locals.resize(depth, null());
        return result;
    }

    std::optional<Static> stage(const Scope &scope, const Node &node, unsigned fuel = 32)
    {
        if (fuel == 0) return {};
        --fuel;
        if (scope.slots.contains(symbol(node))) return {};
        if (auto it = scope.syntax.find(symbol(node)); it != scope.syntax.end()) return it->second;
        const auto &parts = node.children;
        const auto op = head(node);
        if (node.type == Node::Type::Number)
        {
            std::string_view text = node.lexeme;
            if (text.starts_with('+')) text.remove_prefix(1);
            double value;
            auto end = text.data() + text.size();
            const auto result = std::from_chars(text.data(), end, value);
            check(result.ec == std::errc{} && result.ptr == end, "invalid number literal");
            return Static{Number{value}, {}};
        }
        if (node.type == Node::Type::String) return Static{String{node.lexeme}, {}};
        if (symbol(node) == "nothing") return Static{Nothing{}, {}};
        if (symbol(node) == "true" || symbol(node) == "false")
            return Static{Boolean{symbol(node) == "true"}, {}};
        if (op == "quote" && parts.size() == 2)
            return Static{parts[1], scope.command ? std::make_shared<const Scope>(scope) : nullptr};
        if (op == "length" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value) return Static{builtin(op, {value->value}), {}};
        }
        if ((op == "[]" || op == "=") && parts.size() == 3)
        {
            auto lhs = stage(scope, parts[1], fuel);
            auto rhs = stage(scope, parts[2], fuel);
            if (!lhs || !rhs) return {};
            if (op == "=" && (lhs->value.get_if<Node>() || rhs->value.get_if<Node>()))
                return Static{Boolean{lhs->value == rhs->value}, {}};
            return Static{builtin(op, {lhs->value, rhs->value}), lhs->caller};
        }
        if (op == "eval" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value && value->caller)
            {
                if (auto *syntax = value->value.get_if<Node>())
                    return stage(*value->caller, *syntax, fuel);
            }
            return {};
        }
        if (parts.empty()) return {};
        auto *entry = op.empty() ? member(scope, parts.front()) : resolve(scope, op);
        if (!entry || !entry->definition ||
            (entry->space != scope.space && entry->space != &prelude))
            return {};
        const auto &definition = *entry->definition;
        Scope local;
        local.space = definition.space;
        if (entry->is_command())
        {
            if (!bind_syntax_arguments(local, scope, definition, parts)) return {};
        }
        else
        {
            std::vector<std::string_view> names, labels;
            for (const auto &parameter : definition.parameters) names.push_back(parameter.name);
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                const auto &argument = parts[i];
                if (!named_argument(argument))
                {
                    labels.emplace_back();
                    continue;
                }
                const auto name = symbol(argument.children[1]);
                if (name.empty()) return {};
                labels.push_back(name);
            }
            std::vector<std::optional<std::size_t>> bound;
            try { bound = bind_arguments(names, labels); }
            catch (const std::runtime_error &) { return {}; }

            std::vector<Static> values;
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                auto value = stage(scope, labels[i - 1].empty() ? parts[i] : parts[i].children[2], fuel);
                if (!value) return {};
                values.push_back(std::move(*value));
            }
            for (std::size_t i = 0; i < bound.size(); ++i)
            {
                const auto &parameter = definition.parameters[i];
                if (bound[i])
                    local.syntax.emplace(parameter.name, std::move(values[*bound[i]]));
                else
                {
                    if (!parameter.fallback) return {};
                    auto value = stage(local, *parameter.fallback, fuel);
                    if (!value) return {};
                    local.syntax.emplace(parameter.name, std::move(*value));
                }
            }
        }
        if (auto folded = stage_block(local, *definition.body, fuel)) return folded->value;
        return {};
    }

    static bool bind_syntax_arguments(Scope &scope, const Scope &caller,
                                      const Definition &definition, const std::vector<Node> &parts)
    {
        auto context = std::make_shared<const Scope>(caller);
        scope.command = true;
        if (definition.parameters.size() == 1)
        {
            List args;
            for (std::size_t i = 1; i < parts.size(); ++i) args.items.emplace_back(parts[i]);
            scope.syntax.emplace(definition.parameters.front().name, Static{std::move(args), context});
        }
        else
        {
            if (parts.size() != definition.parameters.size() + 1) return false;
            for (std::size_t i = 0; i < definition.parameters.size(); ++i)
                scope.syntax.emplace(definition.parameters[i].name, Static{parts[i + 1], context});
        }
        return true;
    }

    struct Folded
    {
        Static value;
        bool returned = false;
    };

    std::optional<Folded> stage_block(Scope &scope, const Node &node, unsigned fuel)
    {
        if (fuel == 0) return {};
        --fuel;
        const auto op = head(node);
        const auto &parts = node.children;
        const Folded nothing{Static{Nothing{}, {}}};
        if (op == "do")
        {
            std::optional<Folded> result = nothing;
            for (std::size_t i = 1; i < parts.size(); ++i)
            {
                result = stage_block(scope, parts[i], fuel);
                if (!result || result->returned) break;
            }
            return result;
        }
        if (op == ":=" && parts.size() == 3 && !symbol(parts[1]).empty())
        {
            auto value = stage(scope, parts[2], fuel);
            if (!value) return {};
            scope.syntax.insert_or_assign(std::string(symbol(parts[1])), std::move(*value));
            return nothing;
        }
        if (op == "return" && parts.size() == 2)
        {
            auto value = stage(scope, parts[1], fuel);
            if (value) return Folded{std::move(*value), true};
            return {};
        }
        if (op == "when" && parts.size() == 3)
        {
            auto condition = stage(scope, parts[1], fuel);
            if (!condition) return {};
            if (!truth(condition->value)) return nothing;
            auto branch = scope;
            auto result = stage_block(branch, parts[2], fuel);
            for (auto &[name, value] : scope.syntax)
                value = branch.syntax.at(name);
            return result;
        }
        if (op == "each-syntax" && parts.size() == 4 && !symbol(parts[2]).empty())
        {
            auto value = stage(scope, parts[1], fuel);
            auto items = value ? syntax_items(*value) : std::nullopt;
            if (!items) return {};
            const std::string name(symbol(parts[2]));
            for (const auto &item : *items)
            {
                auto iteration = scope;
                iteration.syntax.insert_or_assign(name, Static{item, value->caller});
                auto result = stage_block(iteration, parts[3], fuel);
                if (!result || result->returned) return result;
                for (auto &[key, binding] : scope.syntax)
                    if (key != name) binding = iteration.syntax.at(key);
            }
            return nothing;
        }
        if (auto value = stage(scope, node, fuel)) return Folded{std::move(*value)};
        return {};
    }

    Value when(Code &code, Scope scope, const Node &condition, const Node &body)
    {
        if (scope.command)
        {
            if (auto known = stage(scope, condition))
            {
                if (!truth(known->value)) return constant(code, Nothing{});
                auto depth = code.locals.size();
                auto value = expression(code, scope, body);
                cleanup(code, depth);
                code.locals.resize(depth, null());
                return value;
            }
        }
        auto result = constant(code, Nothing{});
        auto &yes = code.function.add_block();
        auto &end = code.function.add_block();
        auto test = expression(code, scope, condition);
        const bool condition_returned = code.returned;
        auto truthy = boolean(code, test);
        code.block->branch(truthy, yes, end);
        code.block = &yes;
        auto depth = code.locals.size();
        auto value = expression(code, scope, body);
        effect(code, "md_assign", {result, value});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = condition_returned;
        return result;
    }

    Value catch_raised(Code &code, const Scope &scope, const std::vector<Node> &parts)
    {
        const auto body = stage(scope, parts[1]);
        const auto binding = stage(scope, parts[2]);
        const auto handler = stage(scope, parts[3]);
        const auto *body_node = body ? body->value.get_if<Node>() : nullptr;
        const auto *binding_node = binding ? binding->value.get_if<Node>() : nullptr;
        const auto *handler_node = handler ? handler->value.get_if<Node>() : nullptr;
        check(body_node && body->caller && handler_node && handler->caller,
              "catch-raised requires caller syntax");
        check(binding_node && !symbol(*binding_node).empty(), "catch binding must be a symbol");

        auto result = constant(code, Nothing{});
        auto &caught = code.function.add_block();
        auto &end = code.function.add_block();
        code.function.set_personality(module.declare("__gxx_personality_v0", IRType::integer(32), {}, true));
        auto *outer = std::exchange(code.unwind, &caught);
        const bool entered_returned = code.returned;
        const auto depth = code.locals.size();
        auto body_scope = *body->caller;
        auto value = expression(code, body_scope, *body_node);
        code.unwind = outer;
        effect(code, "md_assign", {result, value});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        const bool body_returned = code.returned;

        code.block = &caught;
        code.returned = entered_returned;
        auto error = runtime(code, "md_catch", {caught.caught_exception(), result});
        code.locals.push_back(error);
        auto handler_scope = *handler->caller;
        const std::string name(symbol(*binding_node));
        handler_scope.syntax.erase(name);
        handler_scope.slots.insert_or_assign(name, error);
        auto recovery = expression(code, handler_scope, *handler_node);
        effect(code, "md_assign", {result, recovery});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = body_returned && code.returned;
        return result;
    }

    Value expand(Code &code, const Scope &caller, const Definition &definition,
                 const std::vector<Node> &parts)
    {
        check(expansion_depth < 128, "command expansion nesting limit exceeded");
        ++expansion_depth;
        const bool entered_unreachable = code.returned;
        Scope scope;
        scope.space = definition.space;
        check(bind_syntax_arguments(scope, caller, definition, parts), "wrong command argument count");
        auto result = constant(code, Nothing{});
        auto &end = code.function.add_block();
        auto depth = code.locals.size();
        Target target{end, result, depth};
        scope.target = &target;
        auto value = expression(code, scope, *definition.body);
        effect(code, "md_assign", {result, value});
        cleanup(code, depth);
        code.locals.resize(depth, null());
        code.block->jump(end);
        code.block = &end;
        code.returned = entered_unreachable;
        --expansion_depth;
        return result;
    }

    void procedure(Function &function, const Definition &definition, const std::vector<std::string> &captures)
    {
        Code code{function, &function.add_block(), {}};
        Scope scope;
        scope.space = definition.space;
        auto args = function.parameter(0);
        List signature;
        for (const auto &parameter : definition.parameters)
        {
            if (parameter.fallback) signature.items.emplace_back(String{parameter.name});
            else signature.items.emplace_back(Symbol{parameter.name});
        }
        effect(code, "md_bind_arguments", {args, constant(code, signature)});
        for (std::size_t i = 0; i < captures.size(); ++i)
        {
            auto slot = runtime(code, "md_pop", {function.parameter(1), size(i)});
            scope.slots.emplace(captures[i], slot);
            code.locals.push_back(slot);
        }
        for (std::size_t i = 0; i < definition.parameters.size(); ++i)
        {
            const auto &parameter = definition.parameters[i];
            auto slot = runtime(code, "md_pop_argument", {args, size(i)});
            if (parameter.fallback)
            {
                auto storage = code.block->stack_slot(ptr());
                code.block->store(slot, storage);
                auto &use_default = function.add_block();
                auto &ready = function.add_block();
                auto missing = code.block->compare(llvm_ir::IntPredicate::Eq, slot, null());
                code.block->branch(missing, use_default, ready);
                code.block = &use_default;
                auto default_scope = scope;
                const auto depth = code.locals.size();
                auto value = expression(code, default_scope, *parameter.fallback);
                code.block->store(value, storage);
                cleanup(code, depth);
                code.locals.resize(depth, null());
                code.block->jump(ready);
                code.block = &ready;
                slot = ready.load(storage);
            }
            scope.slots.insert_or_assign(parameter.name, slot);
            code.locals.push_back(slot);
        }
        effect(code, "md_drop", {args});
        if (!captures.empty()) effect(code, "md_drop", {function.parameter(1)});
        auto result = constant(code, Nothing{});
        auto &end = function.add_block();
        Target target{end, result, 0};
        scope.target = &target;
        auto value = expression(code, scope, *definition.body);
        effect(code, "md_assign", {result, value});
        cleanup(code, 0);
        code.block->jump(end);
        end.ret(result);
    }

    static bool mentions(const Node &node, std::string_view name)
    {
        if (symbol(node) == name) return true;
        if (head(node) == "quote") return false;
        for (const auto &child : node.children)
            if (mentions(child, name)) return true;
        return false;
    }

    Value closure(Code &code, const Scope &scope, const Definition &definition)
    {
        std::vector<std::string> names;
        for (const auto &[name, slot] : scope.slots)
        {
            bool used_in_default = false;
            bool shadowed = false;
            for (const auto &parameter : definition.parameters)
            {
                if (parameter.fallback && mentions(*parameter.fallback, name))
                    used_in_default = true;
                if (parameter.name == name)
                {
                    shadowed = true;
                    break;
                }
            }
            if (used_in_default || (!shadowed && mentions(*definition.body, name)))
                names.push_back(name);
        }
        auto &function = module.declare("maindo.lambda." + std::to_string(next_lambda++), ptr(), {ptr(), ptr()});
        auto local = definition;
        local.space = scope.space;
        procedure(function, local, names);
        auto captures = names.empty() ? null() : runtime(code, "md_args");
        for (const auto &name : names)
            effect(code, "md_push", {captures, runtime(code, "md_copy", {scope.slots.at(name)})});
        return runtime(code, "md_closure", {function.address(), captures});
    }

    Value eval_source(Code &code)
    {
        if (!packed_source)
        {
            auto context = *source;
            if (eval_overlay)
            {
                auto &program = context.modules[context.entry].program;
                if (head(program) != "do")
                    program = Node{Node::Type::List, {}, {{Node::Type::Symbol, "do", {}}}};
                std::erase_if(program.children, [](const Node &form)
                {
                    return head(form) == "fun" || head(form) == "command";
                });
                for (const auto &[name, entry] : spaces[context.entry].entries)
                    if (entry.definition) program.children.push_back(*entry.form);
                for (const auto &form : eval_overlay->children)
                    if (directive(head(form)) && head(form) != "export")
                        program.children.push_back(form);
            }
            std::ostringstream out;
            encode(out, pack_library(context));
            auto text = out.str();
            packed_source.emplace(module.bytes(text), size(text.size()));
        }
        return runtime(code, "md_const", {packed_source->first, packed_source->second});
    }

    void use_space(const Space &space)
    {
        if (space.source && used.insert(&space).second)
            pending.push_back(&space);
    }

    void ensure(Code &code, const Scope &scope, const Space &space)
    {
        use_space(space);
        if (space.initialize && scope.space != &space)
            effect(code, "md_initialize", {module.bytes(space.key), space.initialize->address()});
    }

    Value global_slot(Code &code, const Scope &scope, const Entry &entry)
    {
        ensure(code, scope, *entry.space);
        return runtime(code, "md_global", {module.bytes(entry.space->key + "." + entry.name)});
    }

    Value entry_value(Code &code, const Scope &scope, const Entry &entry)
    {
        if (entry.is_value())
            return runtime(code, "md_copy", {global_slot(code, scope, entry)});
        if (entry.is_command())
            return constant(code, *entry.form);
        ensure(code, scope, *entry.space);
        return runtime(code, "md_closure", {entry.function->address(), null()});
    }

    Value module_value(Code &code, const Scope &scope, const Space &space)
    {
        ensure(code, scope, space);
        auto args = runtime(code, "md_args");
        for (const auto &name : space.exports)
        {
            effect(code, "md_push", {args, constant(code, Symbol{name})});
            effect(code, "md_push", {args, entry_value(code, scope, *own(space, name))});
        }
        return runtime(code, "md_namespace", {args});
    }

    Value library_value(Code &code, const Scope &scope, std::string_view name)
    {
        auto args = runtime(code, "md_args");
        for (const auto &space : spaces)
        {
            if (space.source->library != name) continue;
            effect(code, "md_push", {args, constant(code, Symbol{space.source->name})});
            effect(code, "md_push", {args, module_value(code, scope, space)});
        }
        return runtime(code, "md_namespace", {args});
    }

    void push_arguments(Code &code, Scope &scope, Value args, const std::vector<Node> &parts)
    {
        for (std::size_t i = 1; i < parts.size(); ++i)
        {
            const auto &argument = parts[i];
            if (named_argument(argument))
            {
                const auto name = symbol(argument.children[1]);
                check(!name.empty(), "named argument requires a symbol");
                auto value = expression(code, scope, argument.children[2]);
                effect(code, "md_push_named", {args, module.bytes(name), value});
            }
            else
                effect(code, "md_push", {args, expression(code, scope, argument)});
        }
    }

    Value expression(Code &code, Scope &scope, const Node &node, bool top = false)
    {
        if (node.type != Node::Type::List)
        {
            auto name = symbol(node);
            if (auto slot = scope.slots.find(name); slot != scope.slots.end())
                return runtime(code, "md_copy", {slot->second});
            if (auto known = stage(scope, node)) return constant(code, known->value);
            if (auto *entry = resolve(scope, name)) return entry_value(code, scope, *entry);
            if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
            if (auto library = foreign(scope, node); !library.empty()) return library_value(code, scope, library);
            throw std::runtime_error("unknown name: " + node.lexeme);
        }

        const auto &p = node.children;
        const auto op = head(node);
        const auto count = p.empty() ? 0 : p.size() - 1;
        auto arity = [&](std::size_t n) { check(count == n, "wrong argument count for " + std::string(op)); };
        if (p.empty()) return constant(code, List{});
        if (op == "do") return sequence(code, scope, p, top);
        if (directive(op)) throw std::runtime_error("module directives belong at file scope");
        if (auto *space = module_ref(scope, node)) return module_value(code, scope, *space);
        if (auto *entry = member(scope, node)) return entry_value(code, scope, *entry);
        if (op == "quote")
        {
            arity(1);
            return constant(code, p[1]);
        }
        if (op == "read")
        {
            arity(1);
            check(eval_enabled, "dynamic read is disabled");
            return runtime(code, "md_read", {expression(code, scope, p[1])});
        }
        if (op == "eval")
        {
            arity(1);
            if (auto known = stage(scope, p[1]))
            {
                if (known->caller && (known->value.get_if<Node>() || known->value.get_if<List>()))
                {
                    auto caller = *known->caller;
                    return expression(code, caller, syntax_node(known->value));
                }
            }
            check(eval_enabled, "dynamic eval is disabled");
            auto value = expression(code, scope, p[1]);
            auto context = runtime(code, "md_context");
            for (const auto &[name, slot] : scope.slots)
                effect(code, "md_bind", {context, module.bytes(name), slot});
            auto active = source->entry;
            if (scope.space && scope.space->source)
                active = static_cast<std::size_t>(scope.space->source - source->modules.data());
            return runtime(code, "md_eval", {value, context, eval_source(code), size(active)});
        }
        if (op == ":=")
        {
            arity(2);
            auto name = symbol(p[1]);
            check(!name.empty(), "assignment requires a name");
            if (stage_statement(scope, node)) return constant(code, Nothing{});
            auto value = expression(code, scope, p[2]);
            auto slot = scope.slots.find(name);
            if (slot != scope.slots.end())
                effect(code, "md_assign", {slot->second, value});
            else if (auto *entry = resolve(scope, name); entry && entry->is_value() && entry->space == scope.space)
            {
                if (top)
                    effect(code, "md_global_set", {module.bytes(entry->space->key + "." + entry->name), value});
                else
                    effect(code, "md_assign", {global_slot(code, scope, *entry), value});
            }
            else
            {
                scope.slots.emplace(name, value);
                code.locals.push_back(value);
            }
            return constant(code, Nothing{});
        }
        if (op == "return")
        {
            arity(1);
            auto value = expression(code, scope, p[1]);
            effect(code, "md_assign", {scope.target->result, value});
            cleanup(code, scope.target->depth);
            effect(code, "md_rewind", {scope.target->result});
            code.block->jump(scope.target->block);
            code.block = &code.function.add_block();
            code.returned = true;
            return constant(code, Nothing{});
        }
        if (op == "when")
        {
            arity(2);
            return when(code, scope, p[1], p[2]);
        }
        if (op == "while")
        {
            arity(2);
            auto &test = code.function.add_block();
            auto &body = code.function.add_block();
            auto &end = code.function.add_block();
            code.block->jump(test);
            code.block = &test;
            auto depth = code.locals.size();
            auto test_scope = scope;
            auto condition = expression(code, test_scope, p[1]);
            const bool condition_returned = code.returned;
            cleanup(code, depth);
            code.locals.resize(depth, null());
            auto truthy = boolean(code, condition);
            code.block->branch(truthy, body, end);
            code.block = &body;
            auto body_scope = scope;
            auto value = expression(code, body_scope, p[2]);
            effect(code, "md_drop", {value});
            cleanup(code, depth);
            code.locals.resize(depth, null());
            code.block->jump(test);
            code.block = &end;
            code.returned = condition_returned;
            return constant(code, Nothing{});
        }
        if (op == "catch-raised")
        {
            arity(3);
            return catch_raised(code, scope, p);
        }
        if (op == "each-syntax")
        {
            arity(3);
            const auto name = symbol(p[2]);
            const auto items = stage(scope, p[1]);
            auto forms = items ? syntax_items(*items) : std::nullopt;
            check(scope.command && !name.empty() && forms,
                  "each-syntax requires a command syntax list or block and a binding name");
            for (const auto &item : *forms)
            {
                auto iteration = scope;
                iteration.slots.erase(std::string(name));
                iteration.syntax.insert_or_assign(std::string(name), Static{item, items->caller});
                const auto depth = code.locals.size();
                const auto value = expression(code, iteration, p[3]);
                effect(code, "md_drop", {value});
                cleanup(code, depth);
                code.locals.resize(depth, null());
                if (code.returned) break;
            }
            return constant(code, Nothing{});
        }
        if (op == "lambda") return closure(code, scope, define(p, 1));
        const bool read_ref = op == "read-ref" || op == "@";
        const bool write_ref = op == "write-ref" || op == "@=";
        if (op == "move" || read_ref || write_ref)
        {
            arity(write_ref ? 2 : 1);
            auto slot = scope.slots.find(symbol(p[1]));
            std::optional<Value> borrowed;
            if (slot != scope.slots.end()) borrowed = slot->second;
            else if (auto *entry = resolve(scope, symbol(p[1])); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
            else if (auto *entry = member(scope, p[1]); entry && entry->is_value())
                borrowed = global_slot(code, scope, *entry);
            if (op == "move")
            {
                check(borrowed.has_value(), "move requires a binding");
                return runtime(code, "md_move", {*borrowed});
            }
            const bool temporary = !borrowed;
            auto ref = temporary ? expression(code, scope, p[1]) : *borrowed;
            auto value = constant(code, Nothing{});
            if (read_ref)
            {
                effect(code, "md_drop", {value});
                value = runtime(code, "md_read_ref", {ref});
            }
            else
            {
                auto next = expression(code, scope, p[2]);
                effect(code, "md_write_ref", {ref, next});
            }
            if (temporary) effect(code, "md_drop", {ref});
            return value;
        }
        if (op == "fun" || op == "command")
            throw std::runtime_error("definitions belong at program scope");
        auto *target = op.empty() ? member(scope, p.front()) : resolve(scope, op);
        if (target && target->is_command())
        {
            ensure(code, scope, *target->space);
            return expand(code, scope, *target->definition, p);
        }

        if (!scope.syntax.empty())
            if (auto known = stage(scope, node)) return constant(code, known->value);

        static const std::map<std::string_view, int> primitives{
            {"list", -1}, {"to-text", 1}, {"to-source", 1}, {"join-text", 2}, {"write", 1}, {"read-input-line", 1},
            {"number", 1}, {"symbol", 1}, {"byte", 1}, {"fail", 1}, {"raise-value", 1},
            {"=", 2}, {"shared", 1}, {"unique", 1}, {"weak", 1},
            {"file-stream-operations", 2}, {"string-stream-operations", 1}, {"program-arguments", 0},
            {"lock", 1}, {"length", 1}, {"append", 2}, {"record", 1}, {"::", 2}, {".", 2},
            {"[]", 2}, {"+", 2}, {"-", 2}, {"*", 2}, {"/", 2}, {"<", 2}
        };
        auto args = runtime(code, "md_args");
        if (target && target->function)
        {
            push_arguments(code, scope, args, p);
            ensure(code, scope, *target->space);
            return *call(code, *target->function, {args, null()});
        }

        if (auto primitive = primitives.find(op); primitive != primitives.end())
        {
            if (primitive->second >= 0) arity(static_cast<std::size_t>(primitive->second));
            for (std::size_t i = 1; i < p.size(); ++i)
            {
                auto arg = ((op == "." && i == 2) || (op == "::" && i == 1 && !symbol(p[i]).empty()))
                    ? constant(code, Symbol{p[i].lexeme}) : expression(code, scope, p[i]);
                effect(code, "md_push", {args, arg});
            }
            return runtime(code, "md_builtin", {module.bytes(op == "." ? "[]" : op), args});
        }
        auto callable = null();
        if (head(p.front()) == "." && p.front().children.size() == 3)
        {
            const auto &member = p.front().children;
            auto receiver = expression(code, scope, member[1]);
            auto lookup = runtime(code, "md_args");
            effect(code, "md_push", {lookup, runtime(code, "md_copy", {receiver})});
            effect(code, "md_push", {lookup, constant(code, Symbol{member[2].lexeme})});
            callable = runtime(code, "md_builtin", {module.bytes("[]"), lookup});
            effect(code, "md_receiver", {args, receiver});
        }
        else
            callable = expression(code, scope, p.front());
        push_arguments(code, scope, args, p);
        return runtime(code, "md_invoke", {callable, args});
    }

    llvm_ir::Module module;
    bool eval_enabled;
    const SourceLibrary *source = nullptr;
    const Node *eval_overlay = nullptr;
    std::optional<std::pair<Value, Value>> packed_source;
    Space prelude;
    std::vector<Space> spaces;
    std::set<const Space *> used;
    std::vector<const Space *> pending;
    std::size_t expansion_depth = 0;
    std::size_t next_lambda = 0;
};
}

std::string compile_ir(const Node &program, bool enable_eval)
{
    return compile_ir(program, enable_eval, {});
}

std::string compile_ir(const Node &program, bool enable_eval, const Bindings &bindings)
{
    return compile_ir(SourceLibrary{{SourceModule{"", "", program}}, 0}, enable_eval, bindings);
}

std::string compile_ir(const SourceLibrary &library, bool enable_eval, const Bindings &bindings,
                       const Node *overlay)
{
    return Lowering(enable_eval).compile(library, bindings, overlay);
}

std::string compile_file(const std::filesystem::path &file, bool enable_eval)
{
    return compile_ir(load_library(file, library_home()), enable_eval, {});
}
}
