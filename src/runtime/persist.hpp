#pragma once

#include "../runtime.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace maindo::persist
{
// Save and restore any Maindo value, functions and their code included, as a
// binary document. The options record may hold:
//   :run-min   a homogeneous list at least this long is stored raw
//   :blob-min  a string at least this long is stored in its own section
//   :named     a record, or a list of records, of names for values the
//              document should refer to rather than contain, such as host
//              functions; loading takes the same names to supply them
// File layout: magic MDP2, a tagged value tree, raw run and blob sections,
// a symbol table, then a footer directory with per-section offsets, sizes,
// element counts, and min/max statistics, so runs load and query without
// walking the tree. Restoring functions compiles them with the program's
// eval.
std::string encode(const Object &value, const Object &options);
Object decode(std::string_view bytes, const Object &options);
void save(const Object &value, const std::string &path, const Object &options);
Object load(const std::string &path, const Object &options);

// Opened documents answer queries per section.
std::int64_t open(const std::string &path);
Object describe(std::int64_t handle);
// Options may hold :start and :count, a window of a run or blob, and :named.
Object fetch(std::int64_t handle, std::int64_t section, const Object &options);
bool close(std::int64_t handle);
}
