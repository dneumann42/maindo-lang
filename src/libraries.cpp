#include "libraries.hpp"

#include "reader.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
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
class Loader
{
public:
    explicit Loader(const fs::path &installed) : installed(installed) {}

    SourceLibrary load(const fs::path &entry)
    {
        const auto path = fs::absolute(entry).lexically_normal();
        const auto root = path.parent_path();
        auto name = root.filename().string();
        if (name.empty()) name = "Main";
        if (name == "maindo" || name == "std") name.insert(0, "@");
        libraries.insert(name);
        result.entry = add(path, name);
        directory(root, name);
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
            const auto &parts = form.children;
            if (form.type != Node::Type::List || parts.empty() ||
                parts[0].type != Node::Type::Symbol || parts[0].lexeme != "require") continue;
            try
            {
                if (parts.size() < 2 ||
                    (parts[1].type != Node::Type::Symbol && parts[1].type != Node::Type::String))
                    throw std::runtime_error("require expects a library name");
                require(parts[1].lexeme);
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
        if (name.empty() || name.find('\0') != name.npos ||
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
