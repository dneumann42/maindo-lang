#pragma once

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

// Caches hold native code the compiler executes, so a cache is used only when
// this user alone could have written it: every directory from the cache root
// down, and each object, is owned by the user (or by root, for the bundled
// command directory) and writable by nobody else. The directory holding the
// cache root must be equally private so the root cannot be swapped. Anything
// else is ignored, and builds fall back to the user's own cache directory.
namespace maindo::build_cache
{
class FileDescriptor
{
public:
    explicit FileDescriptor(int fd = -1) : fd(fd)
    {
    }
    FileDescriptor(FileDescriptor &&other) noexcept : fd(std::exchange(other.fd, -1))
    {
    }
    FileDescriptor &operator=(FileDescriptor &&other) noexcept
    {
        std::swap(fd, other.fd);
        return *this;
    }
    ~FileDescriptor()
    {
        if (fd >= 0) close(fd);
    }
    explicit operator bool() const
    {
        return fd >= 0;
    }
    int get() const
    {
        return fd;
    }

private:
    int fd;
};

inline bool private_status(const struct stat &status, bool allow_root)
{
    const bool owner = status.st_uid == geteuid() || (allow_root && status.st_uid == 0);
    return owner && (status.st_mode & (S_IWGRP | S_IWOTH)) == 0;
}

// Reports an existing cache that is ignored, once per path, without failing.
inline void warn_untrusted(const std::filesystem::path &path)
{
    static std::mutex mutex;
    static std::set<std::filesystem::path> reported;
    std::lock_guard lock(mutex);
    if (reported.insert(path).second)
        std::fprintf(stderr, "maindo: ignoring cache %s: it is not private to this user\n", path.c_str());
}

// Opens a directory below `parent` (or by path when parent is AT_FDCWD)
// without following a symlink, and only when it is private.
inline FileDescriptor open_private_directory(int parent, const std::filesystem::path &name,
                                             const std::filesystem::path &shown, bool allow_root = false)
{
    FileDescriptor directory(openat(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory)
    {
        if (errno == ELOOP || errno == ENOTDIR) warn_untrusted(shown);
        return FileDescriptor{};
    }
    struct stat status{};
    if (fstat(directory.get(), &status) != 0) return FileDescriptor{};
    if (!private_status(status, allow_root))
    {
        warn_untrusted(shown);
        return FileDescriptor{};
    }
    return directory;
}

// Reads `relative` below `base` through descriptors, checking every directory
// and the file itself. Nothing in the path may be a symlink.
inline std::optional<std::string> read_private_file(const std::filesystem::path &base,
                                                    const std::filesystem::path &relative,
                                                    bool allow_root = false)
{
    auto directory = open_private_directory(AT_FDCWD, base, base, allow_root);
    if (!directory) return std::nullopt;
    auto shown = base;
    const auto file_name = relative.filename();
    for (const auto &component : relative.parent_path())
    {
        shown /= component;
        directory = open_private_directory(directory.get(), component, shown, allow_root);
        if (!directory) return std::nullopt;
    }
    shown /= file_name;
    // O_NONBLOCK keeps a planted FIFO from blocking the open.
    FileDescriptor file(openat(directory.get(), file_name.c_str(),
                               O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!file)
    {
        if (errno == ELOOP) warn_untrusted(shown);
        return std::nullopt;
    }
    struct stat status{};
    if (fstat(file.get(), &status) != 0) return std::nullopt;
    if (!S_ISREG(status.st_mode) || !private_status(status, allow_root))
    {
        warn_untrusted(shown);
        return std::nullopt;
    }
    std::string bytes;
    bytes.resize(static_cast<std::size_t>(status.st_size));
    std::size_t done = 0;
    while (done < bytes.size())
    {
        const auto count = read(file.get(), bytes.data() + done, bytes.size() - done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return std::nullopt;
        done += static_cast<std::size_t>(count);
    }
    return bytes;
}

// The directory that holds a cache root must not let others replace it. It
// may be reached through the user's own symlinks.
inline bool private_parent(const std::filesystem::path &directory)
{
    struct stat status{};
    if (stat(directory.c_str(), &status) != 0 || !S_ISDIR(status.st_mode)) return false;
    return private_status(status, true);
}

// Creates any missing directories with mode 0700 and returns the path when
// the final directory is private and writable.
inline std::optional<std::filesystem::path> private_directory(const std::filesystem::path &path)
{
    std::filesystem::path partial;
    for (const auto &component : path)
    {
        partial /= component;
        if (mkdir(partial.c_str(), 0700) != 0 && errno != EEXIST) return std::nullopt;
    }
    if (!private_parent(path.parent_path())) return std::nullopt;
    if (!open_private_directory(AT_FDCWD, path, path)) return std::nullopt;
    if (access(path.c_str(), W_OK | X_OK) != 0) return std::nullopt;
    return path;
}

// The user's cache directory: $XDG_CACHE_HOME/maindo or ~/.cache/maindo.
inline std::optional<std::filesystem::path> user_cache()
{
    namespace fs = std::filesystem;
    fs::path base;
    if (const auto *xdg = std::getenv("XDG_CACHE_HOME"); xdg && fs::path(xdg).is_absolute())
        base = xdg;
    else if (const auto *home = std::getenv("HOME"); home && fs::path(home).is_absolute())
        base = fs::path(home) / ".cache";
    else if (const auto *entry = getpwuid(geteuid()); entry && entry->pw_dir && fs::path(entry->pw_dir).is_absolute())
        base = fs::path(entry->pw_dir) / ".cache";
    else
        return std::nullopt;
    return private_directory(base.lexically_normal() / "maindo");
}

inline std::string path_digest(std::string_view text)
{
    std::uint64_t hash = 14695981039346656037ull;
    for (const auto byte : text)
    {
        hash ^= static_cast<unsigned char>(byte);
        hash *= 1099511628211ull;
    }
    char digits[17];
    std::snprintf(digits, sizeof digits, "%016llx", static_cast<unsigned long long>(hash));
    return digits;
}

// A cache directory that can be used as is: it is private and writable, or
// it does not exist yet and its parent lets this user create it. Writers
// create it on first use, so finding a cache never leaves a directory behind.
inline bool usable_cache(const std::filesystem::path &cache)
{
    struct stat status{};
    if (lstat(cache.c_str(), &status) != 0)
        return errno == ENOENT && private_parent(cache.parent_path()) &&
            access(cache.parent_path().c_str(), W_OK | X_OK) == 0;
    if (!S_ISDIR(status.st_mode) || !private_status(status, false))
    {
        warn_untrusted(cache);
        return false;
    }
    return access(cache.c_str(), W_OK | X_OK) == 0;
}

// Projects outside a Git repository each get a directory in the user's
// cache, with a `<entry>.project` file naming the project it belongs to.
// Once a day, when a new project arrives, entries are removed whose project
// no longer exists (temporary projects never come back for theirs), that
// went unused for 30 days, or that were left empty. A directory is renamed
// before removal so a build that starts meanwhile gets a fresh directory
// instead of a half-deleted one.
inline void prune_projects(const std::filesystem::path &projects)
{
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    std::error_code error;
    const auto stamp = projects / ".pruned";
    const auto now = fs::file_time_type::clock::now();
    if (const auto last = fs::last_write_time(stamp, error); !error && now - last < 24h) return;
    if (!private_parent(projects)) return;
    { std::ofstream touch(stamp); }
    fs::last_write_time(stamp, now, error);
    const auto project_gone = [](const fs::path &record) {
        std::ifstream in(record);
        std::string project;
        if (!std::getline(in, project) || project.empty()) return false;
        std::error_code missing;
        return !fs::exists(project, missing) && !missing;
    };
    for (const auto &entry : fs::directory_iterator(projects, error))
    {
        const auto &path = entry.path();
        struct stat status{};
        if (path.filename().string().starts_with('.') || lstat(path.c_str(), &status) != 0 ||
            status.st_uid != geteuid())
            continue;
        auto record = path;
        record += ".project";
        if (S_ISREG(status.st_mode) && path.extension() == ".project")
        {
            // A record outlives its directory when nothing was ever cached.
            auto directory = path;
            directory.replace_extension();
            if (!fs::exists(directory, error) && (project_gone(path) || now - fs::last_write_time(path, error) > 24h))
                fs::remove(path, error);
            continue;
        }
        if (!S_ISDIR(status.st_mode)) continue;
        const auto age = now - fs::last_write_time(path, error);
        if (error) continue;
        const bool empty = fs::is_empty(path, error) && !error;
        if (!(project_gone(record) || age > 24h * 30 || (empty && age > 1h))) continue;
        auto trash = projects / (".trash-" + path.filename().string());
        if (fs::rename(path, trash, error); !error) fs::remove_all(trash, error);
        fs::remove(record, error);
    }
}

// The cache for a source file: `.maindocache` at the root of its Git project
// when that directory is private and writable, or else a directory for the
// project inside the user's cache. Without a source the project is the
// current directory. The directory itself may not exist yet.
inline std::filesystem::path project_cache(const std::filesystem::path &source)
{
    namespace fs = std::filesystem;
    const auto start = source.empty() || source == "-"
        ? fs::current_path() : fs::absolute(source).lexically_normal().parent_path();
    std::optional<fs::path> root;
    for (auto directory = start;; directory = directory.parent_path())
    {
        std::error_code error;
        if (fs::exists(directory / ".git", error))
        {
            root = directory;
            break;
        }
        if (directory == directory.root_path()) break;
    }
    if (root && usable_cache(*root / ".maindocache")) return *root / ".maindocache";
    const auto project = root.value_or(start);
    if (const auto user = user_cache())
    {
        auto name = project.filename().string();
        if (name.empty()) name = "root";
        const auto projects = private_directory(*user / "projects");
        const auto cache = projects ? *projects / (name + "-" + path_digest(project.string())) : fs::path{};
        if (projects && usable_cache(cache))
        {
            std::error_code error;
            if (!fs::exists(cache, error))
            {
                auto record = cache;
                record += ".project";
                if (!fs::exists(record, error)) std::ofstream(record) << project.string() << '\n';
                prune_projects(*projects);
            }
            return cache;
        }
    }
    throw std::runtime_error("no private cache directory is available for " + project.string());
}

class BuildDirectory
{
public:
    explicit BuildDirectory(const std::filesystem::path &cache) : cache(cache)
    {
        // A finished build removes a cache directory it created and left
        // empty, so a concurrent one may need to create it again.
        for (int attempt = 0;; ++attempt)
        {
            std::error_code error;
            const bool existed = std::filesystem::exists(cache, error);
            if (!private_directory(cache))
                throw std::system_error(EACCES, std::generic_category(), "cache " + cache.string() + " is not private");
            auto pattern = (cache / "build-XXXXXX").string();
            if (mkdtemp(pattern.data()))
            {
                created_cache = !existed;
                path = std::move(pattern);
                return;
            }
            if (errno != ENOENT || attempt == 2)
                throw std::system_error(errno, std::generic_category(), "mkdtemp");
        }
    }

    ~BuildDirectory()
    {
        std::error_code error;
        if (!keep_ir)
        {
            std::filesystem::remove_all(path, error);
            // rmdir removes only an empty directory, never another build's.
            if (created_cache) rmdir(cache.c_str());
            return;
        }
        std::filesystem::remove(path / "program.o", error);
        std::filesystem::remove(path / "program", error);
    }

    std::filesystem::path path;
    bool keep_ir = false;

private:
    std::filesystem::path cache;
    bool created_cache = false;
};

inline void write_ir(const std::filesystem::path &path, std::string_view text)
{
    std::ofstream out(path, std::ios::binary);
    out << text;
    out.close();
    if (!out) throw std::system_error(errno, std::generic_category(), "cannot write " + path.string());
}

}
