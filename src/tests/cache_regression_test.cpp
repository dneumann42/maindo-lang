#include "build_cache.hpp"
#include "jit/jit.hpp"
#include "libraries.hpp"

#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <unistd.h>

namespace
{
namespace fs = std::filesystem;

// A private scratch directory with XDG_CACHE_HOME pointed inside it.
struct CacheFixture
{
    fs::path root;
    std::string previous_xdg;
    bool had_xdg = false;

    CacheFixture()
    {
        auto pattern = (fs::temp_directory_path() / "owl-cache-test-XXXXXX").string();
        REQUIRE(mkdtemp(pattern.data()));
        root = pattern;
        if (const auto *xdg = std::getenv("XDG_CACHE_HOME"))
        {
            had_xdg = true;
            previous_xdg = xdg;
        }
        setenv("XDG_CACHE_HOME", (root / "xdg").c_str(), 1);
    }

    ~CacheFixture()
    {
        if (had_xdg) setenv("XDG_CACHE_HOME", previous_xdg.c_str(), 1);
        else unsetenv("XDG_CACHE_HOME");
        std::error_code error;
        for (const auto &entry : fs::recursive_directory_iterator(root, error))
            fs::permissions(entry.path(), fs::perms::owner_all, fs::perm_options::add, error);
        fs::permissions(root, fs::perms::owner_all, fs::perm_options::add, error);
        fs::remove_all(root, error);
    }

    void write(const fs::path &path, std::string_view text) const
    {
        fs::create_directories(path.parent_path());
        std::ofstream(path) << text;
    }
};

std::string message_of(auto action)
{
    try { action(); }
    catch (const std::exception &error) { return error.what(); }
    return {};
}
}

TEST_CASE("The project cache follows the source and is private")
{
    CacheFixture fixture;
    fs::create_directories(fixture.root / "project" / ".git");
    fixture.write(fixture.root / "project" / "src" / "main.owl", "nothing\n");
    const auto cache = owl::build_cache::project_cache(fixture.root / "project" / "src" / "main.owl");
    CHECK(cache == fixture.root / "project" / ".owlcache");
    // Finding the cache creates nothing; a writer creates it private.
    CHECK_FALSE(fs::exists(cache));
    REQUIRE(owl::build_cache::private_directory(cache));
    CHECK((fs::status(cache).permissions() & fs::perms::all) == fs::perms::owner_all);

    // Others could replace objects in a group- or world-writable cache.
    fs::permissions(cache, fs::perms::others_write, fs::perm_options::add);
    const auto fallback = owl::build_cache::project_cache(fixture.root / "project" / "src" / "main.owl");
    CHECK(fallback.string().starts_with((fixture.root / "xdg" / "owl" / "projects" / "project-").string()));
}

TEST_CASE("Sources outside a project use the user's cache")
{
    CacheFixture fixture;
    fixture.write(fixture.root / "loose" / "main.owl", "nothing\n");
    const auto cache = owl::build_cache::project_cache(fixture.root / "loose" / "main.owl");
    CHECK(cache.parent_path() == fixture.root / "xdg" / "owl" / "projects");
    CHECK_FALSE(fs::exists(fixture.root / "loose" / ".owlcache"));
    CHECK_FALSE(fs::exists(cache));
    // The same project always maps to the same directory.
    CHECK(owl::build_cache::project_cache(fixture.root / "loose" / "other.owl") == cache);
}

TEST_CASE("Read-only projects build in the user's cache")
{
    CacheFixture fixture;
    fs::create_directories(fixture.root / "readonly" / ".git");
    fixture.write(fixture.root / "readonly" / "main.owl", "nothing\n");
    fs::permissions(fixture.root / "readonly", fs::perms::owner_write, fs::perm_options::remove);
    if (access((fixture.root / "readonly").c_str(), W_OK) == 0) return; // running as root
    const auto cache = owl::build_cache::project_cache(fixture.root / "readonly" / "main.owl");
    CHECK(cache.parent_path() == fixture.root / "xdg" / "owl" / "projects");
    owl::build_cache::BuildDirectory scratch(cache);
    CHECK(fs::is_directory(scratch.path));
}

