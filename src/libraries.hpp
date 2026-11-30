#pragma once

#include "ast.hpp"
#include "diagnostics.hpp"
#include "objects.hpp"

#include <filesystem>
#include <map>

namespace maindo
{
struct SourceModule
{
    std::string library;
    std::string name;
    Node program;
    SourceText source{};
    std::map<std::string, std::shared_ptr<const SourceText>, std::less<>> definition_sources{};
};

struct SourceLibrary
{
    std::vector<SourceModule> modules;
    std::size_t entry = 0;
};

std::string capital_name(std::string_view name);
std::filesystem::path library_home();
SourceLibrary load_library(const std::filesystem::path &entry,
                           const std::filesystem::path &installed);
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
