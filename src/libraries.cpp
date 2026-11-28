#include "libraries.hpp"

#include "reader.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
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
        directories.emplace(name, root);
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
        const std::string source{std::istreambuf_iterator<char>(input), {}};
        Node program;
        try
        {
            program = Read(source);
        }
        catch (const std::exception &error)
        {
            throw std::runtime_error(path.string() + ": " + error.what());
        }
        result.modules.push_back({library, name, program});

        for (const auto &form : program.children)
        {
            const auto &parts = form.children;
            if (form.type != Node::Type::List || parts.empty() ||
                parts[0].type != Node::Type::Symbol || parts[0].lexeme != "require") continue;
            if (parts.size() < 2 ||
                (parts[1].type != Node::Type::Symbol && parts[1].type != Node::Type::String))
                throw std::runtime_error("require expects a library name");
            require(parts[1].lexeme);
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
        if (name.empty() || name == "." || name == ".." || component.filename() != component)
            throw std::runtime_error("invalid library name " + name);
        if (directories.contains(name)) return;
        if (!installed.empty())
        {
            const auto root = installed / name;
            if (fs::is_directory(root))
            {
                directories.emplace(name, root);
                directory(root, name);
                return;
            }
            auto file = installed / (name + ".maindo");
            if (fs::is_regular_file(file))
            {
                directories.emplace(name, file);
                add(file, name);
                return;
            }
        }
        throw std::runtime_error("library " + name + " was not found in " + installed.string());
    }

    const fs::path installed;
    SourceLibrary result;
    std::map<std::pair<std::string, std::string>, std::pair<fs::path, std::size_t>> files;
    std::map<std::string, fs::path> directories;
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
        modules.items.emplace_back(List{{String{module.library}, String{module.name}, module.program}});
    return modules;
}

SourceLibrary unpack_library(const Object &value, std::size_t entry)
{
    SourceLibrary library{{}, entry};
    for (const auto &item : value.get_if<List>()->items)
    {
        const auto &fields = item.get_if<List>()->items;
        library.modules.push_back({fields[0].get_if<String>()->text,
                                   fields[1].get_if<String>()->text, *fields[2].get_if<Node>()});
    }
    return library;
}
}