TEST_CASE("Cached files are read only when private and not symlinked")
{
    CacheFixture fixture;
    const auto cache = fixture.root / "cache";
    REQUIRE(owl::build_cache::private_directory(cache / "commands"));
    fixture.write(cache / "commands" / "key.o", "object");
    fs::permissions(cache / "commands" / "key.o", fs::perms::owner_read | fs::perms::owner_write);
    CHECK(owl::build_cache::read_private_file(cache, "commands/key.o") == "object");

    fs::permissions(cache / "commands" / "key.o", fs::perms::group_write, fs::perm_options::add);
    CHECK_FALSE(owl::build_cache::read_private_file(cache, "commands/key.o"));
    fs::permissions(cache / "commands" / "key.o", fs::perms::group_write, fs::perm_options::remove);

    fs::permissions(cache / "commands", fs::perms::others_write, fs::perm_options::add);
    CHECK_FALSE(owl::build_cache::read_private_file(cache, "commands/key.o"));
    fs::permissions(cache / "commands", fs::perms::others_write, fs::perm_options::remove);

    fixture.write(fixture.root / "elsewhere" / "real.o", "planted");
    fs::create_symlink(fixture.root / "elsewhere" / "real.o", cache / "commands" / "linked.o");
    CHECK_FALSE(owl::build_cache::read_private_file(cache, "commands/linked.o"));
    fs::create_directory_symlink(cache / "commands", fixture.root / "linked-cache");
    CHECK_FALSE(owl::build_cache::read_private_file(fixture.root, "linked-cache/key.o"));
    CHECK(owl::build_cache::read_private_file(cache, "commands/key.o") == "object");
}

TEST_CASE("Unknown module errors list the available modules")
{
    const auto message = message_of([] { owl::eval(std::string_view("use owl.NoSuchModule\nnothing")); });
    CHECK(message.find("unknown module") != std::string::npos);
    CHECK(message.find("available modules:") != std::string::npos);
    CHECK(message.find(" Base") != std::string::npos);
}

TEST_CASE("Unused project entries in the user's cache are pruned")
{
    using namespace std::chrono_literals;
    CacheFixture fixture;
    const auto projects = fixture.root / "xdg" / "owl" / "projects";
    fixture.write(fixture.root / "first" / "main.owl", "nothing\n");
    const auto first = owl::build_cache::project_cache(fixture.root / "first" / "main.owl");
    REQUIRE(owl::build_cache::private_directory(first));
    fixture.write(first / "kept.o", "object");

    const auto now = fs::file_time_type::clock::now();
    REQUIRE(owl::build_cache::private_directory(projects / "stale-0"));
    fixture.write(projects / "stale-0" / "old.o", "object");
    fs::last_write_time(projects / "stale-0", now - 24h * 31);
    REQUIRE(owl::build_cache::private_directory(projects / "empty-0"));
    fs::last_write_time(projects / "empty-0", now - 2h);
    REQUIRE(owl::build_cache::private_directory(projects / "fresh-empty-0"));
    std::error_code error;
    fs::remove(projects / ".pruned", error);

    // A new project triggers the daily sweep.
    fixture.write(fixture.root / "second" / "main.owl", "nothing\n");
    owl::build_cache::project_cache(fixture.root / "second" / "main.owl");
    CHECK_FALSE(fs::exists(projects / "stale-0"));
    CHECK_FALSE(fs::exists(projects / "empty-0"));
    CHECK(fs::exists(projects / "fresh-empty-0"));
    CHECK(fs::exists(first / "kept.o"));

    // The sweep runs at most once a day.
    REQUIRE(owl::build_cache::private_directory(projects / "empty-1"));
    fs::last_write_time(projects / "empty-1", now - 2h);
    fixture.write(fixture.root / "third" / "main.owl", "nothing\n");
    owl::build_cache::project_cache(fixture.root / "third" / "main.owl");
    CHECK(fs::exists(projects / "empty-1"));
}

TEST_CASE("A build leaves no cache directory behind unless it cached something")
{
    CacheFixture fixture;
    fixture.write(fixture.root / "loose" / "main.owl", "nothing\n");
    const auto cache = owl::build_cache::project_cache(fixture.root / "loose" / "main.owl");
    { owl::build_cache::BuildDirectory scratch(cache); }
    CHECK_FALSE(fs::exists(cache));

    // An existing cache is kept, even when a build leaves it empty.
    REQUIRE(owl::build_cache::private_directory(cache));
    { owl::build_cache::BuildDirectory scratch(cache); }
    CHECK(fs::exists(cache));

    // A build whose cache was removed meanwhile creates it again.
    fs::remove(cache);
    owl::build_cache::BuildDirectory again(cache);
    CHECK(fs::is_directory(again.path));
}

TEST_CASE("Entries whose project was deleted are pruned")
{
    CacheFixture fixture;
    const auto projects = fixture.root / "xdg" / "owl" / "projects";
    fixture.write(fixture.root / "temporary" / "main.owl", "nothing\n");
    const auto cache = owl::build_cache::project_cache(fixture.root / "temporary" / "main.owl");
    REQUIRE(owl::build_cache::private_directory(cache / "commands"));
    fixture.write(cache / "commands" / "key.o", "object");
    fs::remove_all(fixture.root / "temporary");

    std::error_code error;
    fs::remove(projects / ".pruned", error);
    fixture.write(fixture.root / "next" / "main.owl", "nothing\n");
    owl::build_cache::project_cache(fixture.root / "next" / "main.owl");
    CHECK_FALSE(fs::exists(cache));
    auto record = cache;
    record += ".project";
    CHECK_FALSE(fs::exists(record));
}
