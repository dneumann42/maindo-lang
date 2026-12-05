#include "libraries.hpp"

#include "builtin_sources.hpp"
#include "reader.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace maindo
{
namespace fs = std::filesystem;

fs::path library_home()
{
    const auto *home = std::getenv("HOME");
    return home ? fs::path(home) / ".local" / "maindo" : fs::path{};
}

namespace
{
std::string_view symbol_of(const Node &node)
{
    return node.type == Node::Type::Symbol ? std::string_view(node.lexeme) : std::string_view{};
}

std::string_view head_of(const Node &node)
{
    return node.type == Node::Type::List && !node.children.empty() ? symbol_of(node.children.front())
                                                                   : std::string_view{};
}

// Module names are capitalized, so they read as type literals.
std::string_view name_of(const Node &node)
{
    if (node.type == Node::Type::String || node.type == Node::Type::Symbol) return node.lexeme;
    if (node.type == Node::Type::TypeLiteral && node.annotation) return node.annotation->name;
    return {};
}

struct Require
{
    std::string_view library; // empty when the form does not name one
    std::string_view alias;   // empty when the form is malformed
};

// `require name` or `require name as alias`.
std::optional<Require> require_form(const Node &form)
{
    if (head_of(form) != "require") return std::nullopt;
    const auto &p = form.children;
    Require result;
    if (p.size() >= 2 && (p[1].type == Node::Type::Symbol || p[1].type == Node::Type::String))
        result.library = p[1].lexeme;
    if (p.size() == 2) result.alias = result.library;
    if (p.size() == 4) result.alias = symbol_of(p[3]);
    return result;
}

std::set<std::string> declared_postfix(const SourceModule &module)
{
    std::vector<std::string_view> names;
    CollectPostfixCommands(module.program, names);
    return {names.begin(), names.end()};
}

// Follows the directives lowering links with: include re-exports, export
// narrows, import brings every export, and use … import brings the listed ones.
// Missing modules and include cycles are left for lowering to report.
class PostfixNames
{
public:
    PostfixNames(const SourceLibrary &library, bool search_builtins)
        : library(library), search_builtins(search_builtins) {}

    std::set<std::string> visible(const SourceModule &module)
    {
        auto names = declared_postfix(module);
        const auto foreign = aliases(module);
        for (const auto &form : module.program.children)
        {
            const auto kind = head_of(form);
            const auto &p = form.children;
            if (kind == "include" && p.size() == 2)
                merge(names, exported(resolve(module, p[1], foreign)));
            if ((kind != "import" && kind != "use") || (p.size() != 2 && p.size() != 4)) continue;
            const auto *target = resolve(module, p[1], foreign);
            if (!target) continue;
            const auto option = p.size() == 4 ? symbol_of(p[2]) : std::string_view{};
            if (kind == "import" && option.empty()) merge(names, exported(target));
            if (kind == "use" && option == "import" && is_list_form(p[3]))
            {
                const auto available = exported(target);
                for (std::size_t i = 1; i < p[3].children.size(); ++i)
                    if (const auto name = std::string(name_of(p[3].children[i])); available.contains(name))
                        names.insert(name);
            }
        }
        return names;
    }

private:
    using LibraryAliases = std::map<std::string_view, std::string_view, std::less<>>;

    static LibraryAliases aliases(const SourceModule &module)
    {
        LibraryAliases foreign{{"maindo", "maindo"}};
        for (const auto &form : module.program.children)
            if (const auto required = require_form(form); required && !required->library.empty() &&
                !required->alias.empty())
                foreign.emplace(required->alias, required->library);
        return foreign;
    }

    const SourceModule *resolve(const SourceModule &module, const Node &name,
                                const LibraryAliases &foreign) const
    {
        if (head_of(name) != "." || name.children.size() != 3)
            return find(module.library, name_of(name));
        const auto alias = foreign.find(symbol_of(name.children[1]));
        return alias == foreign.end() ? nullptr : find(alias->second, name_of(name.children[2]));
    }

    static void merge(std::set<std::string> &names, const std::set<std::string> &more)
    {
        names.insert(more.begin(), more.end());
    }

    const SourceModule *find(std::string_view library_name, std::string_view name) const
    {
        const auto canonical = capital_name(name);
        for (const auto &module : library.modules)
            if (module.library == library_name && module.name == canonical) return &module;
        if (search_builtins)
            for (const auto &module : builtin_modules())
                if (module.library == library_name && module.name == canonical) return &module;
        return nullptr;
    }

    std::set<std::string> exported(const SourceModule *module)
    {
        if (!module) return {};
        if (const auto known = cache.find(module); known != cache.end()) return known->second;
        if (!active.insert(module).second) return {};
        auto names = declared_postfix(*module);
        const auto foreign = aliases(*module);
        std::optional<std::set<std::string>> listed;
        for (const auto &form : module->program.children)
        {
            const auto &p = form.children;
            if (head_of(form) == "include" && p.size() == 2)
                merge(names, exported(resolve(*module, p[1], foreign)));
            if (head_of(form) == "export" && p.size() == 2 && is_list_form(p[1]))
            {
                if (!listed) listed.emplace();
                for (std::size_t i = 1; i < p[1].children.size(); ++i)
                    listed->emplace(name_of(p[1].children[i]));
            }
        }
        if (listed) std::erase_if(names, [&](const std::string &name) { return !listed->contains(name); });
        active.erase(module);
        return cache.emplace(module, std::move(names)).first->second;
    }

    const SourceLibrary &library;
    bool search_builtins;
    std::map<const SourceModule *, std::set<std::string>> cache;
    std::set<const SourceModule *> active;
};

// Resolve postfix command imports after the initial read of all modules.
// Read a module again if its imports make additional postfix command
// names available.
void read_imported_postfix(SourceLibrary &library, bool search_builtins)
{
    std::vector<std::vector<std::string>> extra(library.modules.size());
    {
        PostfixNames names(library, search_builtins);
        const auto builtin = BuiltinPostfixCommands();
        for (std::size_t i = 0; i < library.modules.size(); ++i)
        {
            const auto own = declared_postfix(library.modules[i]);
            for (const auto &name : names.visible(library.modules[i]))
                if (!own.contains(name) && std::ranges::find(builtin, name) == builtin.end())
                    extra[i].push_back(name);
        }
    }
    for (std::size_t i = 0; i < library.modules.size(); ++i)
        if (!extra[i].empty())
            library.modules[i].program = read_module(library.modules[i].source, extra[i]);
}

// The names a program mentions, spelled as module names: every symbol and
// type literal. A require form names a library, not a module.
void mentioned(const Node &node, std::set<std::string> &names)
{
    if (require_form(node)) return;
    const auto kind = head_of(node);
    if ((kind == "use" || kind == "import" || kind == "include") &&
        node.children.size() >= 2 && node.children[1].type == Node::Type::String)
        names.insert(capital_name(node.children[1].lexeme));
    if (const auto name = name_of(node); !name.empty() && node.type != Node::Type::String)
        names.insert(capital_name(name));
    for (const auto &child : node.children) mentioned(child, names);
}

// Loads the modules reachable from the entry module. A library's modules are
// found by name; a module is read only once a loaded module names it.
class Loader
{
public:
    explicit Loader(const fs::path &installed, const ModuleSnapshots *snapshots = nullptr)
        : installed(installed), snapshots(snapshots) {}

    SourceLibrary load(const fs::path &entry)
    {
        const auto path = fs::absolute(entry).lexically_normal();
        auto name = project(path.parent_path());
        result.entry = add(path, name);
        return finish();
    }

    SourceLibrary load_repl(const fs::path &root, SourceText input, const std::vector<std::string> &postfix)
    {
        auto name = project(root);
        repl_postfix = postfix;
        auto program = read_module(input, repl_postfix);
        result.modules.push_back({std::move(name), "", std::move(program), std::move(input)});
        load_requirements(0);
        return finish();
    }

private:
    std::string project(const fs::path &root)
    {
        // Project libraries cannot be named by require.
        auto name = "@" + (root.filename().empty() ? std::string("Main") : root.filename().string());
        directory(root, name);
        if (snapshots)
            for (const auto &[path, module] : *snapshots)
                file(path, module.library);
        return name;
    }

    SourceLibrary finish()
    {
        for (std::size_t i = 0; i < result.modules.size(); ++i)
            for (const auto &[library, module] :
                 named_modules(result.modules[i].program, result.modules[i].library))
                for (auto it = available.lower_bound({library, module});
                     it != available.end() && it->first.first == library &&
                     (module.empty() || it->first.second == module); ++it)
                    add(it->second, library);
        if (snapshots)
        {
            PostfixNames names(result, true);
            std::vector<std::pair<std::size_t, std::vector<std::string>>> reads;
            for (std::size_t i = 0; i < result.modules.size(); ++i)
            {
                const auto &module = result.modules[i];
                if (snapshots->contains(module.source.name)) continue;
                auto visible = names.visible(module);
                if (i == result.entry) visible.insert(repl_postfix.begin(), repl_postfix.end());
                reads.emplace_back(i, std::vector<std::string>(visible.begin(), visible.end()));
            }
            for (const auto &[index, visible] : reads)
                result.modules[index].program = read_module(result.modules[index].source, visible);
        }
        else read_imported_postfix(result, true);
        for (const auto &[key, path] : available) result.available[key.first].insert(key.second);
        return std::move(result);
    }

    std::size_t add(const fs::path &path, const std::string &library)
    {
        auto [it, added] = loaded.try_emplace({library, capital_name(path.stem().string())}, result.modules.size());
        if (!added) return it->second;
        const auto index = it->second;
        if (snapshots)
            if (auto found = snapshots->find(path); found != snapshots->end())
            {
                result.modules.push_back(found->second);
                load_requirements(index);
                return index;
            }
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("cannot open module " + path.string());
        std::string source{std::istreambuf_iterator<char>(input), {}};
        auto program = Read(source, path.string());
        result.modules.push_back({library, it->first.second, std::move(program),
                                  {path.string(), std::move(source)}});
        load_requirements(index);
        return index;
    }

    void load_requirements(std::size_t index)
    {
        for (const auto &form : result.modules[index].program.children)
        {
            const auto required = require_form(form);
            if (!required) continue;
            try
            {
                if (required->library.empty()) throw std::runtime_error("require expects a library name");
                require(std::string(required->library));
            }
            catch (const std::exception &error)
            {
                const auto &document = result.modules[index].source;
                auto details = source_trace(document, form.offset, "require");
                if (const auto *nested = dynamic_cast<const Diagnostic *>(&error))
                    details = nested->details + details;
                throw Diagnostic(error.what(), std::move(details), std::current_exception());
            }
        }
    }

    void file(const fs::path &path, const std::string &library)
    {
        auto [it, added] = available.try_emplace({library, capital_name(path.stem().string())}, path);
        if (!added && it->second != path)
            throw std::runtime_error("duplicate module " + library + "." + it->first.second);
    }

    void directory(const fs::path &root, const std::string &library)
    {
        for (const auto &entry : fs::directory_iterator(root))
            if (entry.is_regular_file() && entry.path().extension() == ".maindo")
                file(entry.path(), library);
    }

    void require(const std::string &name)
    {
        const fs::path component(name);
        if (name.empty() || name.front() == '@' || name.find('\0') != name.npos ||
            name == "." || name == ".." || component.filename() != component)
            throw std::runtime_error("invalid library name " + name);
        if (name == "maindo" || !libraries.insert(name).second) return;
        if (!installed.empty())
        {
            if (const auto root = installed / name; fs::is_directory(root))
                return directory(root, name);
            if (const auto single = installed / (name + ".maindo"); fs::is_regular_file(single))
                return file(single, name);
        }
        throw std::runtime_error("library " + name + " was not found in " + installed.string());
    }

    const fs::path installed;
    const ModuleSnapshots *snapshots;
    std::vector<std::string> repl_postfix;
    SourceLibrary result;
    std::map<std::pair<std::string, std::string>, fs::path> available;
    std::map<std::pair<std::string, std::string>, std::size_t> loaded;
    std::set<std::string> libraries;
};
}

ModuleNames named_modules(const Node &program, std::string_view library)
{
    ModuleNames result;
    for (const auto &form : program.children)
        if (const auto required = require_form(form); required && !required->library.empty())
            result.emplace_back(required->library, "");
    std::set<std::string> names;
    mentioned(program, names);
    for (auto &name : names) result.emplace_back(library, std::move(name));
    return result;
}

std::vector<std::size_t> reachable_modules(const SourceLibrary &library, ModuleNames names)
{
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < names.size(); ++i)
        for (std::size_t j = 0; j < library.modules.size(); ++j)
        {
            const auto &module = library.modules[j];
            if (module.library != names[i].first || (!names[i].second.empty() && module.name != names[i].second) ||
                std::ranges::find(result, j) != result.end())
                continue;
            result.push_back(j);
            std::ranges::move(named_modules(module.program, module.library), std::back_inserter(names));
        }
    return result;
}

