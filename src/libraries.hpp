#pragma once

#include "ast.hpp"
#include "diagnostics.hpp"
#include "objects.hpp"

#include <filesystem>
#include <map>
#include <set>

namespace maindo
{
struct SourceDeclaration
{
    Node form;
    std::shared_ptr<const SourceText> document;
    std::uint64_t native_id = 0;
};

using SourceDeclarations = std::map<std::string, SourceDeclaration, std::less<>>;

struct SourceModule
{
    std::string library;
    std::string name;
    Node program;
    SourceText source{};
    std::map<std::string, std::shared_ptr<const SourceText>, std::less<>> definition_sources{};
    std::map<std::string, std::uint64_t, std::less<>> native_declarations{};
};

struct SourceLibrary
{
    std::vector<SourceModule> modules;
    std::size_t entry = 0;
    // Module names found on disk for each library, loaded or not. Only
    // diagnostics use it, so it is not packed for later evaluation.
    std::map<std::string, std::set<std::string>, std::less<>> available{};
};

inline std::string capital_name(std::string_view name)
{
    std::string result(name);
    if (!result.empty() && result.front() >= 'a' && result.front() <= 'z')
        result.front() -= 'a' - 'A';
    return result;
}
std::filesystem::path library_home();
// The entry module and the modules it reaches: those it names, by any symbol,
// type literal or text, in its own library, and every module of a library it
// requires, transitively. Other files in the directory are never read.
SourceLibrary load_library(const std::filesystem::path &entry,
                           const std::filesystem::path &installed);
using ModuleSnapshots = std::map<std::filesystem::path, SourceModule>;
// Discover project modules referenced by an in-memory REPL input.
SourceLibrary load_repl_library(const std::filesystem::path &root, SourceText input,
                               const std::filesystem::path &installed, const ModuleSnapshots *snapshots = nullptr,
                               const std::vector<std::string> &postfix = {});
// Library and module names; an empty module name stands for every module of
// that library.
using ModuleNames = std::vector<std::pair<std::string, std::string>>;
// The modules a program of the given library depends on.
ModuleNames named_modules(const Node &program, std::string_view library);
// The library's modules the named ones reach, in the order they are reached.
std::vector<std::size_t> reachable_modules(const SourceLibrary &library, ModuleNames names);
// The modules compiled into maindo: the maindo and std libraries.
const std::vector<SourceModule> &builtin_modules();
// Postfix command names a module can spell beyond Base's: its own declarations
// plus those it can name unqualified through include, import and use … import.
std::vector<std::string> imported_postfix_commands(const SourceLibrary &library, std::size_t index);
// Reads a module's source the way the loader does, with the given extra names.
Node read_module(const SourceText &source, const std::vector<std::string> &postfix);
Object pack_library(const SourceLibrary &library);
SourceLibrary unpack_library(const Object &value, std::size_t entry);
}
