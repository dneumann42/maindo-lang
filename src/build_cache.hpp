#pragma once

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>

namespace maindo::build_cache
{
inline std::filesystem::path project_cache(const std::filesystem::path &source)
{
    namespace fs = std::filesystem;
    const auto cwd = fs::current_path();
    const auto start = source.empty() || source == "-"
        ? cwd : fs::absolute(source).lexically_normal().parent_path();
    for (auto directory = start;; directory = directory.parent_path())
    {
        if (fs::exists(directory / ".git")) return directory / ".maindocache";
        if (directory == directory.root_path()) break;
    }
    const auto relative = start.lexically_relative(cwd);
    return (!relative.empty() && *relative.begin() != ".." ? cwd : start) / ".maindocache";
}

class BuildDirectory
{
public:
    explicit BuildDirectory(const std::filesystem::path &cache)
    {
        std::filesystem::create_directories(cache);
        auto pattern = (cache / "build-XXXXXX").string();
        if (!mkdtemp(pattern.data()))
            throw std::system_error(errno, std::generic_category(), "mkdtemp");
        path = std::move(pattern);
    }

    ~BuildDirectory()
    {
        std::error_code error;
        if (!keep_ir)
        {
            std::filesystem::remove_all(path, error);
            return;
        }
        std::filesystem::remove(path / "program.o", error);
        std::filesystem::remove(path / "program", error);
    }

    std::filesystem::path path;
    bool keep_ir = false;
};

inline void write_ir(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    if (!out) throw std::system_error(errno, std::generic_category(), "cannot write " + path.string());
}

}