SourceLibrary load_library(const fs::path &entry, const fs::path &installed)
{
    return Loader(installed).load(entry);
}

SourceLibrary load_repl_library(const fs::path &root, SourceText input,
                               const fs::path &installed, const ModuleSnapshots *snapshots,
                               const std::vector<std::string> &postfix)
{
    return Loader(installed, snapshots).load_repl(fs::absolute(root).lexically_normal(), std::move(input), postfix);
}

const std::vector<SourceModule> &builtin_modules()
{
    static const auto modules = [] {
        SourceLibrary library;
        const auto add_builtin = [&](const BuiltinSource &source)
        {
            const fs::path path(source.filename);
            const std::string name(source.library);
            const auto document = "<builtin>/" + name + "/" + path.filename().string();
            library.modules.push_back({name, capital_name(path.stem().string()),
                                       Read(source.text, document), {document, std::string(source.text)}});
        };
        add_builtin(builtin_base_source());
        for (const auto &source : builtin_module_sources())
            add_builtin(source);
        read_imported_postfix(library, false);
        return std::move(library.modules);
    }();
    return modules;
}

std::vector<std::string> imported_postfix_commands(const SourceLibrary &library, std::size_t index)
{
    const auto names = PostfixNames(library, true).visible(library.modules.at(index));
    return {names.begin(), names.end()};
}

