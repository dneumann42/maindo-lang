#include "libraries.hpp"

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

std::string capital_name(std::string_view name)
{
    std::string result(name);
    if (!result.empty() && result.front() >= 'a' && result.front() <= 'z')
        result.front() -= 'a' - 'A';
    return result;
}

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
        std::map<std::string, std::string, std::less<>> foreign{{"maindo", "maindo"}};
        for (const auto &form : module.program.children)
            if (const auto required = require_form(form); required && !required->library.empty() &&
                !required->alias.empty())
                foreign.emplace(required->alias, required->library);
        for (const auto &form : module.program.children)
        {
            const auto kind = head_of(form);
            const auto &p = form.children;
            if (kind == "include" && p.size() == 2)
                merge(names, exported(find(module.library, name_of(p[1]))));
            if ((kind != "import" && kind != "use") || (p.size() != 2 && p.size() != 4)) continue;
            const SourceModule *target = nullptr;
            if (head_of(p[1]) == "." && p[1].children.size() == 3)
            {
                const auto alias = foreign.find(symbol_of(p[1].children[1]));
                if (alias != foreign.end()) target = find(alias->second, name_of(p[1].children[2]));
            }
            else target = find(module.library, name_of(p[1]));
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
        std::optional<std::set<std::string>> listed;
        for (const auto &form : module->program.children)
        {
            const auto &p = form.children;
            if (head_of(form) == "include" && p.size() == 2)
                merge(names, exported(find(module->library, name_of(p[1]))));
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

// Postfix spelling follows imports, but imports are only known once every
// module has been read. Read each module again if it can name another
// module's postfix commands.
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

class Loader
{
public:
    explicit Loader(const fs::path &installed) : installed(installed) {}

    SourceLibrary load(const fs::path &entry)
    {
        const auto path = fs::absolute(entry).lexically_normal();
        const auto root = path.parent_path();
        // `require` cannot spell a name starting with @, so the entry library
        // never hides an installed or built-in library of the same name.
        const auto name = "@" + (root.filename().empty() ? std::string("Main") : root.filename().string());
        libraries.insert(name);
        result.entry = add(path, name);
        directory(root, name);
        read_imported_postfix(result, true);
        return std::move(result);
    }

private:
    std::size_t add(const fs::path &path, const std::string &library)
    {
        const auto name = capital_name(path.stem().string());
        auto [it, added] = files.try_emplace({library, name}, path, result.modules.size());
        if (!added)
        {
            if (it->second.first != path)
                throw std::runtime_error("duplicate module " + library + "." + name);
            return it->second.second;
        }
        const auto index = it->second.second;
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("cannot open module " + path.string());
        std::string source{std::istreambuf_iterator<char>(input), {}};
        auto program = Read(source, path.string());
        result.modules.push_back({library, name, program, {path.string(), std::move(source)}});

        for (const auto &form : program.children)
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
        return index;
    }

    void directory(const fs::path &root, const std::string &library)
    {
        std::vector<fs::path> paths;
        for (const auto &file : fs::directory_iterator(root))
            if (file.is_regular_file() && file.path().extension() == ".maindo")
                paths.push_back(file.path());
        std::sort(paths.begin(), paths.end());
        for (const auto &path : paths)
            add(path, library);
    }

    void require(const std::string &name)
    {
        const fs::path component(name);
        if (name.empty() || name.front() == '@' || name.find('\0') != name.npos ||
            name == "." || name == ".." || component.filename() != component)
            throw std::runtime_error("invalid library name " + name);
        if (name == "maindo" || name == "std" || libraries.contains(name)) return;
        if (!installed.empty())
        {
            const auto root = installed / name;
            if (fs::is_directory(root))
            {
                libraries.insert(name);
                directory(root, name);
                return;
            }
            const auto file = installed / (name + ".maindo");
            if (fs::is_regular_file(file))
            {
                libraries.insert(name);
                add(file, name);
                return;
            }
        }
        throw std::runtime_error("library " + name + " was not found in " + installed.string());
    }

    const fs::path installed;
    SourceLibrary result;
    std::map<std::pair<std::string, std::string>, std::pair<fs::path, std::size_t>> files;
    std::set<std::string> libraries;
};
}

SourceLibrary load_library(const fs::path &entry, const fs::path &installed)
{
    return Loader(installed).load(entry);
}

const std::vector<SourceModule> &builtin_modules()
{
    static const auto modules = [] {
        SourceLibrary library;
        auto add_builtin = [&](const char *name, const char *filename, std::initializer_list<unsigned char> bytes)
        {
            const fs::path path(filename);
            std::string text(bytes.begin(), bytes.end());
            const auto document = std::string("<builtin>/") + name + "/" + path.filename().string();
            library.modules.push_back({name, capital_name(path.stem().string()),
                                       Read(text, document), {document, std::move(text)}});
        };
#include "builtin_base.inc"
#include "builtin_modules.inc"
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
        List documents, definitions;
        std::map<const SourceText *, std::size_t> indices;
        for (const auto &[name, source] : module.definition_sources)
        {
            auto [entry, added] = indices.try_emplace(source.get(), documents.items.size());
            if (added) documents.items.emplace_back(List{{String{source->name}, String{source->text}}});
            definitions.items.emplace_back(List{{String{name}, Int{static_cast<std::int64_t>(entry->second)}}});
        }
        modules.items.emplace_back(List{{String{module.library}, String{module.name}, module.program,
                                         String{module.source.name}, String{module.source.text},
                                         std::move(documents), std::move(definitions)}});
    }
    return modules;
}

SourceLibrary unpack_library(const Object &value, std::size_t entry)
{
    SourceLibrary library{{}, entry};
    for (const auto &item : as<List>(value).items)
    {
        const auto &fields = as<List>(item).items;
        if (fields.size() != 7) throw std::runtime_error("invalid eval module record");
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
        library.modules.push_back(std::move(module));
    }
    if (entry >= library.modules.size()) throw std::runtime_error("invalid eval entry module");
    return library;
}
}