Node read_module(const SourceText &source, const std::vector<std::string> &postfix)
{
    const auto builtin = BuiltinPostfixCommands();
    std::vector<std::string_view> names(builtin.begin(), builtin.end());
    names.insert(names.end(), postfix.begin(), postfix.end());
    Reader reader{.source = source.text, .postfixCommands = names, .filename = source.name};
    return Read(reader);
}

Object pack_library(const SourceLibrary &library)
{
    List modules;
    for (const auto &module : library.modules)
    {
        List documents, definitions, native_declarations;
        for (const auto &[name, id] : module.native_declarations)
            native_declarations.items.emplace_back(List{{String{name}, Int{static_cast<std::int64_t>(id)}}});
        std::map<const SourceText *, std::size_t> indices;
        for (const auto &[name, source] : module.definition_sources)
        {
            auto [entry, added] = indices.try_emplace(source.get(), documents.items.size());
            if (added) documents.items.emplace_back(List{{String{source->name}, String{source->text}}});
            definitions.items.emplace_back(List{{String{name}, Int{static_cast<std::int64_t>(entry->second)}}});
        }
        modules.items.emplace_back(List{{String{module.library}, String{module.name}, module.program,
                                         String{module.source.name}, String{module.source.text},
                                         std::move(documents), std::move(definitions), std::move(native_declarations)}});
    }
    return modules;
}

SourceLibrary unpack_library(const Object &value, std::size_t entry)
{
    SourceLibrary library{{}, entry};
    for (const auto &item : as<List>(value).items)
    {
        const auto &fields = as<List>(item).items;
        if (fields.size() != 7 && fields.size() != 8) throw std::runtime_error("invalid eval module record");
        SourceModule module{as<String>(fields[0]).text, as<String>(fields[1]).text,
                            as<Node>(fields[2]), {as<String>(fields[3]).text, as<String>(fields[4]).text}};
        std::vector<std::shared_ptr<const SourceText>> documents;
        for (const auto &item : as<List>(fields[5]).items)
        {
            const auto &source = as<List>(item).items;
            if (source.size() != 2) throw std::runtime_error("invalid eval source record");
            documents.push_back(std::make_shared<const SourceText>(
                SourceText{as<String>(source[0]).text, as<String>(source[1]).text}));
        }
        for (const auto &item : as<List>(fields[6]).items)
        {
            const auto &definition = as<List>(item).items;
            if (definition.size() != 2) throw std::runtime_error("invalid eval definition record");
            const auto index = as_real(definition[1]);
            if (!std::isfinite(index) || index < 0 || index != std::floor(index) || index >= documents.size())
                throw std::runtime_error("invalid eval source index");
            module.definition_sources.emplace(as<String>(definition[0]).text,
                                              documents[static_cast<std::size_t>(index)]);
        }
        if (fields.size() == 8)
            for (const auto &item : as<List>(fields[7]).items)
            {
                const auto &function = as<List>(item).items;
                if (function.size() != 2) throw std::runtime_error("invalid eval function record");
                const auto *id = function[1].get_if<Int>();
                if (!id || id->value <= 0) throw std::runtime_error("invalid eval function ID");
                module.native_declarations.emplace(as<String>(function[0]).text, static_cast<std::uint64_t>(id->value));
            }
        library.modules.push_back(std::move(module));
    }
    if (entry >= library.modules.size()) throw std::runtime_error("invalid eval entry module");
    return library;
}
}
